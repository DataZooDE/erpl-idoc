#include "idoc_child_connection.hpp"
#include "duckdb.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/file_open_flags.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/function/copy_function.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/parser/statement/copy_statement.hpp"

#include "idoc_functions.hpp"
#include "idoc_format.hpp"
#include "idoc_dict_source.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb_compat.hpp"
#include "idoc_multifile.hpp"

#include <type_traits>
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
	// record_order (optional; one or more integer columns) orders the records within a file;
	// otherwise they keep arrival order
	bool grouped = false;
	// what to do with the files already in the target directory, as DuckDB does for a COPY into a
	// directory (PARTITION_BY): refuse unless OVERWRITE, OVERWRITE_OR_IGNORE or APPEND
	enum class Existing { REFUSE, OVERWRITE, OVERWRITE_OR_IGNORE, APPEND } existing = Existing::REFUSE;
	bool existing_known = true; // false: the statement text could not be read (a prepared statement)
	idx_t record_col = 0;
	idx_t file_col = 0;
	vector<idx_t> order_cols;
	Framing framing = Framing::FIXED;
	bool validate = true; // reject records that are not 524 (control) or 1063 (data) wide
	// SEGNAM (upper case) -> SEGLEN, from the 'dict' option; empty without it
	std::unordered_map<std::string, size_t> segment_lengths;
};

