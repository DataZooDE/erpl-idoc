#include "idoc_child_connection.hpp"
#include "idoc_typed_rules.hpp"
#include "duckdb.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/common/types/date.hpp"

#include "idoc_functions.hpp"
#include "idoc_format.hpp"
#include "idoc_dict_source.hpp"
#include "idoc_multifile.hpp"
#include "idoc_doc.hpp"
#include "telemetry.hpp"

#include <algorithm>
#include <cctype>
#include <map>
#include "erpl_idoc_banner.hpp"
#include "duckdb_compat.hpp"

namespace duckdb {

using erpl_idoc::EDI_DD40_FIELDS;
using erpl_idoc::Framing;
using erpl_idoc::GetFieldRaw;
using erpl_idoc::ParsedIdoc;
using erpl_idoc::RTrim;

struct ReadSegmentBindData : public TableFunctionData {
	vector<std::string> files;
	std::string segnam; // the segment type, also when a definition (E2...) was named
	erpl_idoc::SegmentNames segment_names; // a record's SEGNAM may be a definition (SAP's file port)
	bool has_framing_override = false;
	Framing framing_override = Framing::FIXED;
	bool lenient = false;
	bool with_filename = false;
	erpl_idoc::TextEncoding encoding = erpl_idoc::TextEncoding::UTF8;
	bool typed = false;
	bool strict = true;
	vector<TypedFieldRule> fields;
};

static unique_ptr<FunctionData> ReadSegmentBind(ClientContext &context, TableFunctionBindInput &input,
                                                vector<LogicalType> &return_types, duckdb_compat::BindNames &names) {
	auto bind = make_uniq<ReadSegmentBindData>();
	bind->files = IdocResolvePaths(context, input.inputs[0]);
	bind->segnam = StringUtil::Upper(input.inputs[1].GetValue<string>()); // case-insensitive (#67)
	auto dict = input.inputs[2].GetValue<string>();
	PostHogTelemetry::Instance().RecordFunctionCall("sap_idoc_read_segment");

	auto &np = input.named_parameters;
	if (auto p_framing = duckdb_compat::FindNamedParameter(np, "framing"); p_framing && !p_framing->IsNull()) {
		bind->has_framing_override = true;
		bind->framing_override = erpl_idoc::FramingFromString(p_framing->GetValue<string>());
	}
	if (auto p_lenient = duckdb_compat::FindNamedParameter(np, "lenient"); p_lenient && !p_lenient->IsNull()) {
		bind->lenient = p_lenient->GetValue<bool>();
	}
	if (auto p_encoding = duckdb_compat::FindNamedParameter(np, "encoding"); p_encoding && !p_encoding->IsNull()) {
		bind->encoding = CheckedEncodingParam(*p_encoding);
	}
	if (auto p_filename = duckdb_compat::FindNamedParameter(np, "filename"); p_filename && !p_filename->IsNull()) {
		bind->with_filename = p_filename->GetValue<bool>();
	}
	if (auto p_typed = duckdb_compat::FindNamedParameter(np, "typed"); p_typed && !p_typed->IsNull()) {
		bind->typed = p_typed->GetValue<bool>();
	}
	if (auto p_strict = duckdb_compat::FindNamedParameter(np, "strict"); p_strict && !p_strict->IsNull()) {
		if (!bind->typed) {
			throw BinderException("sap_idoc_read_segment: strict requires typed := true");
		}
		bind->strict = p_strict->GetValue<bool>();
	}

	// A segment definition (E2EDK01005) names its segment type (E1EDK01), as in a file-port file.
	bind->segment_names = LoadSegmentNames(context, dict, "sap_idoc_read_segment");
	bind->segnam = bind->segment_names.Resolve(bind->segnam);

	// Load the slicing rules for this segment from the dictionary relation. `decimals` is an optional
	// dictionary column (SAP's own field list does not carry it); it scales DEC/CURR/QUAN when typed.
	auto child_con = IdocChildConnection(context);
	auto &con = *child_con;
	string decimals_expr = "NULL";
	auto probe = bind->typed ? con.Query("SELECT * FROM " + DictSource(context, dict) + " LIMIT 0") : nullptr;
	if (probe && !probe->HasError()) {
		for (auto &col : duckdb_compat::ResultNames(*probe)) {
			if (UpperAscii(col) == "DECIMALS") {
				// TRY_CAST: a CSV may type the column as text; a non-numeric entry just means "not supplied"
				decimals_expr = "TRY_CAST(\"" + StringUtil::Replace(col, "\"", "\"\"") + "\" AS BIGINT)";
			}
		}
	}
	auto query = "SELECT field_name, \"offset\", length, datatype, " + decimals_expr + " FROM " + DictSource(context, dict) +
	             " WHERE upper(segnam) = '" + DictSqlEscape(bind->segnam) + "' ORDER BY field_pos";
	auto result = con.Query(query);
	if (result->HasError()) {
		throw BinderException("sap_idoc_read_segment: failed to read dictionary: " + DictErrorLine(result->GetError()));
	}
	auto result_rows = duckdb_compat::FetchRows(*result);
	if (result_rows.size() == 0) {
		throw BinderException("sap_idoc_read_segment: dictionary has no fields for segment '%s'", bind->segnam);
	}

	names = {"document_key", "segnum"};
	return_types = {LogicalType::BIGINT, LogicalType::VARCHAR};
	for (idx_t i = 0; i < result_rows.size(); i++) {
		TypedFieldRule rule;
		rule.name = result_rows[i][0].ToString();
		rule.offset = result_rows[i][1].GetValue<int64_t>();
		rule.length = result_rows[i][2].GetValue<int64_t>();
		auto dt = result_rows[i][3];
		rule.datatype = dt.IsNull() ? "" : dt.ToString();
		auto decimals = result_rows[i][4];
		rule.decimals = decimals.IsNull() ? -1 : decimals.GetValue<int64_t>();
		if (rule.offset < 0 || rule.length < 0 || rule.offset > static_cast<int64_t>(erpl_idoc::SDATA_LEN) ||
		    rule.length > static_cast<int64_t>(erpl_idoc::SDATA_LEN) - rule.offset) {
			throw BinderException("sap_idoc_read_segment: field '%s' offset/length out of SDATA bounds", rule.name);
		}
		if (bind->typed) {
			ApplyTypedMapping(rule);
		}
		// lower-case the column name (SAP dict names are upper-case)
		std::string lower;
		for (char c : rule.name) {
			lower += static_cast<char>(tolower(static_cast<unsigned char>(c)));
		}
		names.emplace_back(lower);
		return_types.push_back(rule.type); // VARCHAR unless typed := true maps this field's datatype
		bind->fields.push_back(std::move(rule));
	}
	if (bind->with_filename) {
		names.emplace_back("filename");
		return_types.push_back(LogicalType::VARCHAR);
	}
	return std::move(bind);
}

static unique_ptr<GlobalTableFunctionState> ReadSegmentInitGlobal(ClientContext &context,
                                                                  TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ReadSegmentBindData>();
	auto g = MakeIdocGlobal(context, bind.files, bind.lenient, bind.has_framing_override, bind.framing_override,
	                        /*allow_xml_control=*/false);
	g->Cast<IdocGlobalState>().column_ids = IdocProjection(input, 2 + bind.fields.size() + (bind.with_filename ? 1 : 0));
	return g;
}
static unique_ptr<LocalTableFunctionState> TypedInitLocal(ExecutionContext &, TableFunctionInitInput &,
                                                          GlobalTableFunctionState *) {
	return MakeIdocLocal();
}

// SEGNUM as a plain number for messages: '000002' or '     2' -> '2' (#67)
static std::string SegnumText(const std::string &raw) {
	auto i = raw.find_first_not_of(" 0");
	return i == std::string::npos ? std::string("0") : RTrim(raw.substr(i));
}

static void ReadSegmentScanInner(ClientContext &context, TableFunctionInput &data_p, DataChunk &output);
static void ReadSegmentScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	IdocScanNamed(data_p, [&] { ReadSegmentScanInner(context, data_p, output); });
}

