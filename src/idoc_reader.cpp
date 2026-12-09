#include "duckdb.hpp"

#include "idoc_functions.hpp"
#include "idoc_format.hpp"
#include "idoc_multifile.hpp"
#include "idoc_doc.hpp"
#include "telemetry.hpp"
#include "erpl_idoc_banner.hpp"
#include "duckdb_compat.hpp"

namespace duckdb {

using erpl_idoc::EDI_DC40_FIELDS;
using erpl_idoc::EDI_DD40_FIELDS;
using erpl_idoc::Framing;
using erpl_idoc::GetFieldRaw;
using erpl_idoc::RTrim;

enum class ReaderKind { DATA, CONTROL, RAW };

// Bind data shared by all three readers: the resolved file list + options.
struct IdocReadBindData : public TableFunctionData {
	vector<std::string> files;
	bool has_framing_override = false;
	Framing framing_override = Framing::FIXED;
	bool lenient = false;
	bool with_filename = false;
	erpl_idoc::TextEncoding encoding = erpl_idoc::TextEncoding::UTF8;
	ReaderKind kind = ReaderKind::DATA;
};

// Common bind: (VARCHAR path/glob or LIST(VARCHAR)) + named params.
static void ParseCommonBindArgs(ClientContext &context, TableFunctionBindInput &input, IdocReadBindData &bind) {
	bind.files = IdocResolvePaths(context, input.inputs[0]);
	auto &np = input.named_parameters;
	if (auto p_framing = duckdb_compat::FindNamedParameter(np, "framing"); p_framing && !p_framing->IsNull()) {
		bind.has_framing_override = true;
		bind.framing_override = erpl_idoc::FramingFromString(p_framing->GetValue<string>());
	}
	if (auto p_lenient = duckdb_compat::FindNamedParameter(np, "lenient"); p_lenient && !p_lenient->IsNull()) {
		bind.lenient = p_lenient->GetValue<bool>();
	}
	if (auto p_encoding = duckdb_compat::FindNamedParameter(np, "encoding"); p_encoding && !p_encoding->IsNull()) {
		bind.encoding = CheckedEncodingParam(*p_encoding);
	}
	if (auto p_filename = duckdb_compat::FindNamedParameter(np, "filename"); p_filename && !p_filename->IsNull()) {
		bind.with_filename = p_filename->GetValue<bool>();
	}
}

static void MaybeAddFilenameColumn(const IdocReadBindData &bind, vector<LogicalType> &return_types,
                                   duckdb_compat::BindNames &names) {
	if (bind.with_filename) {
		names.emplace_back("filename");
		return_types.push_back(LogicalType::VARCHAR);
	}
}

// Init: build the parallel work queue (global) and the per-thread streamer (local).
// Only the control reader may parse IDoc-XML (its records are self-describing);
// data/raw operate on the flat form.
static idx_t BaseColumns(ReaderKind kind) {
	return kind == ReaderKind::DATA ? 8 : kind == ReaderKind::CONTROL ? 1 + EDI_DC40_FIELDS.size() : 4;
}

static unique_ptr<GlobalTableFunctionState> IdocInitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<IdocReadBindData>();
	auto g = MakeIdocGlobal(context, bind.files, bind.lenient, bind.has_framing_override, bind.framing_override,
	                        bind.kind == ReaderKind::CONTROL);
	g->Cast<IdocGlobalState>().column_ids =
	    IdocProjection(input, BaseColumns(bind.kind) + (bind.with_filename ? 1 : 0));
	return g;
}
static unique_ptr<LocalTableFunctionState> IdocInitLocal(ExecutionContext &, TableFunctionInitInput &,
                                                         GlobalTableFunctionState *) {
	return MakeIdocLocal();
}

// ---------------------------------------------------------------------------
// sap_idoc_read  — generic long data-record schema
// ---------------------------------------------------------------------------

static unique_ptr<FunctionData> ReadIdocBind(ClientContext &context, TableFunctionBindInput &input,
                                             vector<LogicalType> &return_types, duckdb_compat::BindNames &names) {
	auto bind = make_uniq<IdocReadBindData>();
	ParseCommonBindArgs(context, input, *bind);
	bind->kind = ReaderKind::DATA;
	PostHogTelemetry::Instance().RecordFunctionCall("sap_idoc_read");

	names = {"document_key", "docnum", "segnum", "segnam", "psgnum", "hlevel", "mandt", "sdata"};
	return_types = {LogicalType::BIGINT,  LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR};
	MaybeAddFilenameColumn(*bind, return_types, names);
	return std::move(bind);
}