static std::unordered_map<std::string, size_t> LoadSegmentLengths(ClientContext &context, const std::string &dict) {
	auto child_con = IdocChildConnection(context);
	auto &con = *child_con;
	auto res = con.Query("SELECT upper(trim(CAST(segnam AS VARCHAR))), max(CAST(\"offset\" AS BIGINT) + "
	                     "CAST(\"length\" AS BIGINT)) FROM " +
	                     DictSource(context, dict) + " GROUP BY 1");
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
		if (!spool_dir.empty()) {
			// grouped: the COPY failed before publishing -- remove this COPY's own spool and the
			// files it staged, nothing else. Never throws from a destructor.
			if (!published) {
				for (auto &st : staged) {
					try {
						fs.RemoveFile(st.first);
					} catch (...) {
					}
				}
			}
			RemoveSpool();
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
	// written in Finalize from an index of the bucket (no records in memory), no sort of the input
	static constexpr idx_t BUCKETS = 256;
	string spool_dir;                     // this COPY's own spool directory, created by it
	idx_t sort_bytes = idx_t(256) << 20;  // erpl_idoc_copy_sort_memory
	// file names folded to lower case -> as given: "A.idoc" and "a.idoc" are one file on Windows
	// and macOS
	std::unordered_map<std::string, std::string> names_folded;
	std::string last_name;
	vector<std::pair<string, string>> staged; // (temporary file, target), renamed when all are written
	vector<std::string> spool_buf;
	vector<unique_ptr<FileHandle>> spool_file;
	uint64_t arrival = 0;
	string BucketPath(idx_t b) const {
		return fs.JoinPath(spool_dir, "bucket_" + std::to_string(b));
	}
	void RemoveSpool() { // never throws
		for (idx_t b = 0; b < spool_file.size(); b++) {
			try {
				spool_file[b].reset();
				if (fs.FileExists(BucketPath(b))) {
					fs.RemoveFile(BucketPath(b));
				}
			} catch (...) {
			}
		}
		try {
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

// Options DuckDB's binder consumes before a copy function sees them, read from the statement's text:
// OVERWRITE, OVERWRITE_OR_IGNORE and APPEND, and on DuckDB 2.0 ORDER_BY (DuckDB then sorts the input
// by it itself). Anything that cannot be read that way (a prepared statement, say) falls back to
// refusing a directory with files in it, the safe default.
struct StatementCopyOptions {
	bool read = false; // the COPY statement was found in the query text
	IdocWriteBindData::Existing existing = IdocWriteBindData::Existing::REFUSE;
	vector<std::string> order_by;
};

static StatementCopyOptions ReadStatementCopyOptions(ClientContext &context) {
	using Existing = IdocWriteBindData::Existing;
	StatementCopyOptions result;
	try {
		auto statements = duckdb_compat::ParseStatements(context, context.GetCurrentQuery());
		for (auto &stmt : statements) {
			if (stmt->type != StatementType::COPY_STATEMENT) {
				continue;
			}
			auto &info = *stmt->Cast<CopyStatement>().info;
			// right after parsing, the format is still an option (FORMAT sap_idoc)
			std::string format = duckdb_compat::Str(info.format);
			for (auto &opt : info.parsed_options) {
				if (StringUtil::CIEquals(duckdb_compat::Str(opt.first), "format") && opt.second) {
					format = StringUtil::Replace(StringUtil::Replace(opt.second->ToString(), "'", ""), "\"", "");
				}
			}
			if (info.is_from || !StringUtil::CIEquals(format, "sap_idoc")) {
				continue;
			}
			result.read = true;
			// DuckDB 2.0's parser leaves the options as values
			for (auto &opt : info.options) {
				auto key = StringUtil::Lower(duckdb_compat::Str(opt.first));
				if (key == "order_by") {
					for (auto &v : opt.second) {
						vector<Value> names = v.type().id() == LogicalTypeId::LIST ? ListValue::GetChildren(v)
						                                                         : vector<Value> {v};
						for (auto &n : names) {
							if (!n.IsNull()) {
								result.order_by.push_back(n.ToString());
							}
						}
					}
				} else if ((key == "overwrite" || key == "overwrite_or_ignore" || key == "append") &&
				           result.existing == Existing::REFUSE) {
					bool on = opt.second.empty() ||
					          (!opt.second[0].IsNull() &&
					           opt.second[0].DefaultCastAs(LogicalType::BOOLEAN).GetValue<bool>());
					if (on) {
						result.existing = key == "overwrite" ? Existing::OVERWRITE
						                  : key == "append"  ? Existing::APPEND
						                                     : Existing::OVERWRITE_OR_IGNORE;
					}
				}
			}
			for (auto &opt : info.parsed_options) {
				auto key = StringUtil::Lower(duckdb_compat::Str(opt.first));
				if (key == "order_by" && opt.second) {
					// ord, (a, b) or row(a, b): the column names
					auto text = opt.second->ToString();
					for (auto *strip : {"main.row(", "row(", "(", ")", "\"", "'"}) {
						text = StringUtil::Replace(text, strip, "");
					}
					for (auto &part : StringUtil::Split(text, ',')) {
						auto name = part;
						StringUtil::Trim(name);
						if (!name.empty()) {
							result.order_by.push_back(name);
						}
					}
					continue;
				}
				if (key != "overwrite" && key != "overwrite_or_ignore" && key != "append") {
					continue;
				}
				// a bare flag, or its value as written: false/0/off turn it off
				bool on = true;
				if (opt.second) {
					auto text = StringUtil::Lower(opt.second->ToString());
					StringUtil::Trim(text);
					text = StringUtil::Replace(text, "'", "");
					on = !(text == "false" || text == "0" || text == "off" || text == "null");
				}
				if (on && result.existing == Existing::REFUSE) {
					result.existing = key == "overwrite" ? Existing::OVERWRITE
					                  : key == "append"  ? Existing::APPEND
					                                     : Existing::OVERWRITE_OR_IGNORE;
				}
			}
			return result;
		}
	} catch (std::exception &) {
	}
	return result;
}

// Files of a grouped COPY's own making: its spool and its staged files (also a killed run's).
static bool IsOwnWorkFile(const std::string &name) {
	return StringUtil::StartsWith(name, ".erpl_idoc_spool_") || StringUtil::EndsWith(name, ".erpl_idoc.tmp");
}

// Every file under `dir`, recursively, except a grouped COPY's own work files.
static vector<std::string> FilesUnder(FileSystem &fs, const std::string &dir) {
	vector<std::string> files, dirs {dir};
	for (idx_t i = 0; i < dirs.size(); i++) {
		auto d = dirs[i];
		fs.ListFiles(d, [&](const std::string &name, bool is_dir) {
			if (IsOwnWorkFile(name)) {
				return;
			}
			auto path = fs.JoinPath(d, name);
			if (is_dir) {
				dirs.push_back(path);
			} else {
				files.push_back(path);
			}
		});
	}
	return files;
}

static unique_ptr<FunctionData> IdocWriteBind(ClientContext &context, CopyFunctionBindInput &input,
                                              const duckdb_compat::CopyBindNames &names,
                                              const vector<LogicalType> &sql_types) {
	auto result = make_uniq<IdocWriteBindData>();
	std::string file_column;
	vector<std::string> order_columns;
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
		} else if (StringUtil::CIEquals(key, "record_order")) {
			// one or more columns: record_order ord, record_order (document_key, record_index)
			for (auto &v : opt.second) {
				vector<Value> names;
				if (v.type().id() == LogicalTypeId::LIST) {
					names = ListValue::GetChildren(v);
				} else {
					names.push_back(v);
				}
				for (auto &n : names) {
					if (n.IsNull() || n.ToString().empty()) {
						throw BinderException("COPY (FORMAT sap_idoc): record_order must name columns");
					}
					order_columns.push_back(n.ToString());
				}
			}
			if (order_columns.empty()) {
				throw BinderException("COPY (FORMAT sap_idoc): record_order must name columns");
			}
		} else {
			throw BinderException("COPY (FORMAT sap_idoc): unrecognized option \"%s\"", key);
		}
	}
	auto is_record_type = [](const LogicalType &t) {
		return t.id() == LogicalTypeId::BLOB || t.id() == LogicalTypeId::VARCHAR;
	};
	auto statement_options = ReadStatementCopyOptions(context);
	if (!file_column.empty() && !statement_options.order_by.empty()) {
		// DuckDB 2.0's own ORDER_BY sorts the whole input and writes into data_<n> subfolders
		throw BinderException("COPY (FORMAT sap_idoc, file_column ...) orders the records of a file with "
		                      "record_order (a, b), not ORDER_BY");
	}
	if (file_column.empty()) {
		if (!order_columns.empty()) {
			throw BinderException("COPY (FORMAT sap_idoc): record_order needs file_column");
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
		for (auto &oc : order_columns) {
			auto i = find(oc, "record_order");
			if (!sql_types[i].IsIntegral()) {
				throw BinderException("COPY (FORMAT sap_idoc): record_order column \"%s\" must be an integer", oc);
			}
			result->order_cols.push_back(i);
		}
		idx_t records = 0;
		for (idx_t i = 0; i < sql_types.size(); i++) {
			if (i == result->file_col ||
			    std::find(result->order_cols.begin(), result->order_cols.end(), i) != result->order_cols.end()) {
				continue;
			}
			records++;
			result->record_col = i;
			if (!is_record_type(sql_types[i])) {
				records = 99;
			}
		}
		if (records != 1) {
			throw BinderException("COPY (FORMAT sap_idoc, file_column ...) expects, besides the file and record_order "
			                      "columns, one BLOB or VARCHAR column of raw records");
		}
	}
	if (result->grouped) {
		result->existing = statement_options.existing;
		result->existing_known = statement_options.read;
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
		auto &bind = bind_data.Cast<IdocWriteBindData>();
		// the target is a directory; the spool lives inside it and is gone after the COPY. Files are
		// renamed into place, which object stores cannot do.
		if (FileSystem::IsRemoteFile(file_path)) {
			throw IOException("COPY (FORMAT sap_idoc, file_column ...) writes into a local directory, not \"%s\"",
			                  file_path);
		}
		if (fs.FileExists(file_path)) {
			throw IOException("COPY (FORMAT sap_idoc, file_column ...): \"%s\" is a file, not a directory", file_path);
		}
		if (!fs.DirectoryExists(file_path)) {
			fs.CreateDirectory(file_path);
		} else if (bind.existing == IdocWriteBindData::Existing::REFUSE && !FilesUnder(fs, file_path).empty()) {
			// DuckDB's words for a COPY into a directory
			throw IOException("Directory \"%s\" is not empty! Enable OVERWRITE option to overwrite files (or "
			                  "OVERWRITE_OR_IGNORE to replace files of the same name only, APPEND to add files)%s",
			                  file_path,
			                  bind.existing_known ? ""
			                                      : ". The statement's options could not be read (a prepared "
			                                        "statement?): run the COPY as plain SQL");
		}
		// a name of its own, so COPYs into the same directory never share (or remove) a spool;
		// spool_dir is set only once this COPY has created it
		std::string spool;
		do {
			spool = fs.JoinPath(file_path, ".erpl_idoc_spool_" + StringUtil::Format("%016llx", (unsigned long long)
			                                                     RandomEngine().NextRandomInteger64()));
		} while (fs.DirectoryExists(spool));
		fs.CreateDirectory(spool);
		result->spool_dir = spool;
		result->sort_bytes = MaxValue<idx_t>(IdocSizeSetting(context, "erpl_idoc_copy_sort_memory"), 1);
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
	    name.find('\0') != std::string::npos || StringUtil::StartsWith(name, ".erpl_idoc_spool") ||
	    StringUtil::EndsWith(name, ".erpl_idoc.tmp")) {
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
		const idx_t nkeys = bind.order_cols.size();
		vector<Vector> order;
		vector<UnifiedVectorFormat> odata(nkeys);
		for (idx_t k = 0; k < nkeys; k++) {
			order.emplace_back(LogicalType::BIGINT, count);
			VectorOperations::Cast(context.client, input.data[bind.order_cols[k]], order[k], count);
			order[k].ToUnifiedFormat(count, odata[k]);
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
			if (name != state.last_name) {
				CheckFileName(name);
				auto folded = StringUtil::Lower(name);
				auto it = state.names_folded.find(folded);
				if (it == state.names_folded.end()) {
					state.names_folded.emplace(folded, name);
				} else if (it->second != name) {
					throw InvalidInputException("COPY (FORMAT sap_idoc): file_column gives \"%s\" and \"%s\", which "
					                            "differ only in case -- one file on Windows and macOS",
					                            it->second, name);
				}
				state.last_name = name;
			}
			rec.clear();
			AppendRecord(bind, term_len, records[ri], record_no, rec);
			// entry: name length, name, the order keys, arrival, record length, record
			const idx_t b = Hash(string_t(name)) % IdocWriteGlobalState::BUCKETS;
			auto &buf = state.spool_buf[b];
			PutRaw<uint32_t>(buf, static_cast<uint32_t>(name.size()));
			buf.append(name);
			for (idx_t k = 0; k < nkeys; k++) {
				auto oi = odata[k].sel->get_index(row);
				if (!odata[k].validity.RowIsValid(oi)) {
					throw InvalidInputException("COPY (FORMAT sap_idoc): record %llu: its order is NULL",
					                            (unsigned long long)record_no);
				}
				PutRaw<int64_t>(buf, UnifiedVectorFormat::GetData<int64_t>(odata[k])[oi]);
			}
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

// Sequential reads of a spool bucket through a buffer.
struct SpoolReader {
	FileHandle &h;
	idx_t size;
	idx_t pos = 0;
	std::string buf;
	idx_t buf_start = 0;
	idx_t window = idx_t(4) << 20; // the index scan reads ahead far; record reads use less
	SpoolReader(FileHandle &h_p) : h(h_p), size(static_cast<idx_t>(h_p.GetFileSize())) {
	}
	void Read(void *dst, idx_t n) {
		auto out = static_cast<char *>(dst);
		while (n > 0) {
			if (pos < buf_start || pos >= buf_start + buf.size()) {
				buf_start = pos;
				buf.resize(static_cast<size_t>(MinValue<idx_t>(MaxValue<idx_t>(window, n), size - pos)));
				if (buf.empty()) {
					throw IOException("COPY (FORMAT sap_idoc): its spool ends early");
				}
				h.Read(&buf[0], buf.size(), buf_start);
			}
			auto off = pos - buf_start;
			auto take = MinValue<idx_t>(n, buf.size() - off);
			memcpy(out, buf.data() + off, take);
			out += take;
			pos += take;
			n -= take;
		}
	}
};

// One spool entry, parsed: file name, order keys, arrival, record.
struct SpoolEntry {
	std::string name;
	vector<int64_t> keys;
	uint64_t arrival = 0;
	std::string rec;
};

static bool ReadEntry(SpoolReader &in, idx_t nkeys, SpoolEntry &e) {
	if (in.pos >= in.size) {
		return false;
	}
	uint32_t name_len, rec_len;
	in.Read(&name_len, 4);
	e.name.resize(name_len);
	in.Read(&e.name[0], name_len);
	e.keys.resize(nkeys);
	for (idx_t k = 0; k < nkeys; k++) {
		in.Read(&e.keys[k], 8);
	}
	in.Read(&e.arrival, 8);
	in.Read(&rec_len, 4);
	e.rec.resize(rec_len);
	in.Read(&e.rec[0], rec_len);
	return true;
}

static void AppendEntry(std::string &buf, const char *name, uint32_t name_len, const int64_t *keys, idx_t nkeys,
                        uint64_t arrival, const char *rec, uint32_t rec_len) {
	PutRaw<uint32_t>(buf, name_len);
	buf.append(name, name_len);
	for (idx_t k = 0; k < nkeys; k++) {
		PutRaw<int64_t>(buf, keys[k]);
	}
	PutRaw<uint64_t>(buf, arrival);
	PutRaw<uint32_t>(buf, rec_len);
	buf.append(rec, rec_len);
}

// The files of the grouped COPY, written in sorted order: a new temporary file whenever the name
// changes, through a 1 MB buffer.
struct GroupFilesOut {
	IdocWriteGlobalState &state;
	const char *term;
	idx_t term_len;
	std::string current;
	unique_ptr<FileHandle> out;
	std::string buf;
	GroupFilesOut(IdocWriteGlobalState &state_p, const char *term_p)
	    : state(state_p), term(term_p), term_len(strlen(term_p)) {
	}
	void Flush() {
		if (out && !buf.empty()) {
			out->Write(const_cast<char *>(buf.data()), buf.size());
			buf.clear();
		}
	}
	void Close() {
		Flush();
		if (out) {
			out->Close();
			out.reset();
		}
	}
	void Add(const char *name, idx_t name_len, const char *rec, idx_t rec_len) {
		if (!out || current.size() != name_len || memcmp(current.data(), name, name_len) != 0) {
			Close();
			current.assign(name, name_len);
			auto target = state.fs.JoinPath(state.target_path, current);
			auto tmp = state.fs.JoinPath(state.target_path, "." + current + ".erpl_idoc.tmp");
			state.staged.emplace_back(tmp, target);
			out = state.fs.OpenFile(tmp, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		}
		buf.append(rec, rec_len);
		buf.append(term, term_len);
		if (buf.size() >= (idx_t(1) << 20)) {
			Flush();
		}
	}
};

// Entries held in memory: parsed in place, sorted by (file, order keys, arrival), handed out in order.
struct EntryBlock {
	struct Ref {
		const char *name;
		uint32_t name_len;
		uint32_t rec_len;
		const int64_t *keys; // unaligned-safe copies live in `keys` below
		uint64_t arrival;
		const char *rec;
	};
	vector<Ref> refs;
	vector<int64_t> keys;
	void Parse(const std::string &data, idx_t nkeys) {
		refs.clear();
		keys.clear();
		for (size_t pos = 0; pos < data.size();) {
			Ref r;
			memcpy(&r.name_len, &data[pos], 4);
			r.name = &data[pos + 4];
			pos += 4 + r.name_len;
			for (idx_t k = 0; k < nkeys; k++) {
				int64_t key;
				memcpy(&key, &data[pos + 8 * k], 8);
				keys.push_back(key);
			}
			pos += 8 * nkeys;
			memcpy(&r.arrival, &data[pos], 8);
			memcpy(&r.rec_len, &data[pos + 8], 4);
			r.rec = &data[pos + 12];
			pos += 12 + r.rec_len;
			refs.push_back(r);
		}
		for (idx_t i = 0; i < refs.size(); i++) {
			refs[i].keys = keys.data() + i * nkeys;
		}
	}
	void Sort(idx_t nkeys) {
		std::sort(refs.begin(), refs.end(), [nkeys](const Ref &x, const Ref &y) {
			int c = memcmp(x.name, y.name, MinValue(x.name_len, y.name_len));
			if (c != 0 || x.name_len != y.name_len) {
				return c != 0 ? c < 0 : x.name_len < y.name_len;
			}
			for (idx_t k = 0; k < nkeys; k++) {
				if (x.keys[k] != y.keys[k]) {
					return x.keys[k] < y.keys[k];
				}
			}
			return x.arrival < y.arrival;
		});
	}
};

static bool EntryLess(const SpoolEntry &x, const SpoolEntry &y) {
	if (x.name != y.name) {
		return x.name < y.name;
	}
	if (x.keys != y.keys) {
		return x.keys < y.keys;
	}
	return x.arrival < y.arrival;
}

// Grouped mode, at the end, one bucket at a time: a bucket of up to sort_bytes is sorted in
// memory and written; a larger one (a skewed group: one file for everything) is cut into sorted runs
// of that size on disk, which are merged while the files are written. Memory stays near
// sort_bytes (erpl_idoc_copy_sort_memory, 256 MB) whatever the input. Every file goes to a temporary name and is renamed into place
// only when all are written, so a COPY that fails publishes nothing; a published file replaces one
// of the same name.

static std::string ReadWhole(FileSystem &fs, const std::string &path) {
	auto h = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
	std::string data(static_cast<size_t>(h->GetFileSize()), '\0');
	if (!data.empty()) {
		h->Read(&data[0], data.size(), 0);
	}
	return data;
}

static void FinalizeGroups(const IdocWriteBindData &bind, IdocWriteGlobalState &state) {
	const idx_t nkeys = bind.order_cols.size();
	GroupFilesOut files(state, Terminator(bind));
	for (idx_t b = 0; b < IdocWriteGlobalState::BUCKETS; b++) {
		SpoolFlush(state, b);
		if (!state.spool_file[b]) {
			continue;
		}
		const auto bucket = state.BucketPath(b);
		const idx_t size = static_cast<idx_t>(state.spool_file[b]->GetFileSize());
		state.spool_file[b]->Close();
		state.spool_file[b].reset();
		EntryBlock block;
		if (size <= state.sort_bytes) {
			auto data = ReadWhole(state.fs, bucket);
			block.Parse(data, nkeys);
			block.Sort(nkeys);
			for (auto &r : block.refs) {
				files.Add(r.name, r.name_len, r.rec, r.rec_len);
			}
			files.Close();
			state.fs.RemoveFile(bucket);
			continue;
		}
		// runs: read about GROUP_SORT_BYTES of whole entries, sort, write
		// at most 256 runs, so the merge never holds more files open, however small the setting
		const idx_t run_bytes = MaxValue<idx_t>(state.sort_bytes, size / 256 + 1);
		vector<std::string> runs;
		{
			auto h = state.fs.OpenFile(bucket, FileFlags::FILE_FLAGS_READ);
			SpoolReader in(*h);
			SpoolEntry e;
			std::string chunk, run;
			while (in.pos < in.size) {
				chunk.clear();
				while (chunk.size() < run_bytes && ReadEntry(in, nkeys, e)) {
					AppendEntry(chunk, e.name.data(), static_cast<uint32_t>(e.name.size()), e.keys.data(), nkeys,
					            e.arrival, e.rec.data(), static_cast<uint32_t>(e.rec.size()));
				}
				block.Parse(chunk, nkeys);
				block.Sort(nkeys);
				auto path = bucket + ".run" + std::to_string(runs.size());
				runs.push_back(path);
				auto out = state.fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
				run.clear();
				for (auto &r : block.refs) {
					AppendEntry(run, r.name, r.name_len, r.keys, nkeys, r.arrival, r.rec, r.rec_len);
					if (run.size() >= (idx_t(1) << 20)) {
						out->Write(const_cast<char *>(run.data()), run.size());
						run.clear();
					}
				}
				if (!run.empty()) {
					out->Write(const_cast<char *>(run.data()), run.size());
				}
				out->Close();
			}
			std::string().swap(chunk);
			block = EntryBlock();
		}
		state.fs.RemoveFile(bucket);
		// merge the runs into the files
		vector<unique_ptr<FileHandle>> handles;
		vector<unique_ptr<SpoolReader>> readers;
		vector<SpoolEntry> heads(runs.size());
		vector<bool> live(runs.size());
		for (idx_t i = 0; i < runs.size(); i++) {
			handles.push_back(state.fs.OpenFile(runs[i], FileFlags::FILE_FLAGS_READ));
			readers.push_back(make_uniq<SpoolReader>(*handles.back()));
			readers.back()->window = idx_t(1) << 20;
			live[i] = ReadEntry(*readers[i], nkeys, heads[i]);
		}
		while (true) {
			idx_t best = runs.size();
			for (idx_t i = 0; i < runs.size(); i++) {
				if (live[i] && (best == runs.size() || EntryLess(heads[i], heads[best]))) {
					best = i;
				}
			}
			if (best == runs.size()) {
				break;
			}
			auto &h = heads[best];
			files.Add(h.name.data(), h.name.size(), h.rec.data(), h.rec.size());
			live[best] = ReadEntry(*readers[best], nkeys, heads[best]);
		}
		files.Close();
		readers.clear();
		handles.clear();
		for (auto &r : runs) {
			state.fs.RemoveFile(r);
		}
	}
	// every file is written: publish them all -- after checking that each can be, so a name taken
	// by a directory fails the COPY before any file is renamed into place
	for (auto &st : state.staged) {
		if (state.fs.DirectoryExists(st.second)) {
			throw IOException("COPY (FORMAT sap_idoc): cannot write \"%s\": a directory of that name exists; "
			                  "nothing was written",
			                  st.second);
		}
		if (bind.existing == IdocWriteBindData::Existing::APPEND && state.fs.FileExists(st.second)) {
			throw IOException("COPY (FORMAT sap_idoc): \"%s\" exists, and APPEND never replaces a file; nothing "
			                  "was written",
			                  st.second);
		}
	}
	if (bind.existing == IdocWriteBindData::Existing::OVERWRITE) {
		// the directory is to hold what this COPY wrote, as with DuckDB's OVERWRITE
		for (auto &f : FilesUnder(state.fs, state.target_path)) {
			state.fs.RemoveFile(f);
		}
	}
	for (auto &st : state.staged) {
		if (state.fs.FileExists(st.second)) {
			state.fs.RemoveFile(st.second);
		}
		state.fs.MoveFile(st.first, st.second);
	}
	state.published = true;
	state.RemoveSpool();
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

// The options COPY (FORMAT sap_idoc) takes. record_order is a column list: DuckDB 2.0 then keeps a bare
// column name as text; DuckDB 1.5 refuses a list for a typed option, so there it is ANY. (DuckDB 2.0's
// own ORDER_BY sorts the input and writes data_<n> subfolders -- not what a grouped COPY wants.) The
// options map is keyed by Identifier on 2.0 and by string on 1.5 -- the shape tells them apart.
static void IdocCopyOptions(ClientContext &, CopyOptionsInput &input) {
	using Key = typename std::decay<decltype(input.options)>::type::key_type;
	const bool identifiers = !std::is_same<Key, std::string>::value;
	auto set = [&](const char *name, const LogicalType &type) {
		input.options[Key(name)] = CopyOption(type, CopyOptionMode::WRITE_ONLY);
	};
	set("framing", LogicalType::VARCHAR);
	set("dict", LogicalType::VARCHAR);
	set("validate", LogicalType::BOOLEAN);
	set("file_column", LogicalType::VARCHAR);
	set("record_order", identifiers ? LogicalType::LIST(LogicalType::VARCHAR) : LogicalType::ANY);
}

void RegisterIdocCopyFunction(ExtensionLoader &loader) {
	CopyFunction info("sap_idoc");
	info.copy_options = IdocCopyOptions;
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