static void ReadSegmentScanInner(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<ReadSegmentBindData>();
	auto &g = data_p.global_state->Cast<IdocGlobalState>();
	auto &l = data_p.local_state->Cast<IdocLocalState>();
	const idx_t nfields = bind.fields.size();
	idx_t out_row = 0;
	while (out_row < STANDARD_VECTOR_SIZE && IdocPeek(context, g, l, out_row == 0)) {
		auto &rec = l.pending;
		if (rec.is_control) {
			IdocConsume(l);
			continue;
		}
		l.slicer.Reset(rec.bytes, bind.encoding);
		auto segnam = l.slicer.Field(EDI_DD40_FIELDS[0], false, true);
		if ((segnam.size != bind.segnam.size() || memcmp(segnam.data, bind.segnam.data(), segnam.size) != 0) &&
		    bind.segment_names.Resolve(std::string(segnam.data, segnam.size)) != bind.segnam) {
			IdocConsume(l);
			continue;
		}
		for (idx_t j = 0; j < g.column_ids.size(); j++) {
			auto c = g.column_ids[j];
			auto &v = output.data[j];
			if (c == 0) {
				duckdb_compat::FlatData<int64_t>(v)[out_row] = rec.document_key;
			} else if (c == 1) {
				IdocPutString(v, out_row, l.slicer.Field(EDI_DD40_FIELDS[3], false, true)); // SEGNUM
			} else if (c >= 2 && c < 2 + nfields) {
				auto &f = bind.fields[c - 2];
				if (f.kind == TypedFieldRule::Kind::TEXT) {
					IdocPutString(v, out_row, l.slicer.SdataField(f.offset, f.length, true));
					continue;
				}
				auto cut = l.slicer.SdataField(f.offset, f.length, false);
				std::string text(cut.data, cut.size);
				if (!IdocWriteTyped(f, text, v, out_row)) {
					if (bind.strict) {
						throw InvalidInputException(
						    "sap_idoc_read_segment: field '%s' (%s) has invalid value '%s' (expected %s) in segment %s #%s "
						    "of document %d in '%s'; pass strict := false to read it as NULL",
						    f.name, f.datatype, RTrim(text), ExpectedShape(f), bind.segnam,
						    SegnumText(GetFieldRaw(rec.bytes, EDI_DD40_FIELDS[3])),
						    static_cast<int64_t>(rec.document_key), l.current_file);
					}
					FlatVector::SetNull(v, out_row, true);
				}
			} else if (c == 2 + nfields && bind.with_filename) {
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

// --- sap_idoc_read_fields: decode ALL fields of ALL records in one call ---------
// Long form (one row per field), dictionary-driven, byte-correct — the same slicing
// as sap_idoc_read_segment, but across every segment at once and without per-segment
// calls or manual offset math.
struct ReadFieldsBindData : public TableFunctionData {
	vector<std::string> files;
	bool has_framing_override = false;
	Framing framing_override = Framing::FIXED;
	bool lenient = false;
	bool include_unknown = true;
	bool with_filename = false;
	erpl_idoc::TextEncoding encoding = erpl_idoc::TextEncoding::UTF8;
	std::map<std::string, vector<TypedFieldRule>> fields_by_seg;
	erpl_idoc::SegmentNames segment_names; // a record's SEGNAM may be a definition (SAP's file port)
};

static unique_ptr<FunctionData> ReadFieldsBind(ClientContext &context, TableFunctionBindInput &input,
                                               vector<LogicalType> &return_types, duckdb_compat::BindNames &names) {
	auto bind = make_uniq<ReadFieldsBindData>();
	bind->files = IdocResolvePaths(context, input.inputs[0]);
	auto dict = input.inputs[1].GetValue<string>();
	PostHogTelemetry::Instance().RecordFunctionCall("sap_idoc_read_fields");

	auto &np = input.named_parameters;
	if (auto p_framing = duckdb_compat::FindNamedParameter(np, "framing"); p_framing && !p_framing->IsNull()) {
		bind->has_framing_override = true;
		bind->framing_override = erpl_idoc::FramingFromString(p_framing->GetValue<string>());
	}
	if (auto p_lenient = duckdb_compat::FindNamedParameter(np, "lenient"); p_lenient && !p_lenient->IsNull()) {
		bind->lenient = p_lenient->GetValue<bool>();
	}
	if (auto p_encoding = duckdb_compat::FindNamedParameter(np, "encoding"); p_encoding && !p_encoding->IsNull()) {
		bind->encoding = CheckedEncodingParam(*p_encoding);
	}
	if (auto p_include_unknown = duckdb_compat::FindNamedParameter(np, "include_unknown"); p_include_unknown && !p_include_unknown->IsNull()) {
		bind->include_unknown = p_include_unknown->GetValue<bool>();
	}
	if (auto p_filename = duckdb_compat::FindNamedParameter(np, "filename"); p_filename && !p_filename->IsNull()) {
		bind->with_filename = p_filename->GetValue<bool>();
	}

	// Load slicing rules for ALL segments once, grouped by segment name.
	auto query = "SELECT segnam, field_pos, field_name, \"offset\", length, datatype FROM " + DictSource(context, dict) +
	             " ORDER BY segnam, field_pos";
	auto child_con = IdocChildConnection(context);
	auto &con = *child_con;
	auto result = con.Query(query);
	if (result->HasError()) {
		throw BinderException("sap_idoc_read_fields: failed to read dictionary: " + DictErrorLine(result->GetError()));
	}
	auto result_rows = duckdb_compat::FetchRows(*result);
	for (idx_t i = 0; i < result_rows.size(); i++) {
		auto seg = result_rows[i][0].ToString();
		TypedFieldRule rule;
		rule.field_pos = result_rows[i][1].IsNull() ? 0 : result_rows[i][1].GetValue<int64_t>();
		rule.name = result_rows[i][2].ToString();
		rule.offset = result_rows[i][3].GetValue<int64_t>();
		rule.length = result_rows[i][4].GetValue<int64_t>();
		auto dt = result_rows[i][5];
		rule.datatype = dt.IsNull() ? "" : dt.ToString();
		if (rule.offset < 0 || rule.length < 0 || rule.offset > static_cast<int64_t>(erpl_idoc::SDATA_LEN) ||
		    rule.length > static_cast<int64_t>(erpl_idoc::SDATA_LEN) - rule.offset) {
			throw BinderException("sap_idoc_read_fields: field '%s' (segment '%s') offset/length out of SDATA bounds",
			                      rule.name, seg);
		}
		bind->fields_by_seg[seg].push_back(std::move(rule));
	}
	bind->segment_names = LoadSegmentNames(context, dict, "sap_idoc_read_fields");

	names = {"document_key", "segnum", "psgnum", "hlevel", "segnam", "field_pos", "field_name", "datatype", "value"};
	return_types = {LogicalType::BIGINT,  LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::INTEGER,
	                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR};
	if (bind->with_filename) {
		names.emplace_back("filename");
		return_types.push_back(LogicalType::VARCHAR);
	}
	return std::move(bind);
}

static unique_ptr<GlobalTableFunctionState> ReadFieldsInitGlobal(ClientContext &context,
                                                                 TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ReadFieldsBindData>();
	auto g = MakeIdocGlobal(context, bind.files, bind.lenient, bind.has_framing_override, bind.framing_override,
	                        /*allow_xml_control=*/false);
	g->Cast<IdocGlobalState>().column_ids = IdocProjection(input, 9 + (bind.with_filename ? 1 : 0));
	return g;
}

static void ReadFieldsScanInner(ClientContext &context, TableFunctionInput &data_p, DataChunk &output);
static void ReadFieldsScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	IdocScanNamed(data_p, [&] { ReadFieldsScanInner(context, data_p, output); });
}

static void ReadFieldsScanInner(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<ReadFieldsBindData>();
	auto &g = data_p.global_state->Cast<IdocGlobalState>();
	auto &l = data_p.local_state->Cast<IdocLocalState>();
	idx_t out_row = 0;
	while (out_row < STANDARD_VECTOR_SIZE && IdocPeek(context, g, l, out_row == 0)) {
		auto &rec = l.pending;
		if (rec.is_control) {
			IdocConsume(l);
			continue;
		}
		l.slicer.Reset(rec.bytes, bind.encoding);
		auto segnam_cut = l.slicer.Field(EDI_DD40_FIELDS[0], false, true);
		std::string segnam(segnam_cut.data, segnam_cut.size);
		auto it = bind.fields_by_seg.find(segnam);
		if (it == bind.fields_by_seg.end()) {
			// a segment definition (E2EDK01005, as SAP's file port writes) is read and reported as its type
			segnam = bind.segment_names.Resolve(segnam);
			it = bind.fields_by_seg.find(segnam);
		}
		bool known = (it != bind.fields_by_seg.end());
		if (!known && !bind.include_unknown) {
			IdocConsume(l);
			continue;
		}
		idx_t nfields = known ? it->second.size() : 1;
		while (l.field_cursor < nfields && out_row < STANDARD_VECTOR_SIZE) {
			const TypedFieldRule *f = known ? &it->second[l.field_cursor] : nullptr;
			for (idx_t j = 0; j < g.column_ids.size(); j++) {
				auto c = g.column_ids[j];
				auto &v = output.data[j];
				switch (c) {
				case 0:
					duckdb_compat::FlatData<int64_t>(v)[out_row] = rec.document_key;
					break;
				case 1:
					IdocPutString(v, out_row, l.slicer.Field(EDI_DD40_FIELDS[3], false, true));
					break;
				case 2:
					IdocPutString(v, out_row, l.slicer.Field(EDI_DD40_FIELDS[4], false, true));
					break;
				case 3:
					IdocPutString(v, out_row, l.slicer.Field(EDI_DD40_FIELDS[5], false, true));
					break;
				case 4:
					IdocPutString(v, out_row, {segnam.data(), segnam.size()});
					break;
				case 5:
					if (f) {
						duckdb_compat::FlatData<int32_t>(v)[out_row] = static_cast<int32_t>(f->field_pos);
					} else {
						FlatVector::SetNull(v, out_row, true);
					}
					break;
				case 6:
					if (f) {
						IdocPutString(v, out_row, {f->name.data(), f->name.size()});
					} else {
						FlatVector::SetNull(v, out_row, true);
					}
					break;
				case 7:
					if (f && !f->datatype.empty()) {
						IdocPutString(v, out_row, {f->datatype.data(), f->datatype.size()});
					} else {
						FlatVector::SetNull(v, out_row, true);
					}
					break;
				case 8:
					// a segment not in the dictionary: one row with the whole SDATA, trimmed
					IdocPutString(v, out_row, f ? l.slicer.SdataField(f->offset, f->length, true)
					                            : l.slicer.SdataField(0, erpl_idoc::SDATA_LEN, true));
					break;
				default:
					if (c == 9 && bind.with_filename) {
						IdocPutString(v, out_row, {l.current_file.data(), l.current_file.size()});
					} else {
						FlatVector::SetNull(v, out_row, true);
					}
				}
			}
			l.field_cursor++;
			out_row++;
		}
		if (l.field_cursor >= nfields) {
			IdocConsume(l);
		}
	}
	duckdb_compat::SetChildCardinality(output, out_row);
}

void RegisterIdocTypedReaderFunctions(ExtensionLoader &loader) {
	// The first argument (the IDoc path) is either a VARCHAR path/glob or a
	// LIST(VARCHAR); the trailing fixed args (segnam, dict) are unchanged.
	{
		TableFunctionSet set("sap_idoc_read_segment");
		for (auto &first : vector<LogicalType> {LogicalType::VARCHAR, LogicalType::LIST(LogicalType::VARCHAR)}) {
			TableFunction f("sap_idoc_read_segment", {first, LogicalType::VARCHAR, LogicalType::VARCHAR},
			                DATAZOO_GUARD(ERPL_IDOC_BANNER, ReadSegmentScan),
	                DATAZOO_GUARD(ERPL_IDOC_BANNER, ReadSegmentBind), ReadSegmentInitGlobal, TypedInitLocal);
			f.projection_pushdown = true; // only the columns a query reads are decoded
			f.get_partition_data = IdocPartitionData; // file order under parallel reading
			duckdb_compat::AddNamedParameter(f, "filename", LogicalType::BOOLEAN);
			duckdb_compat::AddNamedParameter(f, "encoding", LogicalType::VARCHAR);
			duckdb_compat::AddNamedParameter(f, "lenient", LogicalType::BOOLEAN);
			duckdb_compat::AddNamedParameter(f, "framing", LogicalType::VARCHAR);
			duckdb_compat::AddNamedParameter(f, "typed", LogicalType::BOOLEAN);
			duckdb_compat::AddNamedParameter(f, "strict", LogicalType::BOOLEAN);
			set.AddFunction(std::move(f));
		}
		RegisterDocTableFunctionSet(
		    loader, std::move(set),
		    "Read one IDoc segment type: split each segment's SDATA into named columns using a segment "
		    "dictionary. Columns are VARCHAR by default; 'typed := true' maps DATS to DATE, TIMS to TIME and "
		    "DEC/CURR/QUAN to DECIMAL (only where the dictionary supplies a 'decimals' column; NUMC and CHAR stay "
		    "text). An invalid value raises an error; 'strict := false' reads it as NULL instead. Accepts a single "
		    "path, a glob, or a LIST of paths (+ 'filename := true'). 'dict' is the dictionary source — a "
		    ".csv/.parquet path, a table/view name, or a relation expression (SPEC B4 columns: segnam, field_pos, "
		    "field_name, offset, length, datatype [, decimals]).",
		    {"SELECT airlineid, flightdate FROM sap_idoc_read_segment('flight.idoc', 'E1BPSBONEW', 'flight_dict.csv')",
		     "SELECT flightdate FROM sap_idoc_read_segment('flight.idoc', 'E1BPSBONEW', 'flight_dict.csv', typed := true)",
		     "SELECT * FROM sap_idoc_read_segment('corpus/*.idoc', 'E1BPSBONEW', 'dict_view')"},
		    {"path", "segnam", "dict", "filename", "encoding", "lenient", "framing", "typed", "strict"});
	}
	{
		TableFunctionSet set("sap_idoc_read_fields");
		for (auto &first : vector<LogicalType> {LogicalType::VARCHAR, LogicalType::LIST(LogicalType::VARCHAR)}) {
			TableFunction f("sap_idoc_read_fields", {first, LogicalType::VARCHAR}, DATAZOO_GUARD(ERPL_IDOC_BANNER, ReadFieldsScan),
	                DATAZOO_GUARD(ERPL_IDOC_BANNER, ReadFieldsBind),
			                ReadFieldsInitGlobal, TypedInitLocal);
			f.projection_pushdown = true; // only the columns a query reads are decoded
			f.get_partition_data = IdocPartitionData; // file order under parallel reading
			duckdb_compat::AddNamedParameter(f, "filename", LogicalType::BOOLEAN);
			duckdb_compat::AddNamedParameter(f, "include_unknown", LogicalType::BOOLEAN);
			duckdb_compat::AddNamedParameter(f, "encoding", LogicalType::VARCHAR);
			duckdb_compat::AddNamedParameter(f, "lenient", LogicalType::BOOLEAN);
			duckdb_compat::AddNamedParameter(f, "framing", LogicalType::VARCHAR);
			set.AddFunction(std::move(f));
		}
		RegisterDocTableFunctionSet(
		    loader, std::move(set),
		    "Decode ALL fields of every record in an IDoc using a segment dictionary — one call, long form: one row "
		    "per (record, field) with document_key, segnum, psgnum, hlevel, segnam, field_pos, field_name, datatype, "
		    "value. SDATA is sliced byte-correctly (same decoding as sap_idoc_read_segment). Accepts a single path, a "
		    "glob, or a LIST of paths (+ 'filename := true'). Segments absent from the dictionary yield one row with "
		    "NULL field_name/field_pos and the raw trimmed SDATA (set include_unknown => false to drop them). 'dict' "
		    "is any dictionary source: a .csv/.parquet path, a table/view name, or a relation expression.",
		    {"SELECT segnam, field_name, value FROM sap_idoc_read_fields('flight.idoc', 'flight_dict.csv')",
		     "SELECT * FROM sap_idoc_read_fields('corpus/*.idoc', 'dict', filename=true) WHERE segnam = 'E1BPSBONEW'"},
		    {"path", "dict", "filename", "include_unknown", "encoding", "lenient", "framing"});
	}
}

} // namespace duckdb
