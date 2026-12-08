#include "duckdb.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/file_open_flags.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/function/copy_function.hpp"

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
	if (sql_types.size() != 1 ||
	    (sql_types[0].id() != LogicalTypeId::BLOB && sql_types[0].id() != LogicalTypeId::VARCHAR)) {
		throw BinderException(
		    "COPY (FORMAT sap_idoc) expects a single BLOB or VARCHAR column of raw IDoc records "
		    "(e.g. SELECT raw_record FROM sap_idoc_read_raw(...))");
	}
	auto result = make_uniq<IdocWriteBindData>();
	for (auto &opt : input.info.options) {
		const std::string key = duckdb_compat::Str(opt.first);
		if (StringUtil::CIEquals(key, "framing")) {
			result->framing = erpl_idoc::FramingFromString(ParseSingleStringOption(opt.second, key));
		} else if (StringUtil::CIEquals(key, "dict")) {
			result->segment_lengths = LoadSegmentLengths(context, ParseSingleStringOption(opt.second, key));
		} else if (StringUtil::CIEquals(key, "validate")) {
			result->validate = opt.second.empty() || opt.second[0].IsNull() || BooleanValue::Get(opt.second[0]);
		} else {
			throw BinderException("COPY (FORMAT sap_idoc): unrecognized option \"%s\"", key);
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

static void IdocWriteSink(ExecutionContext &context, FunctionData &bind_data, GlobalFunctionData &gstate,
                          LocalFunctionData &lstate, DataChunk &input) {
	auto &bind = bind_data.Cast<IdocWriteBindData>();
	auto &state = gstate.Cast<IdocWriteGlobalState>();
	lock_guard<mutex> glock(state.lock);
	if (!state.handle) {
		throw IOException("COPY (FORMAT sap_idoc): write attempted after file was finalized");
	}

	const char *term = (bind.framing == Framing::TERMINATED_CRLF) ? "\r\n"
	                   : (bind.framing == Framing::TERMINATED_LF)  ? "\n"
	                                                               : "";
	const idx_t term_len = strlen(term);

	UnifiedVectorFormat vdata;
	input.data[0].ToUnifiedFormat(input.size(), vdata);
	const auto records = UnifiedVectorFormat::GetData<string_t>(vdata);

	QueryContext qc(context.client);
	// a chunk's records go into one buffer and one write (perf plan phase 4): a write per record and
	// per line break was a system call each
	std::string out;
	out.reserve(input.size() * (erpl_idoc::DATA_RECORD_LEN + term_len));
	for (idx_t row = 0; row < input.size(); row++) {
		auto idx = vdata.sel->get_index(row);
		const auto record_no = ++state.records_seen;
		if (!vdata.validity.RowIsValid(idx)) {
			// Skipping it would leave a hole in an IDoc (#62): typically a LEFT JOIN that found
			// nothing made the segment, and so the record, NULL.
			throw InvalidInputException(
			    "COPY (FORMAT sap_idoc): record %llu is NULL; an IDoc file cannot leave it out. A NULL "
			    "record usually comes from a NULL segment value (a join that found nothing): filter or fix "
			    "it before the COPY",
			    (unsigned long long)record_no);
		}
		// A pure-ASCII record without line breaks -- the common case -- takes one scan and byte
		// operations; anything else (multi-byte text, errors) the general path below (perf plan phase 4).
		{
			const char *p = records[idx].GetData();
			const idx_t n = records[idx].GetSize();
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
				out.append(term, term_len);
				continue;
			}
		}
		std::string rec = records[idx].GetString();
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
			auto n = chars ? multibyte : rec.size();
			if (chars ? n != erpl_idoc::NominalRecordLen(rec)
			          : (n != erpl_idoc::CONTROL_RECORD_LEN && n != erpl_idoc::DATA_RECORD_LEN)) {
				throw InvalidInputException(
				    "COPY (FORMAT sap_idoc): record is %llu %s wide; expected 524 (control) or 1063 (data). "
				    "Pass (validate false) to write non-standard records.",
				    (unsigned long long)n, chars ? "characters" : "bytes");
			}
		}
		if (chars && bind.framing == Framing::FIXED) {
			throw InvalidInputException(
			    "COPY (FORMAT sap_idoc): a record holds multi-byte UTF-8 characters, so it is %llu bytes for "
			    "%llu characters and has no place in a fixed-width file; pass framing 'lf' or 'crlf'",
			    (unsigned long long)rec.size(),
			    (unsigned long long)(multibyte == std::string::npos ? rec.size() : multibyte));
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
		out.append(term, term_len);
	}
	if (!out.empty()) {
		WriteAll(*state.handle, qc, out.data(), out.size());
	}
}

static void IdocWriteCombine(ExecutionContext &context, FunctionData &bind_data, GlobalFunctionData &gstate,
                             LocalFunctionData &lstate) {
}

static void IdocWriteFinalize(ClientContext &context, FunctionData &bind_data, GlobalFunctionData &gstate) {
	auto &state = gstate.Cast<IdocWriteGlobalState>();
	lock_guard<mutex> glock(state.lock);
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
