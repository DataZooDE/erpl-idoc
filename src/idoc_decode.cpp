// Decoding IDoc records that are already in a table, not in a file (#39).
//
//   sap_idoc_decode(segnam, sdata, dict [, typed [, strict]]) -> STRUCT
//       one segment's SDATA as named fields -- the columns sap_idoc_read_segment returns
//   sap_idoc_decode_records(TABLE rel, dict [, encoding := ...])
//       every field of every data record in rel (the shape of sap_idoc_read_raw:
//       document_key, record_type, raw_record) as the long rows sap_idoc_read_fields
//       returns; sap_idoc_decode_fields(rel, dict) is the macro that takes a table name.
//
// Both use the file readers' own rules (idoc_typed_rules.hpp, GetFieldRaw, DecodeText), so a
// record decodes the same whether it came from a file, EDID4 or a SQL encoder. The dictionary
// is read once, at bind time.
#include "duckdb.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

#include "idoc_typed_rules.hpp"

#include "duckdb_compat.hpp"
#include "erpl_idoc_banner.hpp"
#include "idoc_dict_source.hpp"
#include "idoc_doc.hpp"
#include "idoc_format.hpp"
#include "idoc_functions.hpp"
#include "idoc_scalar_compat.hpp"
#include "telemetry.hpp"

#include <map>

namespace duckdb {

namespace {

using erpl_idoc::EDI_DD40_FIELDS;
using erpl_idoc::GetFieldRaw;

// Rules of one segment (segnam non-empty) or of all segments, keyed by segment name.
std::map<std::string, vector<TypedFieldRule>> LoadRules(ClientContext &context, const std::string &fname,
                                                       const std::string &dict, const std::string &segnam,
                                                       bool typed) {
	Connection con(*context.db);
	std::string decimals_expr = "NULL";
	auto probe = con.Query("SELECT * FROM " + DictSource(dict) + " LIMIT 0");
	if (probe->HasError()) {
		throw BinderException("%s: failed to read dictionary: %s", fname, DictErrorLine(probe->GetError()));
	}
	for (auto &col : duckdb_compat::ResultNames(*probe)) {
		if (UpperAscii(col) == "DECIMALS") {
			decimals_expr = "TRY_CAST(\"" + StringUtil::Replace(col, "\"", "\"\"") + "\" AS BIGINT)";
		}
	}
	auto where = segnam.empty() ? std::string() : " WHERE upper(segnam) = '" + DictSqlEscape(segnam) + "'";
	auto result = con.Query("SELECT segnam, field_pos, field_name, \"offset\", length, datatype, " + decimals_expr +
	                        " FROM " + DictSource(dict) + where + " ORDER BY segnam, field_pos");
	if (result->HasError()) {
		throw BinderException("%s: failed to read dictionary: %s", fname, DictErrorLine(result->GetError()));
	}
	std::map<std::string, vector<TypedFieldRule>> rules;
	for (auto &row : duckdb_compat::FetchRows(*result)) {
		TypedFieldRule rule;
		rule.field_pos = row[1].IsNull() ? 0 : row[1].GetValue<int64_t>();
		rule.name = row[2].ToString();
		rule.offset = row[3].GetValue<int64_t>();
		rule.length = row[4].GetValue<int64_t>();
		rule.datatype = row[5].IsNull() ? "" : row[5].ToString();
		rule.decimals = row[6].IsNull() ? -1 : row[6].GetValue<int64_t>();
		if (rule.offset < 0 || rule.length < 0 || rule.offset > static_cast<int64_t>(erpl_idoc::SDATA_LEN) ||
		    rule.length > static_cast<int64_t>(erpl_idoc::SDATA_LEN) - rule.offset) {
			throw BinderException("%s: field '%s' (segment '%s') offset/length out of SDATA bounds", fname, rule.name,
			                      row[0].ToString());
		}
		if (typed) {
			ApplyTypedMapping(rule);
		}
		rules[segnam.empty() ? row[0].ToString() : segnam].push_back(std::move(rule));
	}
	return rules;
}

// --- sap_idoc_decode (scalar) ------------------------------------------------------------

struct DecodeBindData : public FunctionData {
	std::string segnam;
	vector<TypedFieldRule> fields;
	bool typed = false;
	bool strict = true;

