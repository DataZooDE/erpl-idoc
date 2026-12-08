#include "duckdb.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/file_open_flags.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/function/copy_function.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/common/types/hash.hpp"

#include "idoc_functions.hpp"
#include "idoc_format.hpp"
#include "idoc_dict_source.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb_compat.hpp"

#include <unordered_map>

namespace duckdb {

using erpl_idoc::Framing;

// ---------------------------------------------------------------------------
// COPY (<relation>) TO '<path>' (FORMAT idoc [, framing 'fixed'|'lf'|'crlf'] [, dict '<dictionary>'])
//
// With a dictionary, each data record is written only as long as its segment -- SEGLEN + 63
// characters, SEGLEN being where the segment's last field ends -- which is what SAP's file
// port writes (#43, #45). A record in character widths (multi-byte UTF-8) is cut by
// character, so a UTF-8 file comes out as a Unicode SAP writes it.
//
// The relation must be a single BLOB/VARCHAR column of raw records (as produced by
// sap_idoc_read_raw, or composed by the typed writer). The writer frames them into a
// file. With FIXED framing and exact-length records this is the byte-exact inverse
// of sap_idoc_read_raw (SPEC B9 round-trip identity).
// ---------------------------------------------------------------------------

struct IdocWriteBindData : public TableFunctionData {
	// one file per group (#69): file_column names each record's file inside the target directory,
	// order_column (optional) orders the records within a file; otherwise they keep arrival order
	bool grouped = false;
	idx_t record_col = 0;
	idx_t file_col = 0;
	bool has_order = false;
	idx_t order_col = 0;
	Framing framing = Framing::FIXED;
	bool validate = true; // reject records that are not 524 (control) or 1063 (data) wide
	// SEGNAM (upper case) -> SEGLEN, from the 'dict' option; empty without it
	std::unordered_map<std::string, size_t> segment_lengths;
};

static std::unordered_map<std::string, size_t> LoadSegmentLengths(ClientContext &context, const std::string &dict) {
	Connection con(*context.db);
	auto res = con.Query("SELECT upper(trim(CAST(segnam AS VARCHAR))), max(CAST(\"offset\" AS BIGINT) + "
	                     "CAST(\"length\" AS BIGINT)) FROM " +
	                     DictSource(dict) + " GROUP BY 1");
	if (res->HasError()) {
		throw BinderException("COPY (FORMAT sap_idoc): cannot read dictionary '%s': %s", dict, DictErrorLine(res->GetError()));
	}
	std::unordered_map<std::string, size_t> out;
	for (auto &row : duckdb_compat::FetchRows(*res)) {
		auto &name = row[0];
		auto &len = row[1];
		if (name.IsNull() || len.IsNull()) {
			continue;
		}
		auto n = len.GetValue<int64_t>();
		if (n < 0 || n > static_cast<int64_t>(erpl_idoc::SDATA_LEN)) {
			throw BinderException("COPY (FORMAT sap_idoc): segment %s ends at %lld, past SDATA's 1000",
			                      name.ToString(), (long long)n);
		}
		out[name.ToString()] = static_cast<size_t>(n);
	}
	return out;
}

// A local target is written to `<target>.erpl_idoc.tmp` and renamed into place only
// in Finalize, so a COPY that fails mid-stream never leaves a file behind, whether or
// not DuckDB itself cleans up after a failed COPY (1.5+ does; 1.4 did not). A remote
// target (s3://, gdrive://, ...) is written directly: its filesystem may not support
// a rename, and DuckDB removes a failed COPY's output there itself.
struct IdocWriteGlobalState : public GlobalFunctionData {
	explicit IdocWriteGlobalState(FileSystem &fs_p) : fs(fs_p) {
	}
	idx_t records_seen = 0; // for error messages: which record of the COPY
	~IdocWriteGlobalState() override {
		if (!spool_dir.empty() && !published) {
			try {
				for (auto &h : spool_file) {
					h.reset();
				}
				for (idx_t b = 0; b < spool_file.size(); b++) {
					auto path = fs.JoinPath(spool_dir, "bucket_" + std::to_string(b));
					if (fs.FileExists(path)) {
						fs.RemoveFile(path);
					}
				}
				fs.RemoveDirectory(spool_dir);
			} catch (...) {
			}
			return;
		}
		if (tmp_path.empty() || published) {
			return;
		}
		// Finalize never ran: the COPY failed. Never throws from a destructor.
		try {
			handle.reset();
			fs.RemoveFile(tmp_path);
		} catch (...) {
		}
	}