static void ReadIdocScanInner(ClientContext &context, TableFunctionInput &data_p, DataChunk &output);
static void ReadIdocScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	IdocScanNamed(data_p, [&] { ReadIdocScanInner(context, data_p, output); });
}

static void ReadIdocScanInner(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<IdocReadBindData>();
	auto &g = data_p.global_state->Cast<IdocGlobalState>();
	auto &l = data_p.local_state->Cast<IdocLocalState>();
	// column -> EDI_DD40 field: docnum, segnum, segnam, psgnum, hlevel, mandt (right-trimmed, not decoded)
	static const idx_t header_field[] = {0, 2, 3, 0, 4, 5, 1};
	idx_t out_row = 0;
	while (out_row < STANDARD_VECTOR_SIZE && IdocPeek(context, g, l, out_row == 0)) {
		auto &rec = l.pending;
		if (rec.is_control) {
			IdocConsume(l); // sap_idoc_read only surfaces data records
			continue;
		}
		l.slicer.Reset(rec.bytes, bind.encoding);
		for (idx_t j = 0; j < g.column_ids.size(); j++) {
			auto c = g.column_ids[j];
			auto &v = output.data[j];
			if (c == 0) {
				duckdb_compat::FlatData<int64_t>(v)[out_row] = rec.document_key;
			} else if (c >= 1 && c <= 6) {
				IdocPutString(v, out_row, l.slicer.Field(EDI_DD40_FIELDS[header_field[c]], false, true));
			} else if (c == 7) {
				IdocPutString(v, out_row, l.slicer.Field(EDI_DD40_FIELDS[6], true, false)); // SDATA, decoded
			} else if (c == 8 && bind.with_filename) {
				IdocPutString(v, out_row, {l.current_file.data(), l.current_file.size()});
			} else {
				FlatVector::SetNull(v, out_row, true);
			}
		}
		IdocConsume(l);
		out_row++;
	}
	duckdb_compat::SetChildCardinality(output, out_row);
}

// ---------------------------------------------------------------------------
// sap_idoc_read_control  — typed EDI_DC40 (36 fields)
// ---------------------------------------------------------------------------

static unique_ptr<FunctionData> ReadIdocControlBind(ClientContext &context, TableFunctionBindInput &input,
                                                    vector<LogicalType> &return_types, duckdb_compat::BindNames &names) {
	auto bind = make_uniq<IdocReadBindData>();
	ParseCommonBindArgs(context, input, *bind);
	bind->kind = ReaderKind::CONTROL;
	PostHogTelemetry::Instance().RecordFunctionCall("sap_idoc_read_control");

	names.emplace_back("document_key");
	return_types.push_back(LogicalType::BIGINT);
	for (auto &f : EDI_DC40_FIELDS) {
		std::string lower;
		for (const char *p = f.name; *p; p++) {
			lower += static_cast<char>(tolower(static_cast<unsigned char>(*p)));
		}
		names.emplace_back(lower);
		return_types.push_back(LogicalType::VARCHAR);
	}
	MaybeAddFilenameColumn(*bind, return_types, names);
	return std::move(bind);
}

static void ReadIdocControlScanInner(ClientContext &context, TableFunctionInput &data_p, DataChunk &output);
static void ReadIdocControlScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	IdocScanNamed(data_p, [&] { ReadIdocControlScanInner(context, data_p, output); });
}