	unique_ptr<FunctionData> Copy() const override {
		auto copy = make_uniq<DecodeBindData>();
		copy->segnam = segnam;
		copy->fields = fields;
		copy->typed = typed;
		copy->strict = strict;
		return std::move(copy);
	}
	bool Equals(const FunctionData &other) const override {
		auto &o = other.Cast<DecodeBindData>();
		return segnam == o.segnam && typed == o.typed && strict == o.strict && fields.size() == o.fields.size();
	}
};

Value ConstantArgument(ClientContext &context, Expression &expr, const char *what) {
	if (!expr.IsFoldable()) {
		throw BinderException("sap_idoc_decode: %s must be constant (the dictionary is read once per call site)",
		                      what);
	}
	auto v = ExpressionExecutor::EvaluateScalar(context, expr);
	if (v.IsNull()) {
		throw BinderException("sap_idoc_decode: %s must not be NULL", what);
	}
	return v;
}

unique_ptr<FunctionData> DecodeBind(ClientContext &context, vector<unique_ptr<Expression>> &arguments,
                                    LogicalType &return_type) {
	PostHogTelemetry::Instance().RecordFunctionCall("sap_idoc_decode");
	auto bind = make_uniq<DecodeBindData>();
	bind->segnam = StringUtil::Upper(ConstantArgument(context, *arguments[0], "segnam").ToString()); // #67
	auto dict = ConstantArgument(context, *arguments[2], "dict").ToString();
	if (arguments.size() > 3) {
		bind->typed = ConstantArgument(context, *arguments[3], "typed").GetValue<bool>();
	}
	if (arguments.size() > 4) {
		bind->strict = ConstantArgument(context, *arguments[4], "strict").GetValue<bool>();
		if (!bind->typed) {
			throw BinderException("sap_idoc_decode: strict requires typed = true");
		}
	}
	auto rules = LoadRules(context, "sap_idoc_decode", dict, bind->segnam, bind->typed);
	auto it = rules.find(bind->segnam);
	if (it == rules.end()) {
		throw BinderException("sap_idoc_decode: dictionary has no fields for segment '%s'", bind->segnam);
	}
	bind->fields = it->second;
	child_list_t<LogicalType> children;
	for (auto &f : bind->fields) {
		children.emplace_back(StringUtil::Lower(f.name), f.type);
	}
	return_type = LogicalType::STRUCT(std::move(children));
	return std::move(bind);
}

// SDATA as decoded text is sliced by character, which is what a byte offset means for the
// single-byte SAP code pages the dictionary describes.
std::string CharSlice(const std::string &text, idx_t offset, idx_t length) {
	idx_t start = 0, chars = 0;
	while (start < text.size() && chars < offset) {
		start++;
		while (start < text.size() && (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80) {
			start++;
		}
		chars++;
	}
	idx_t end = start;
	chars = 0;
	while (end < text.size() && chars < length) {
		end++;
		while (end < text.size() && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) {
			end++;
		}
		chars++;
	}
	return text.substr(start, end - start);
}

void DecodeFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &bind = idoc_compat::BindData(state)->Cast<DecodeBindData>();
	for (idx_t row = 0; row < args.size(); row++) {
		auto sdata_v = args.data[1].GetValue(row);
		if (sdata_v.IsNull()) {
			result.SetValue(row, Value(result.GetType()));
			continue;
		}
		auto sdata = sdata_v.ToString();
		child_list_t<Value> values;
		for (auto &f : bind.fields) {
			auto text = CharSlice(sdata, static_cast<idx_t>(f.offset), static_cast<idx_t>(f.length));
			Value value;
			if (f.kind == TypedFieldRule::Kind::TEXT) {
				value = Value(RTrim(text));
			} else if (!ParseTypedValue(f, text, value)) {
				if (bind.strict) {
					throw InvalidInputException("sap_idoc_decode: field '%s' (%s) has invalid value '%s' (expected %s) "
					                            "in segment %s; pass strict = false to read it as NULL",
					                            f.name, f.datatype, RTrim(text), ExpectedShape(f), bind.segnam);
				}
				value = Value(f.type);
			}
			values.emplace_back(StringUtil::Lower(f.name), std::move(value));
		}
		result.SetValue(row, Value::STRUCT(std::move(values)));
	}
	if (args.size() == 1) {
		result.SetVectorType(VectorType::CONSTANT_VECTOR);
	}
}

// --- sap_idoc_decode_records (in-out) ---------------------------------------------------

struct DecodeRecordsBindData : public TableFunctionData {
	std::map<std::string, vector<TypedFieldRule>> fields_by_seg;
	erpl_idoc::TextEncoding encoding = erpl_idoc::TextEncoding::UTF8;
	idx_t key_col = DConstants::INVALID_INDEX;
	idx_t type_col = DConstants::INVALID_INDEX;
	idx_t raw_col = DConstants::INVALID_INDEX;
};

// Where the in-out function is within the current input chunk: one data record yields one
// row per dictionary field, so a chunk can produce more rows than an output chunk holds.
struct DecodeRecordsState : public LocalTableFunctionState {
	idx_t row = 0;
	idx_t field = 0;
};

unique_ptr<FunctionData> DecodeRecordsBind(ClientContext &context, TableFunctionBindInput &input,
                                           vector<LogicalType> &return_types, duckdb_compat::BindNames &names) {
	PostHogTelemetry::Instance().RecordFunctionCall("sap_idoc_decode_fields");
	auto bind = make_uniq<DecodeRecordsBindData>();
	// strings before DuckDB 2.0, Identifiers in 2.0
	auto input_names = duckdb_compat::Strs(input.input_table_names);
	for (idx_t col = 0; col < input_names.size(); col++) {
		auto &name = input_names[col];
		if (StringUtil::CIEquals(name, "document_key")) {
			bind->key_col = col;
		} else if (StringUtil::CIEquals(name, "record_type")) {
			bind->type_col = col;
		} else if (StringUtil::CIEquals(name, "raw_record")) {
			bind->raw_col = col;
		}
	}
	if (bind->key_col == DConstants::INVALID_INDEX || bind->type_col == DConstants::INVALID_INDEX ||
	    bind->raw_col == DConstants::INVALID_INDEX) {
		throw BinderException("sap_idoc_decode_fields: the relation needs the columns document_key, record_type and "
		                      "raw_record (the shape of sap_idoc_read_raw)");
	}
	auto &np = input.named_parameters;
	if (auto p = duckdb_compat::FindNamedParameter(np, "encoding"); p && !p->IsNull()) {
		bind->encoding = CheckedEncodingParam(*p);
	}
	bind->fields_by_seg = LoadRules(context, "sap_idoc_decode_fields", input.inputs[1].GetValue<string>(), "", false);
	for (auto name : {"document_key", "segnum", "psgnum", "hlevel", "segnam", "field_pos", "field_name", "datatype",
	                  "value"}) {
		names.emplace_back(name);
	}
	return_types = {LogicalType::BIGINT,  LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::INTEGER,
	                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR};
	return std::move(bind);
}

unique_ptr<LocalTableFunctionState> DecodeRecordsInitLocal(ExecutionContext &, TableFunctionInitInput &,
                                                           GlobalTableFunctionState *) {
	return make_uniq<DecodeRecordsState>();
}

bool IsDataRecord(const Value &type) {
	if (type.IsNull()) {
		return false;
	}
	auto t = type.ToString();
	return t == "D" || StringUtil::CIEquals(t, "data");
}

OperatorResultType DecodeRecordsInOut(ExecutionContext &context, TableFunctionInput &data, DataChunk &input,
                                      DataChunk &output) {
	auto &bind = data.bind_data->Cast<DecodeRecordsBindData>();
	auto &state = data.local_state->Cast<DecodeRecordsState>();
	idx_t out = 0;
	while (state.row < input.size() && out < STANDARD_VECTOR_SIZE) {
		auto raw_v = input.GetValue(bind.raw_col, state.row);
		if (!IsDataRecord(input.GetValue(bind.type_col, state.row)) || raw_v.IsNull()) {
			state.row++;
			state.field = 0;
			continue;
		}
		auto rec = StringValue::Get(raw_v);
		auto key = input.GetValue(bind.key_col, state.row).DefaultCastAs(LogicalType::BIGINT);
		auto segnam = RTrim(GetFieldRaw(rec, EDI_DD40_FIELDS[0]));
		auto sdata = GetFieldRaw(rec, EDI_DD40_FIELDS[6]);
		auto it = bind.fields_by_seg.find(segnam);
		bool known = it != bind.fields_by_seg.end();
		idx_t nfields = known ? it->second.size() : 1;
		while (state.field < nfields && out < STANDARD_VECTOR_SIZE) {
			output.SetValue(0, out, key);
			output.SetValue(1, out, Value(RTrim(GetFieldRaw(rec, EDI_DD40_FIELDS[3]))));
			output.SetValue(2, out, Value(RTrim(GetFieldRaw(rec, EDI_DD40_FIELDS[4]))));
			output.SetValue(3, out, Value(RTrim(GetFieldRaw(rec, EDI_DD40_FIELDS[5]))));
			output.SetValue(4, out, Value(segnam));
			if (known) {
				auto &f = it->second[state.field];
				output.SetValue(5, out, Value::INTEGER(static_cast<int32_t>(f.field_pos)));
				output.SetValue(6, out, Value(f.name));
				output.SetValue(7, out, f.datatype.empty() ? Value(LogicalType::VARCHAR) : Value(f.datatype));
				auto raw = erpl_idoc::SliceField(sdata, erpl_idoc::SDATA_LEN, f.offset, f.length);
				output.SetValue(8, out, Value(RTrim(erpl_idoc::DecodeText(raw, bind.encoding))));
			} else {
				// a segment the dictionary does not know: one row with the whole SDATA, as the reader does
				output.SetValue(5, out, Value(LogicalType::INTEGER));
				output.SetValue(6, out, Value(LogicalType::VARCHAR));
				output.SetValue(7, out, Value(LogicalType::VARCHAR));
				output.SetValue(8, out, Value(RTrim(erpl_idoc::DecodeText(sdata, bind.encoding))));
			}
			state.field++;
			out++;
		}
		if (state.field >= nfields) {
			state.row++;
			state.field = 0;
		}
	}
	duckdb_compat::SetChildCardinality(output, out);
	if (state.row < input.size()) {
		return OperatorResultType::HAVE_MORE_OUTPUT;
	}
	state.row = 0;
	state.field = 0;
	return OperatorResultType::NEED_MORE_INPUT;
}

// --- sap_idoc_control_fields / sap_idoc_data_fields --------------------------------------
// A record BLOB's header fields as a STRUCT, decoded per the source encoding and right-trimmed
// (SDATA keeps its full width, so what lies outside the dictionary's fields stays visible).

template <size_t N>
LogicalType RecordStruct(const std::array<erpl_idoc::FieldSpec, N> &fields) {
	child_list_t<LogicalType> children;
	for (auto &f : fields) {
		children.emplace_back(StringUtil::Lower(f.name), LogicalType::VARCHAR);
	}
	return LogicalType::STRUCT(std::move(children));
}

template <size_t N>
void RecordFieldsFun(DataChunk &args, Vector &result, const std::array<erpl_idoc::FieldSpec, N> &fields,
                     bool keep_last_untrimmed) {
	for (idx_t row = 0; row < args.size(); row++) {
		auto raw_v = args.data[0].GetValue(row);
		if (raw_v.IsNull()) {
			result.SetValue(row, Value(result.GetType()));
			continue;
		}
		auto encoding = erpl_idoc::TextEncoding::UTF8;
		if (args.ColumnCount() > 1) {
			auto e = args.data[1].GetValue(row);
			if (!e.IsNull()) {
				encoding = CheckedEncodingParam(e);
			}
		}
		auto rec = StringValue::Get(raw_v);
		// the other record type is NULL, not an error, so the function runs over a mixed table (#67)
		if (erpl_idoc::IsControlRecord(rec) == keep_last_untrimmed) {
			result.SetValue(row, Value(result.GetType()));
			continue;
		}
		child_list_t<Value> values;
		for (idx_t i = 0; i < N; i++) {
			auto text = erpl_idoc::DecodeText(GetFieldRaw(rec, fields[i]), encoding);
			bool last = i + 1 == N;
			values.emplace_back(StringUtil::Lower(fields[i].name),
			                    Value(last && keep_last_untrimmed ? text : RTrim(text)));
		}
		result.SetValue(row, Value::STRUCT(std::move(values)));
	}
	if (args.size() == 1) {
		result.SetVectorType(VectorType::CONSTANT_VECTOR);
	}
}

void ControlFieldsFun(DataChunk &args, ExpressionState &, Vector &result) {
	RecordFieldsFun(args, result, erpl_idoc::EDI_DC40_FIELDS, false);
}

void DataFieldsFun(DataChunk &args, ExpressionState &, Vector &result) {
	RecordFieldsFun(args, result, erpl_idoc::EDI_DD40_FIELDS, true);
}

} // namespace

void RegisterIdocDecodeFunctions(ExtensionLoader &loader) {
	{
		vector<ScalarFunction> set;
		auto type = RecordStruct(erpl_idoc::EDI_DC40_FIELDS);
		set.push_back(ScalarFunction("sap_idoc_control_fields", {LogicalType::BLOB}, type, DATAZOO_GUARD(ERPL_IDOC_BANNER, ControlFieldsFun)));
		set.push_back(ScalarFunction("sap_idoc_control_fields", {LogicalType::BLOB, LogicalType::VARCHAR}, type,
		                             DATAZOO_GUARD(ERPL_IDOC_BANNER, ControlFieldsFun)));
		RegisterDocScalarFunctionSet(
		    loader, "sap_idoc_control_fields", std::move(set),
		    "The 36 EDI_DC40 fields of a control record (a raw_record BLOB, as sap_idoc_read_raw returns it) as a "
		    "STRUCT of right-trimmed text: tabnam, mandt, docnum, ..., idoctyp, cimtyp, mestyp, ..., arckey, serial.",
		    {"SELECT sap_idoc_control_fields(raw_record).idoctyp FROM sap_idoc_read_raw('x.idoc') WHERE "
		     "record_type = 'C'"},
		    {"raw_record", "encoding"});
	}
	{
		vector<ScalarFunction> set;
		auto type = RecordStruct(erpl_idoc::EDI_DD40_FIELDS);
		set.push_back(ScalarFunction("sap_idoc_data_fields", {LogicalType::BLOB}, type, DATAZOO_GUARD(ERPL_IDOC_BANNER, DataFieldsFun)));
		set.push_back(ScalarFunction("sap_idoc_data_fields", {LogicalType::BLOB, LogicalType::VARCHAR}, type,
		                             DATAZOO_GUARD(ERPL_IDOC_BANNER, DataFieldsFun)));
		RegisterDocScalarFunctionSet(
		    loader, "sap_idoc_data_fields", std::move(set),
		    "The EDI_DD40 fields of a data record (a raw_record BLOB) as a STRUCT: segnam, mandt, docnum, segnum, "
		    "psgnum, hlevel (right-trimmed) and sdata (its full 1000 characters).",
		    {"SELECT sap_idoc_data_fields(raw_record).segnam FROM sap_idoc_read_raw('x.idoc') WHERE record_type = 'D'"},
		    {"raw_record", "encoding"});
	}
	const char *description =
	    "Decode one segment's SDATA into named fields with the dictionary -- the columns sap_idoc_read_segment "
	    "returns, as a STRUCT. With typed = true, DATS/TIMS become DATE/TIME and DEC/CURR/QUAN a DECIMAL "
	    "(where the dictionary has decimals); strict (default true with typed) makes an invalid value an error, "
	    "strict = false reads it as NULL. segnam, dict, typed and strict must be constants.";
	vector<vector<LogicalType>> signatures = {
	    {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	    {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN},
	    {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN,
	     LogicalType::BOOLEAN}};
	vector<ScalarFunction> decode_overloads;
	for (auto &sig : signatures) {
		decode_overloads.push_back(ScalarFunction("sap_idoc_decode", sig, LogicalType::ANY,
		                               DATAZOO_GUARD(ERPL_IDOC_BANNER, DecodeFun),
		                               idoc_compat::ScalarBind<DecodeBind>()));
	}
	RegisterDocScalarFunctionSet(loader, "sap_idoc_decode", std::move(decode_overloads), description,
	                             {"SELECT sap_idoc_decode('E1BPSBONEW', sdata, 'fb.dict.parquet', true) FROM "
	                              "sap_idoc_read('flight.idoc') WHERE segnam = 'E1BPSBONEW'"},
	                             {"segnam", "sdata", "dict", "typed", "strict"});

	TableFunction records("sap_idoc_decode_records", {LogicalType::TABLE, LogicalType::VARCHAR}, nullptr,
	                      DecodeRecordsBind, nullptr, DecodeRecordsInitLocal);
	records.in_out_function = DecodeRecordsInOut;
	duckdb_compat::AddNamedParameter(records, "encoding", LogicalType::VARCHAR);
	RegisterDocTableFunction(
	    loader, std::move(records),
	    "Decode every field of every data record of a relation with the shape of sap_idoc_read_raw "
	    "(document_key, record_type, raw_record) into the long rows sap_idoc_read_fields returns. Takes the "
	    "relation as a subquery; sap_idoc_decode_fields(rel, dict) takes a table name.",
	    {"SELECT * FROM sap_idoc_decode_records((SELECT * FROM sap_idoc_read_raw('flight.idoc')), 'dict.csv')"},
	    {"rel", "dict"});
}

} // namespace duckdb