	FileSystem &fs;
	unique_ptr<FileHandle> handle;
	string tmp_path;    // empty when writing the target directly
	string target_path; // where the file is published
	bool published = false;
	mutex lock;

	// grouped mode: records are spooled to buckets by their file name, and each bucket's files are
	// written in Finalize -- one bucket in memory at a time, no sort of the whole input
	static constexpr idx_t BUCKETS = 256;
	string spool_dir;
	vector<std::string> spool_buf;
	vector<unique_ptr<FileHandle>> spool_file;
	uint64_t arrival = 0;
	string BucketPath(idx_t b) const {
		return fs.JoinPath(spool_dir, "bucket_" + std::to_string(b));
	}
	void RemoveSpool() { // never throws
		try {
			for (idx_t b = 0; b < spool_file.size(); b++) {
				spool_file[b].reset();
				if (fs.FileExists(BucketPath(b))) {
					fs.RemoveFile(BucketPath(b));
				}
			}
			if (!spool_dir.empty() && fs.DirectoryExists(spool_dir)) {
				fs.RemoveDirectory(spool_dir);
			}
		} catch (...) {
		}
	}
};

struct IdocWriteLocalState : public LocalFunctionData {};

static string ParseSingleStringOption(const vector<Value> &values, const string &key) {
	if (values.size() != 1 || values[0].IsNull()) {
		throw BinderException("COPY (FORMAT sap_idoc): option \"%s\" expects a single string value", key);
	}
	return values[0].GetValue<string>();
}

static unique_ptr<FunctionData> IdocWriteBind(ClientContext &context, CopyFunctionBindInput &input,
                                              const duckdb_compat::CopyBindNames &names,
                                              const vector<LogicalType> &sql_types) {
	auto result = make_uniq<IdocWriteBindData>();
	std::string file_column, order_column;
	for (auto &opt : input.info.options) {
		const std::string key = duckdb_compat::Str(opt.first);
		if (StringUtil::CIEquals(key, "framing")) {
			result->framing = erpl_idoc::FramingFromString(ParseSingleStringOption(opt.second, key));
		} else if (StringUtil::CIEquals(key, "dict")) {
			result->segment_lengths = LoadSegmentLengths(context, ParseSingleStringOption(opt.second, key));
		} else if (StringUtil::CIEquals(key, "validate")) {
			result->validate = opt.second.empty() || opt.second[0].IsNull() || BooleanValue::Get(opt.second[0]);
		} else if (StringUtil::CIEquals(key, "file_column")) {
			file_column = ParseSingleStringOption(opt.second, key);
		} else if (StringUtil::CIEquals(key, "order_column")) {
			order_column = ParseSingleStringOption(opt.second, key);
		} else {
			throw BinderException("COPY (FORMAT sap_idoc): unrecognized option \"%s\"", key);
		}
	}
	auto is_record_type = [](const LogicalType &t) {
		return t.id() == LogicalTypeId::BLOB || t.id() == LogicalTypeId::VARCHAR;
	};
	if (file_column.empty()) {
		if (!order_column.empty()) {
			throw BinderException("COPY (FORMAT sap_idoc): order_column needs file_column");
		}
		if (sql_types.size() != 1 || !is_record_type(sql_types[0])) {
			throw BinderException(
			    "COPY (FORMAT sap_idoc) expects a single BLOB or VARCHAR column of raw IDoc records "
			    "(e.g. SELECT raw_record FROM sap_idoc_read_raw(...))");
		}
	} else {
		result->grouped = true;
		auto find = [&](const std::string &name, const char *what) {
			for (idx_t i = 0; i < names.size(); i++) {
				if (StringUtil::CIEquals(duckdb_compat::Str(names[i]), name)) {
					return i;
				}
			}
			throw BinderException("COPY (FORMAT sap_idoc): %s \"%s\" is not a column of the query", what, name);
		};
		result->file_col = find(file_column, "file_column");
		if (sql_types[result->file_col].id() != LogicalTypeId::VARCHAR) {
			throw BinderException("COPY (FORMAT sap_idoc): file_column \"%s\" must be VARCHAR", file_column);
		}
		if (!order_column.empty()) {
			result->has_order = true;
			result->order_col = find(order_column, "order_column");
			if (!sql_types[result->order_col].IsIntegral()) {
				throw BinderException("COPY (FORMAT sap_idoc): order_column \"%s\" must be an integer", order_column);
			}
		}
		idx_t records = 0;
		for (idx_t i = 0; i < sql_types.size(); i++) {
			if (i == result->file_col || (result->has_order && i == result->order_col)) {
				continue;
			}
			records++;
			result->record_col = i;
			if (!is_record_type(sql_types[i])) {
				records = 99;
			}
		}
		if (records != 1) {
			throw BinderException("COPY (FORMAT sap_idoc, file_column ...) expects, besides the file and order "
			                      "columns, one BLOB or VARCHAR column of raw records");
		}
	}
	if (!result->segment_lengths.empty() && result->framing == Framing::FIXED) {
		throw BinderException("COPY (FORMAT sap_idoc): records cut to their segment (dict) need line framing; "
		                      "pass framing 'lf' or 'crlf'");
	}
	return std::move(result);
}

static unique_ptr<GlobalFunctionData> IdocWriteInitGlobal(ClientContext &context, FunctionData &bind_data,
                                                          const string &file_path) {
	auto &fs = FileSystem::GetFileSystem(context);
	auto flags = FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW;
	auto result = make_uniq<IdocWriteGlobalState>(fs);
	result->target_path = file_path;
	if (bind_data.Cast<IdocWriteBindData>().grouped) {
		// the target is a directory; the spool lives inside it and is gone after the COPY
		if (!fs.DirectoryExists(file_path)) {
			fs.CreateDirectory(file_path);
		}
		result->spool_dir = fs.JoinPath(file_path, ".erpl_idoc_spool");
		if (fs.DirectoryExists(result->spool_dir)) {
			throw IOException("COPY (FORMAT sap_idoc): \"%s\" exists -- another COPY into this directory is "
			                  "running or failed; remove it", result->spool_dir);
		}
		fs.CreateDirectory(result->spool_dir);
		result->spool_buf.resize(IdocWriteGlobalState::BUCKETS);
		result->spool_file.resize(IdocWriteGlobalState::BUCKETS);
		return std::move(result);
	}
	if (!FileSystem::IsRemoteFile(file_path)) {
		result->tmp_path = file_path + ".erpl_idoc.tmp";
	}
	result->handle = fs.OpenFile(result->tmp_path.empty() ? file_path : result->tmp_path, flags);
	return std::move(result);
}

static unique_ptr<LocalFunctionData> IdocWriteInitLocal(ExecutionContext &context, FunctionData &bind_data) {
	return make_uniq_base<LocalFunctionData, IdocWriteLocalState>();
}

static void WriteAll(FileHandle &handle, QueryContext &qc, const char *ptr, idx_t len) {
	idx_t written_total = 0;
	while (written_total < len) {
		auto n = handle.Write(qc, const_cast<char *>(ptr) + written_total, len - written_total);
		if (n <= 0) {
			throw IOException("Failed to write IDoc file");
		}
		written_total += static_cast<idx_t>(n);
	}
}

// One record, checked and shaped for the file, appended to `out` (without its line terminator):
// NULL and line breaks are errors, the width is checked (validate), a data record is cut to its
// segment's length (dict). A pure-ASCII record takes one scan; anything else the general path.
static void AppendRecord(const IdocWriteBindData &bind, idx_t term_len, const string_t &raw, idx_t record_no,
                         std::string &out) {
	const char *p = raw.GetData();
	const idx_t n = raw.GetSize();
	bool plain = n >= erpl_idoc::DATA_HEADER_LEN;
	for (idx_t k = 0; plain && k < n; k++) {
		const unsigned char c = static_cast<unsigned char>(p[k]);
		plain = c < 0x80 && c != '\n' && c != '\r';
	}
	if (plain && (!bind.validate || n == erpl_idoc::CONTROL_RECORD_LEN || n == erpl_idoc::DATA_RECORD_LEN)) {
		const bool control = memcmp(p, "EDI_DC", 6) == 0;
		idx_t width = n;
		if (!bind.segment_lengths.empty() && !control) {
			idx_t seg_len = 30;
			while (seg_len > 0 && p[seg_len - 1] == ' ') {
				seg_len--;
			}
			auto it = bind.segment_lengths.find(StringUtil::Upper(std::string(p, seg_len)));
			if (it != bind.segment_lengths.end()) {
				width = erpl_idoc::DATA_HEADER_LEN + it->second;
			}
		}
		out.append(p, std::min<idx_t>(n, width));
		if (width > n) {
			out.append(width - n, ' ');
		}
		return;
	}
	std::string rec = raw.GetString();
	if (term_len && rec.find_first_of("\r\n") != std::string::npos) {
		// one record per line: a line break inside a value would split the record (#61)
		auto segnam = erpl_idoc::IsControlRecord(rec)
		                  ? std::string("control record")
		                  : erpl_idoc::RTrim(erpl_idoc::GetFieldRaw(rec, erpl_idoc::EDI_DD40_FIELDS[0]));
		throw InvalidInputException(
		    "COPY (FORMAT sap_idoc): record %llu (%s) contains a line break, which would split it in a "
		    "file with one record per line; remove line breaks from the values",
		    (unsigned long long)record_no, segnam);
	}
	// measured once: whether the record is multi-byte UTF-8, and its character count
	const size_t multibyte = erpl_idoc::Utf8MultibyteChars(rec);
	const bool chars = rec.size() != erpl_idoc::NominalRecordLen(rec) && multibyte != std::string::npos;
	if (bind.validate) {
		// bytes, or characters for a record in character widths (#45)
		auto w = chars ? multibyte : rec.size();
		if (chars ? w != erpl_idoc::NominalRecordLen(rec)
		          : (w != erpl_idoc::CONTROL_RECORD_LEN && w != erpl_idoc::DATA_RECORD_LEN)) {
			throw InvalidInputException(
			    "COPY (FORMAT sap_idoc): record is %llu %s wide; expected 524 (control) or 1063 (data). "
			    "Pass (validate false) to write non-standard records.",
			    (unsigned long long)w, chars ? "characters" : "bytes");
		}
	}
	if (chars && bind.framing == Framing::FIXED) {
		throw InvalidInputException(
		    "COPY (FORMAT sap_idoc): a record holds multi-byte UTF-8 characters, so it is %llu bytes for "
		    "%llu characters and has no place in a fixed-width file; pass framing 'lf' or 'crlf'",
		    (unsigned long long)rec.size(), (unsigned long long)(multibyte == std::string::npos ? rec.size() : multibyte));
	}
	if (!bind.segment_lengths.empty() && !erpl_idoc::IsControlRecord(rec)) {
		// the segment name: its bytes when the record's header is ASCII, as it always is in practice
		bool ascii_header = rec.size() >= erpl_idoc::DATA_HEADER_LEN;
		for (idx_t k = 0; ascii_header && k < erpl_idoc::DATA_HEADER_LEN; k++) {
			ascii_header = static_cast<unsigned char>(rec[k]) < 0x80;
		}
		auto segnam = ascii_header ? erpl_idoc::RTrim(rec.substr(0, 30))
		                           : erpl_idoc::RTrim(erpl_idoc::GetFieldRaw(rec, erpl_idoc::EDI_DD40_FIELDS[0]));
		auto it = bind.segment_lengths.find(StringUtil::Upper(segnam));
		if (it != bind.segment_lengths.end()) {
			rec = erpl_idoc::FitWidthKnown(rec, erpl_idoc::DATA_HEADER_LEN + it->second, multibyte);
		}
	}
	out.append(rec);
}

static const char *Terminator(const IdocWriteBindData &bind) {
	return bind.framing == Framing::TERMINATED_CRLF ? "\r\n" : bind.framing == Framing::TERMINATED_LF ? "\n" : "";
}

[[noreturn]] static void NullRecord(idx_t record_no) {
	// Skipping it would leave a hole in an IDoc (#62): typically a LEFT JOIN that found nothing made
	// the segment, and so the record, NULL.
	throw InvalidInputException("COPY (FORMAT sap_idoc): record %llu is NULL; an IDoc file cannot leave it out. A "
	                            "NULL record usually comes from a NULL segment value (a join that found nothing): "
	                            "filter or fix it before the COPY",
	                            (unsigned long long)record_no);
}

// A file name of the grouped mode: a plain name inside the target directory.
static void CheckFileName(const std::string &name) {
	if (name.empty() || name == "." || name == ".." || name.find_first_of("/\\") != std::string::npos ||
	    name.find('\0') != std::string::npos || name == ".erpl_idoc_spool") {
		throw InvalidInputException("COPY (FORMAT sap_idoc): \"%s\" is not a plain file name; file_column names "
		                            "files inside the target directory (no '/' or '..')",
		                            name);
	}
}

static void SpoolFlush(IdocWriteGlobalState &state, idx_t b) {
	auto &buf = state.spool_buf[b];
	if (buf.empty()) {
		return;
	}
	if (!state.spool_file[b]) {
		state.spool_file[b] = state.fs.OpenFile(state.BucketPath(b), FileFlags::FILE_FLAGS_WRITE |
		                                                                FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
	}
	state.spool_file[b]->Write(const_cast<char *>(buf.data()), buf.size());
	buf.clear();
}

template <class T>
static void PutRaw(std::string &buf, T v) {
	buf.append(reinterpret_cast<const char *>(&v), sizeof(T));
}

static void IdocWriteSink(ExecutionContext &context, FunctionData &bind_data, GlobalFunctionData &gstate,
                          LocalFunctionData &lstate, DataChunk &input) {
	auto &bind = bind_data.Cast<IdocWriteBindData>();
	auto &state = gstate.Cast<IdocWriteGlobalState>();
	lock_guard<mutex> glock(state.lock);
	const char *term = Terminator(bind);
	const idx_t term_len = strlen(term);
	const idx_t count = input.size();

	UnifiedVectorFormat vdata;
	input.data[bind.record_col].ToUnifiedFormat(count, vdata);
	const auto records = UnifiedVectorFormat::GetData<string_t>(vdata);

	if (bind.grouped) {
		UnifiedVectorFormat fdata;
		input.data[bind.file_col].ToUnifiedFormat(count, fdata);
		const auto files = UnifiedVectorFormat::GetData<string_t>(fdata);
		Vector order(LogicalType::BIGINT, count);
		UnifiedVectorFormat odata;
		if (bind.has_order) {
			VectorOperations::Cast(context.client, input.data[bind.order_col], order, count);
			order.ToUnifiedFormat(count, odata);
		}
		std::string rec;
		for (idx_t row = 0; row < count; row++) {
			const auto record_no = ++state.records_seen;
			auto ri = vdata.sel->get_index(row), fi = fdata.sel->get_index(row);
			if (!vdata.validity.RowIsValid(ri)) {
				NullRecord(record_no);
			}
			if (!fdata.validity.RowIsValid(fi)) {
				throw InvalidInputException("COPY (FORMAT sap_idoc): record %llu: its file name is NULL",
				                            (unsigned long long)record_no);
			}
			auto name = files[fi].GetString();
			CheckFileName(name);
			int64_t key = static_cast<int64_t>(state.arrival);
			if (bind.has_order) {
				auto oi = odata.sel->get_index(row);
				if (!odata.validity.RowIsValid(oi)) {
					throw InvalidInputException("COPY (FORMAT sap_idoc): record %llu: its order is NULL",
					                            (unsigned long long)record_no);
				}
				key = UnifiedVectorFormat::GetData<int64_t>(odata)[oi];
			}
			rec.clear();
			AppendRecord(bind, term_len, records[ri], record_no, rec);
			// entry: name length, name, order key, arrival, record length, record
			const idx_t b = Hash(string_t(name)) % IdocWriteGlobalState::BUCKETS;
			auto &buf = state.spool_buf[b];
			PutRaw<uint32_t>(buf, static_cast<uint32_t>(name.size()));
			buf.append(name);
			PutRaw<int64_t>(buf, key);
			PutRaw<uint64_t>(buf, state.arrival++);
			PutRaw<uint32_t>(buf, static_cast<uint32_t>(rec.size()));
			buf.append(rec);
			if (buf.size() > (1 << 20)) {
				SpoolFlush(state, b);
			}
		}
		return;
	}

	if (!state.handle) {
		throw IOException("COPY (FORMAT sap_idoc): write attempted after file was finalized");
	}
	QueryContext qc(context.client);
	// a chunk's records go into one buffer and one write (perf plan phase 4): a write per record and
	// per line break was a system call each
	std::string out;
	out.reserve(count * (erpl_idoc::DATA_RECORD_LEN + term_len));
	for (idx_t row = 0; row < count; row++) {
		auto idx = vdata.sel->get_index(row);
		const auto record_no = ++state.records_seen;
		if (!vdata.validity.RowIsValid(idx)) {
			NullRecord(record_no);
		}
		AppendRecord(bind, term_len, records[idx], record_no, out);
		out.append(term, term_len);
	}
	if (!out.empty()) {
		WriteAll(*state.handle, qc, out.data(), out.size());
	}
}

static void IdocWriteCombine(ExecutionContext &context, FunctionData &bind_data, GlobalFunctionData &gstate,
                             LocalFunctionData &lstate) {
}

// Publish `data` as `target`: through a temporary file and a rename, as the single-file COPY does.
static void PublishFile(FileSystem &fs, const std::string &target, const std::string &data) {
	const auto tmp = target + ".erpl_idoc.tmp";
	{
		auto h = fs.OpenFile(tmp, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		h->Write(const_cast<char *>(data.data()), data.size());
		h->Close();
	}
	if (fs.FileExists(target)) {
		fs.RemoveFile(target);
	}
	fs.MoveFile(tmp, target);
}

// Grouped mode: one bucket at a time -- read its entries, order each file's records by (order key,
// arrival), write the files.
static void FinalizeGroups(const IdocWriteBindData &bind, IdocWriteGlobalState &state) {
	const char *term = Terminator(bind);
	const idx_t term_len = strlen(term);
	struct Entry {
		const char *name;
		uint32_t name_len;
		int64_t key;
		uint64_t arrival;
		const char *rec;
		uint32_t rec_len;
	};
	for (idx_t b = 0; b < IdocWriteGlobalState::BUCKETS; b++) {
		std::string data;
		if (state.spool_file[b]) {
			SpoolFlush(state, b);
			state.spool_file[b]->Close();
			state.spool_file[b].reset();
			auto h = state.fs.OpenFile(state.BucketPath(b), FileFlags::FILE_FLAGS_READ);
			data.resize(static_cast<size_t>(h->GetFileSize()));
			idx_t got = 0;
			while (got < data.size()) {
				auto n = h->Read(&data[got], data.size() - got);
				if (n <= 0) {
					throw IOException("COPY (FORMAT sap_idoc): short read of its spool");
				}
				got += static_cast<idx_t>(n);
			}
			h.reset();
			state.fs.RemoveFile(state.BucketPath(b));
		} else {
			data.swap(state.spool_buf[b]);
		}
		if (data.empty()) {
			continue;
		}
		vector<Entry> entries;
		for (size_t pos = 0; pos < data.size();) {
			Entry e;
			memcpy(&e.name_len, &data[pos], 4);
			e.name = &data[pos + 4];
			pos += 4 + e.name_len;
			memcpy(&e.key, &data[pos], 8);
			memcpy(&e.arrival, &data[pos + 8], 8);
			memcpy(&e.rec_len, &data[pos + 16], 4);
			e.rec = &data[pos + 20];
			pos += 20 + e.rec_len;
			entries.push_back(e);
		}
		std::sort(entries.begin(), entries.end(), [](const Entry &x, const Entry &y) {
			int c = memcmp(x.name, y.name, std::min(x.name_len, y.name_len));
			if (c != 0 || x.name_len != y.name_len) {
				return c != 0 ? c < 0 : x.name_len < y.name_len;
			}
			return x.key != y.key ? x.key < y.key : x.arrival < y.arrival;
		});
		std::string out;
		for (size_t i = 0; i < entries.size(); i++) {
			auto &e = entries[i];
			out.append(e.rec, e.rec_len);
			out.append(term, term_len);
			bool last = i + 1 == entries.size() || entries[i + 1].name_len != e.name_len ||
			            memcmp(entries[i + 1].name, e.name, e.name_len) != 0;
			if (last) {
				PublishFile(state.fs, state.fs.JoinPath(state.target_path, std::string(e.name, e.name_len)), out);
				out.clear();
			}
		}
	}
	state.fs.RemoveDirectory(state.spool_dir);
	state.published = true;
}

static void IdocWriteFinalize(ClientContext &context, FunctionData &bind_data, GlobalFunctionData &gstate) {
	auto &state = gstate.Cast<IdocWriteGlobalState>();
	lock_guard<mutex> glock(state.lock);
	if (bind_data.Cast<IdocWriteBindData>().grouped) {
		FinalizeGroups(bind_data.Cast<IdocWriteBindData>(), state);
		return;
	}
	if (state.handle) {
		state.handle->Close();
		state.handle.reset();
	}
	if (!state.tmp_path.empty() && !state.published) {
		// MoveFile is not guaranteed to replace an existing target (DuckDB 1.4's Windows
		// MoveFile did not). Writing the target directly truncated it anyway
		// (FILE_CREATE_NEW), so remove it first.
		if (state.fs.FileExists(state.target_path)) {
			state.fs.RemoveFile(state.target_path);
		}
		state.fs.MoveFile(state.tmp_path, state.target_path);
		state.published = true;
	}
}

void RegisterIdocCopyFunction(ExtensionLoader &loader) {
	CopyFunction info("sap_idoc");
	info.copy_to_bind = IdocWriteBind;
	info.copy_to_initialize_global = IdocWriteInitGlobal;
	info.copy_to_initialize_local = IdocWriteInitLocal;
	info.copy_to_sink = IdocWriteSink;
	info.copy_to_combine = IdocWriteCombine;
	info.copy_to_finalize = IdocWriteFinalize;
	info.extension = "idoc";
	loader.RegisterFunction(info);
}

} // namespace duckdb