static void ReadIdocControlScanInner(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<IdocReadBindData>();
	auto &g = data_p.global_state->Cast<IdocGlobalState>();
	auto &l = data_p.local_state->Cast<IdocLocalState>();
	const idx_t nfields = EDI_DC40_FIELDS.size();
	idx_t out_row = 0;
	while (out_row < STANDARD_VECTOR_SIZE && IdocPeek(context, g, l, out_row == 0)) {
		auto &rec = l.pending;
		if (!rec.is_control) {
			IdocConsume(l);
			continue;
		}
		// IDoc-XML control values were already parsed as UTF-8 text; only flat bytes need decoding.
		l.slicer.Reset(rec.bytes, l.is_xml ? erpl_idoc::TextEncoding::UTF8 : bind.encoding);
		for (idx_t j = 0; j < g.column_ids.size(); j++) {
			auto c = g.column_ids[j];
			auto &v = output.data[j];
			if (c == 0) {
				duckdb_compat::FlatData<int64_t>(v)[out_row] = rec.document_key;
			} else if (c >= 1 && c <= nfields) {
				IdocPutString(v, out_row, l.slicer.Field(EDI_DC40_FIELDS[c - 1], true, true));
			} else if (c == nfields + 1 && bind.with_filename) {
				IdocPutString(v, out_row, {l.current_file.data(), l.current_file.size()});
			} else {
				FlatVector::SetNull(v, out_row, true);
			}
		}
		IdocConsume(l);
		out_row++;
	}
	duckdb_compat::SetChildCardinality(output, out_row);
}

// ---------------------------------------------------------------------------
// sap_idoc_read_raw  — one row per physical record, exact bytes (round-trip source)
// ---------------------------------------------------------------------------

static unique_ptr<FunctionData> ReadIdocRawBind(ClientContext &context, TableFunctionBindInput &input,
                                                vector<LogicalType> &return_types, duckdb_compat::BindNames &names) {
	auto bind = make_uniq<IdocReadBindData>();
	ParseCommonBindArgs(context, input, *bind);
	bind->kind = ReaderKind::RAW;
	PostHogTelemetry::Instance().RecordFunctionCall("sap_idoc_read_raw");

	names = {"document_key", "record_index", "record_type", "raw_record"};
	return_types = {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::VARCHAR, LogicalType::BLOB};
	MaybeAddFilenameColumn(*bind, return_types, names);
	return std::move(bind);
}

static void ReadIdocRawScanInner(ClientContext &context, TableFunctionInput &data_p, DataChunk &output);
static void ReadIdocRawScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	IdocScanNamed(data_p, [&] { ReadIdocRawScanInner(context, data_p, output); });
}

static void ReadIdocRawScanInner(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<IdocReadBindData>();
	auto &g = data_p.global_state->Cast<IdocGlobalState>();
	auto &l = data_p.local_state->Cast<IdocLocalState>();
	idx_t out_row = 0;
	while (out_row < STANDARD_VECTOR_SIZE && IdocPeek(context, g, l, out_row == 0)) {
		auto &rec = l.pending;
		for (idx_t j = 0; j < g.column_ids.size(); j++) {
			auto c = g.column_ids[j];
			auto &v = output.data[j];
			if (c == 0) {
				duckdb_compat::FlatData<int64_t>(v)[out_row] = rec.document_key;
			} else if (c == 1) {
				duckdb_compat::FlatData<int64_t>(v)[out_row] = rec.record_index;
			} else if (c == 2) {
				IdocPutString(v, out_row, {rec.is_control ? "C" : "D", 1});
			} else if (c == 3) {
				duckdb_compat::FlatData<string_t>(v)[out_row] = StringVector::AddStringOrBlob(v, rec.bytes);
			} else if (c == 4 && bind.with_filename) {
				IdocPutString(v, out_row, {l.current_file.data(), l.current_file.size()});
			} else {
				FlatVector::SetNull(v, out_row, true);
			}
		}
		IdocConsume(l);
		out_row++;
	}
	duckdb_compat::SetChildCardinality(output, out_row);
}

// ---------------------------------------------------------------------------
// Registration
// ---------------------------------------------------------------------------

static void AddReaderParams(TableFunction &f) {
	duckdb_compat::AddNamedParameter(f, "filename", LogicalType::BOOLEAN); // add a source-file column
	duckdb_compat::AddNamedParameter(f, "encoding", LogicalType::VARCHAR); // 'utf-8' (default) | 'latin-1' | 'cp1252'
	duckdb_compat::AddNamedParameter(f, "lenient", LogicalType::BOOLEAN);  // salvage complete records
	duckdb_compat::AddNamedParameter(f, "framing", LogicalType::VARCHAR);  // 'fixed' | 'lf' | 'crlf'
}

// Build an overload set for a reader: the first argument is either a VARCHAR
// path/glob or a LIST(VARCHAR) of paths/globs; everything else is shared.
static TableFunctionSet MakeReaderSet(const string &name, table_function_t scan, table_function_bind_t bind,
                                      table_function_init_global_t init) {
	TableFunctionSet set(duckdb_compat::FunctionName(name));
	for (auto &first : vector<LogicalType> {LogicalType::VARCHAR, LogicalType::LIST(LogicalType::VARCHAR)}) {
		TableFunction f(duckdb_compat::FunctionName(name), {first}, scan, bind, init, IdocInitLocal);
		f.projection_pushdown = true; // only the columns a query reads are decoded
		f.get_partition_data = IdocPartitionData; // file order under parallel reading
		AddReaderParams(f);
		set.AddFunction(std::move(f));
	}
	return set;
}

void RegisterIdocReaderFunctions(ExtensionLoader &loader) {
	RegisterDocTableFunctionSet(
	    loader, MakeReaderSet("sap_idoc_read", DATAZOO_GUARD(ERPL_IDOC_BANNER, ReadIdocScan),
	                      DATAZOO_GUARD(ERPL_IDOC_BANNER, ReadIdocBind), IdocInitGlobal),
	    "Read one or many SAP IDoc flat files as generic long rows: one row per data (EDI_DD40) record with "
	    "document_key, docnum, segnum, segnam, psgnum, hlevel, mandt and the raw 1000-char SDATA. The path may "
	    "be a single file, a glob ('dir/*.idoc', 's3://bucket/idocs/*.idoc') resolved over DuckDB's filesystem, "
	    "or a LIST of paths. Framing is auto-detected; 'lenient' salvages truncated files, 'encoding' decodes "
	    "non-UTF-8 SDATA ('utf-8', 'latin-1' or 'cp1252'), and 'filename := true' adds the source-file column.",
	    {"SELECT * FROM sap_idoc_read('flight.idoc')",
	     "SELECT filename, segnam FROM sap_idoc_read('corpus/*.idoc', filename=true)",
	     "SELECT * FROM sap_idoc_read(['a.idoc', 'b.idoc'])"},
	    {"path", "filename", "encoding", "lenient", "framing"});

	RegisterDocTableFunctionSet(
	    loader, MakeReaderSet("sap_idoc_read_control", DATAZOO_GUARD(ERPL_IDOC_BANNER, ReadIdocControlScan),
	                      DATAZOO_GUARD(ERPL_IDOC_BANNER, ReadIdocControlBind), IdocInitGlobal),
	    "Read the typed control record(s) of one or many SAP IDoc flat (or XML) files — all 36 EDI_DC40 fields "
	    "(tabnam, docnum, idoctyp, mestyp, sndprn, rcvprn, …) plus a document_key. One row per IDoc; accepts a "
	    "single path, a glob, or a LIST of paths, and 'filename := true'.",
	    {"SELECT idoctyp, mestyp, sndprn FROM sap_idoc_read_control('flight.idoc')",
	     "SELECT filename, idoctyp FROM sap_idoc_read_control('corpus/*.idoc', filename=true)"},
	    {"path", "filename", "encoding", "lenient", "framing"});

	RegisterDocTableFunctionSet(
	    loader, MakeReaderSet("sap_idoc_read_raw", DATAZOO_GUARD(ERPL_IDOC_BANNER, ReadIdocRawScan),
	                      DATAZOO_GUARD(ERPL_IDOC_BANNER, ReadIdocRawBind), IdocInitGlobal),
	    "Read every physical record of one or many SAP IDoc flat files with exact bytes: document_key, "
	    "record_index, record_type ('C' control / 'D' data) and raw_record (BLOB). Byte-exact source for the "
	    "writer — COPY (…) TO … (FORMAT sap_idoc). Accepts a single path, a glob, or a LIST, and 'filename := true'.",
	    {"COPY (SELECT raw_record FROM sap_idoc_read_raw('f.idoc') ORDER BY record_index) TO 'g.idoc' (FORMAT "
	     "sap_idoc)"},
	    {"path", "filename", "encoding", "lenient", "framing"});
}

} // namespace duckdb
