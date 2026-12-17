// Decoding IDoc records that are already in a table, not in a file (#39).
//
//   sap_idoc_decode(segnam, sdata, dict [, typed [, strict]]) -> STRUCT
//       one segment's SDATA as named fields -- the columns sap_idoc_read_segment returns
//   __erpl_idoc_decode_records(TABLE rel, dict [, encoding := ...])  (internal to sap_idoc_decode_fields)
//       every field of every data record in rel (the shape of sap_idoc_read_raw:
//       document_key, record_type, raw_record) as the long rows sap_idoc_read_fields
//       returns; sap_idoc_decode_fields(rel, dict) is the macro that takes a table name.
//
// Both use the file readers' own rules (idoc_typed_rules.hpp, GetFieldRaw, DecodeText), so a
// record decodes the same whether it came from a file, EDID4 or a SQL encoder. The dictionary
// is read once, at bind time.
#include "idoc_child_connection.hpp"
#include "duckdb.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

#include "idoc_typed_rules.hpp"

#include "duckdb_compat.hpp"
#include "duckdb_compat/struct_vector.hpp"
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
	auto child_con = IdocChildConnection(context);
	auto &con = *child_con;
	std::string decimals_expr = "NULL";
	auto probe = con.Query("SELECT * FROM " + DictSource(context, dict) + " LIMIT 0");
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
	                        " FROM " + DictSource(context, dict) + where + " ORDER BY segnam, field_pos");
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
	if (rules.empty()) {
		// a segment definition (E2EDK01005, as SAP's file port writes it) decodes as its type (E1EDK01)
		auto type = LoadSegmentNames(context, dict, "sap_idoc_decode").Resolve(bind->segnam);
		if (type != bind->segnam) {
			bind->segnam = type;
			rules = LoadRules(context, "sap_idoc_decode", dict, bind->segnam, bind->typed);
		}
	}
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

// --- fast slicing shared by the record decoders (perf plan phase 2) ---------------------------

// No byte >= 0x80: checked eight bytes at a time.
bool IsAscii(const char *p, idx_t n) {
	idx_t i = 0;
	for (; i + 8 <= n; i += 8) {
		uint64_t w;
		memcpy(&w, p + i, 8);
		if (w & 0x8080808080808080ULL) {
			return false;
		}
	}
	for (; i < n; i++) {
		if (static_cast<unsigned char>(p[i]) >= 0x80) {
			return false;
		}
	}
	return true;
}

// The byte offset of every character start of valid UTF-8 text, plus its end.
void CharStarts(const char *p, idx_t n, vector<uint32_t> &starts) {
	starts.clear();
	for (idx_t i = 0; i < n; i++) {
		if ((static_cast<unsigned char>(p[i]) & 0xC0) != 0x80) {
			starts.push_back(static_cast<uint32_t>(i));
		}
	}
	starts.push_back(static_cast<uint32_t>(n));
}

// One typed value written into its child vector; false when the field's text is invalid.
bool WriteTyped(const TypedFieldRule &f, const std::string &text, Vector &child, idx_t row) {
	Value value;
	if (!ParseTypedValue(f, text, value)) {
		return false;
	}
	if (value.IsNull()) {
		FlatVector::SetNull(child, row, true);
		return true;
	}
	switch (f.kind) {
	case TypedFieldRule::Kind::DATE:
		duckdb_compat::FlatData<date_t>(child)[row] = value.GetValue<date_t>();
		break;
	case TypedFieldRule::Kind::TIME:
		duckdb_compat::FlatData<dtime_t>(child)[row] = value.GetValue<dtime_t>();
		break;
	case TypedFieldRule::Kind::DECIMAL:
		switch (f.type.InternalType()) {
		case PhysicalType::INT16:
			duckdb_compat::FlatData<int16_t>(child)[row] = value.GetValueUnsafe<int16_t>();
			break;
		case PhysicalType::INT32:
			duckdb_compat::FlatData<int32_t>(child)[row] = value.GetValueUnsafe<int32_t>();
			break;
		case PhysicalType::INT64:
			duckdb_compat::FlatData<int64_t>(child)[row] = value.GetValueUnsafe<int64_t>();
			break;
		default:
			duckdb_compat::FlatData<hugeint_t>(child)[row] = value.GetValueUnsafe<hugeint_t>();
			break;
		}
		break;
	default:
		break;
	}
	return true;
}

// sap_idoc_decode writes straight into the STRUCT's child vectors (perf plan phase 2). Text fields
// of an all-ASCII SDATA are sliced in place; otherwise by character, as before.
void DecodeFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &bind = idoc_compat::BindData(state)->Cast<DecodeBindData>();
	const idx_t count = args.size();
	UnifiedVectorFormat in;
	args.data[1].ToUnifiedFormat(count, in);
	auto sdatas = UnifiedVectorFormat::GetData<string_t>(in);
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto &children = StructVector::GetEntries(result);
	vector<uint32_t> starts;
	for (idx_t row = 0; row < count; row++) {
		auto idx = in.sel->get_index(row);
		if (!in.validity.RowIsValid(idx)) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		const auto sdata_t = sdatas[idx];
		const char *p = sdata_t.GetData();
		const idx_t n = sdata_t.GetSize();
		// SDATA is sliced by character: bytes when it is ASCII, else through a character index built once
		const bool ascii = IsAscii(p, n);
		if (!ascii) {
			CharStarts(p, n, starts);
		}
		const idx_t chars = ascii ? n : starts.size() - 1;
		for (idx_t i = 0; i < bind.fields.size(); i++) {
			auto &f = bind.fields[i];
			auto &child = duckdb_compat::StructChild(children[i]);
			idx_t first = std::min<idx_t>(static_cast<idx_t>(f.offset), chars);
			idx_t last = std::min<idx_t>(first + static_cast<idx_t>(f.length), chars);
			idx_t from = ascii ? first : starts[first], to = ascii ? last : starts[last];
			if (f.kind == TypedFieldRule::Kind::TEXT) {
				while (to > from && p[to - 1] == ' ') {
					to--;
				}
				duckdb_compat::FlatData<string_t>(child)[row] = StringVector::AddString(child, p + from, to - from);
				continue;
			}
			auto text = std::string(p + from, to - from);
			if (f.kind == TypedFieldRule::Kind::TEXT) {
				duckdb_compat::FlatData<string_t>(child)[row] = StringVector::AddString(child, RTrim(text));
			} else if (!WriteTyped(f, text, child, row)) {
				if (bind.strict) {
					throw InvalidInputException("sap_idoc_decode: field '%s' (%s) has invalid value '%s' (expected %s) "
					                            "in segment %s; pass strict = false to read it as NULL",
					                            f.name, f.datatype, RTrim(text), ExpectedShape(f), bind.segnam);
				}
				FlatVector::SetNull(child, row, true);
			}
		}
	}
	if (count == 1 && args.AllConstant()) {
		result.SetVectorType(VectorType::CONSTANT_VECTOR);
	}
}

// --- __erpl_idoc_decode_records (in-out) ---------------------------------------------------

struct DecodeRecordsBindData : public TableFunctionData {
	std::map<std::string, vector<TypedFieldRule>> fields_by_seg;
	erpl_idoc::SegmentNames segment_names; // a record's SEGNAM may be a definition (SAP's file port)
	erpl_idoc::TextEncoding encoding = erpl_idoc::TextEncoding::UTF8;
	idx_t key_col = DConstants::INVALID_INDEX;
	idx_t type_col = DConstants::INVALID_INDEX;
	idx_t raw_col = DConstants::INVALID_INDEX;
	// R1: the input's other columns, appended after the nine decoded ones in the input's order
	vector<idx_t> pass_cols;
};

// Where the in-out function is within the current input chunk: one data record yields one
// row per dictionary field, so a chunk can produce more rows than an output chunk holds.
struct DecodeRecordsState : public LocalTableFunctionState {
	idx_t row = 0;
	idx_t field = 0;
	// the current record, decoded once for all its fields
	bool have_record = false;
	int64_t key = 0;
	std::string segnum, psgnum, hlevel, segnam, sdata;
	// how sdata is sliced: 0 = the general path, 1 = ASCII bytes, 2 = well-formed UTF-8 in
	// character widths through `starts` (each classified once per record, not per field)
	int mode = 0;
	vector<uint32_t> starts;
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
	bind->segment_names =
	    LoadSegmentNames(context, input.inputs[1].GetValue<string>(), "sap_idoc_decode_fields");
	static const char *const decoded[] = {"document_key", "segnum",     "psgnum",   "hlevel", "segnam",
	                                      "field_pos",    "field_name", "datatype", "value"};
	for (auto name : decoded) {
		names.emplace_back(name);
	}
	return_types = {LogicalType::BIGINT,  LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::INTEGER,
	                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR};
	// R1: every other input column follows (filename, record_index, ...), so records of several files
	// with the same document_key stay apart. The columns read (record_type, raw_record) are not
	// repeated; on a name clash the decoded column wins and the input's column is dropped.
	for (idx_t col = 0; col < input_names.size(); col++) {
		if (col == bind->key_col || col == bind->type_col || col == bind->raw_col) {
			continue;
		}
		bool clash = false;
		for (auto name : decoded) {
			clash = clash || StringUtil::CIEquals(input_names[col], name);
		}
		if (clash) {
			continue;
		}
		bind->pass_cols.push_back(col);
		names.emplace_back(input_names[col]);
		return_types.push_back(input.input_table_types[col]);
	}
	return std::move(bind);
}

unique_ptr<LocalTableFunctionState> DecodeRecordsInitLocal(ExecutionContext &, TableFunctionInitInput &,
                                                           GlobalTableFunctionState *) {
	return make_uniq<DecodeRecordsState>();
}

void PutStr(Vector &v, idx_t row, const std::string &text) {
	duckdb_compat::FlatData<string_t>(v)[row] = StringVector::AddString(v, text);
}

// Writes the output vectors directly and decodes each record's header once (perf plan phase 2).
OperatorResultType DecodeRecordsInOut(ExecutionContext &context, TableFunctionInput &data, DataChunk &input,
                                      DataChunk &output) {
	auto &bind = data.bind_data->Cast<DecodeRecordsBindData>();
	auto &state = data.local_state->Cast<DecodeRecordsState>();
	UnifiedVectorFormat raw_f, type_f;
	input.data[bind.raw_col].ToUnifiedFormat(input.size(), raw_f);
	input.data[bind.type_col].ToUnifiedFormat(input.size(), type_f);
	auto raws = UnifiedVectorFormat::GetData<string_t>(raw_f);
	auto types = UnifiedVectorFormat::GetData<string_t>(type_f);
	auto keys = duckdb_compat::FlatData<int64_t>(output.data[0]);
	auto field_pos = duckdb_compat::FlatData<int32_t>(output.data[5]);
	// the input row of each output row, for the passed-through columns
	SelectionVector from_row(STANDARD_VECTOR_SIZE);
	idx_t out = 0;
	while (state.row < input.size() && out < STANDARD_VECTOR_SIZE) {
		if (!state.have_record) {
			auto ri = raw_f.sel->get_index(state.row), ti = type_f.sel->get_index(state.row);
			bool data_record = false;
			if (type_f.validity.RowIsValid(ti)) {
				auto t = types[ti].GetString();
				data_record = t == "D" || StringUtil::CIEquals(t, "data");
			}
			if (!data_record || !raw_f.validity.RowIsValid(ri)) {
				state.row++;
				continue;
			}
			auto rec = raws[ri].GetString();
			state.key = input.GetValue(bind.key_col, state.row).DefaultCastAs(LogicalType::BIGINT).GetValue<int64_t>();
			// the header fields: sliced in place when the record is ASCII (the common case), else as before
			if (rec.size() == erpl_idoc::DATA_RECORD_LEN && IsAscii(rec.data(), rec.size())) {
				auto cut = [&](idx_t i) {
					auto &f = EDI_DD40_FIELDS[i];
					idx_t len = f.length;
					while (len > 0 && rec[f.offset + len - 1] == ' ') {
						len--;
					}
					return rec.substr(f.offset, len);
				};
				state.segnam = cut(0), state.segnum = cut(3), state.psgnum = cut(4), state.hlevel = cut(5);
				state.sdata = rec.substr(EDI_DD40_FIELDS[6].offset, EDI_DD40_FIELDS[6].length);
			} else {
				// one pass over the header: the characters of a multi-byte record are indexed by
				// GetFieldRaw itself; SDATA last, so the header fields can come from its prefix
				state.sdata = GetFieldRaw(rec, EDI_DD40_FIELDS[6]);
				auto header = rec.substr(0, rec.size() - state.sdata.size());
				if (header.size() == erpl_idoc::DATA_HEADER_LEN) {
					auto cut = [&](idx_t i) {
						auto &f = EDI_DD40_FIELDS[i];
						return RTrim(header.substr(f.offset, f.length));
					};
					state.segnam = cut(0), state.segnum = cut(3), state.psgnum = cut(4), state.hlevel = cut(5);
				} else {
					state.segnam = RTrim(GetFieldRaw(rec, EDI_DD40_FIELDS[0]));
					state.segnum = RTrim(GetFieldRaw(rec, EDI_DD40_FIELDS[3]));
					state.psgnum = RTrim(GetFieldRaw(rec, EDI_DD40_FIELDS[4]));
					state.hlevel = RTrim(GetFieldRaw(rec, EDI_DD40_FIELDS[5]));
				}
			}
			state.mode = 0;
			if (IsAscii(state.sdata.data(), state.sdata.size())) {
				state.mode = 1;
			} else if (bind.encoding == erpl_idoc::TextEncoding::UTF8 && state.sdata.size() != erpl_idoc::SDATA_LEN &&
			           erpl_idoc::Utf8MultibyteChars(state.sdata) != std::string::npos &&
			           erpl_idoc::IsWellFormedUtf8(state.sdata)) {
				state.mode = 2;
				CharStarts(state.sdata.data(), state.sdata.size(), state.starts);
			}
			state.field = 0;
			state.have_record = true;
		}
		auto it = bind.fields_by_seg.find(state.segnam);
		if (it == bind.fields_by_seg.end()) {
			// a segment definition (E2EDK01005, as SAP's file port writes) is decoded and reported as its type
			state.segnam = bind.segment_names.Resolve(state.segnam);
			it = bind.fields_by_seg.find(state.segnam);
		}
		bool known = it != bind.fields_by_seg.end();
		idx_t nfields = known ? it->second.size() : 1;
		while (state.field < nfields && out < STANDARD_VECTOR_SIZE) {
			keys[out] = state.key;
			from_row.set_index(out, state.row);
			PutStr(output.data[1], out, state.segnum);
			PutStr(output.data[2], out, state.psgnum);
			PutStr(output.data[3], out, state.hlevel);
			PutStr(output.data[4], out, state.segnam);
			if (known) {
				auto &f = it->second[state.field];
				field_pos[out] = static_cast<int32_t>(f.field_pos);
				PutStr(output.data[6], out, f.name);
				if (f.datatype.empty()) {
					FlatVector::SetNull(output.data[7], out, true);
				} else {
					PutStr(output.data[7], out, f.datatype);
				}
				if (state.mode == 0) {
					auto raw = erpl_idoc::SliceField(state.sdata, erpl_idoc::SDATA_LEN, f.offset, f.length);
					PutStr(output.data[8], out, RTrim(erpl_idoc::DecodeText(raw, bind.encoding)));
				} else {
					// ASCII decodes to itself in every encoding, well-formed UTF-8 read as UTF-8 too
					const char *p = state.sdata.data();
					idx_t chars = state.mode == 1 ? state.sdata.size() : state.starts.size() - 1;
					idx_t first = std::min<idx_t>(static_cast<idx_t>(f.offset), chars);
					idx_t last = std::min<idx_t>(first + static_cast<idx_t>(f.length), chars);
					idx_t from = state.mode == 1 ? first : state.starts[first];
					idx_t to = state.mode == 1 ? last : state.starts[last];
					while (to > from && p[to - 1] == ' ') {
						to--;
					}
					duckdb_compat::FlatData<string_t>(output.data[8])[out] =
					    StringVector::AddString(output.data[8], p + from, to - from);
				}
			} else {
				// a segment the dictionary does not know: one row with the whole SDATA, as the reader does
				FlatVector::SetNull(output.data[5], out, true);
				FlatVector::SetNull(output.data[6], out, true);
				FlatVector::SetNull(output.data[7], out, true);
				PutStr(output.data[8], out,
				       RTrim(state.mode == 0 ? erpl_idoc::DecodeText(state.sdata, bind.encoding) : state.sdata));
			}
			state.field++;
			out++;
		}
		if (state.field >= nfields) {
			state.row++;
			state.have_record = false;
		}
	}
	for (idx_t i = 0; i < bind.pass_cols.size(); i++) {
		VectorOperations::Copy(input.data[bind.pass_cols[i]], output.data[9 + i], from_row, out, 0, 0);
	}
	duckdb_compat::SetChildCardinality(output, out);
	if (state.row < input.size()) {
		return OperatorResultType::HAVE_MORE_OUTPUT;
	}
	state.row = 0;
	state.field = 0;
	state.have_record = false;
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

// Writes straight into the STRUCT's child vectors (no Value per field, perf plan phase 2). An
// all-ASCII record long enough for every field is sliced in place -- ASCII decodes to itself in
// every supported encoding; anything else takes the general path (GetFieldRaw + DecodeText),
// which also raises its errors.
template <size_t N>
void RecordFieldsFun(DataChunk &args, Vector &result, const std::array<erpl_idoc::FieldSpec, N> &fields,
                     bool keep_last_untrimmed) {
	const idx_t count = args.size();
	UnifiedVectorFormat in;
	args.data[0].ToUnifiedFormat(count, in);
	auto raws = UnifiedVectorFormat::GetData<string_t>(in);
	const bool has_encoding = args.ColumnCount() > 1;
	UnifiedVectorFormat enc_in;
	if (has_encoding) {
		args.data[1].ToUnifiedFormat(count, enc_in);
	}
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto &children = StructVector::GetEntries(result);
	vector<string_t *> out(N);
	for (idx_t i = 0; i < N; i++) {
		out[i] = duckdb_compat::FlatData<string_t>(duckdb_compat::StructChild(children[i]));
	}
	const idx_t end = fields[N - 1].offset + fields[N - 1].length;
	std::string last_encoding;
	auto encoding = erpl_idoc::TextEncoding::UTF8;
	vector<uint32_t> starts;
	for (idx_t row = 0; row < count; row++) {
		auto idx = in.sel->get_index(row);
		if (!in.validity.RowIsValid(idx)) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		if (has_encoding) {
			auto e = enc_in.sel->get_index(row);
			if (enc_in.validity.RowIsValid(e)) {
				auto name = UnifiedVectorFormat::GetData<string_t>(enc_in)[e].GetString();
				if (name != last_encoding) {
					encoding = CheckedEncodingParam(Value(name));
					last_encoding = name;
				}
			}
		}
		const auto raw = raws[idx];
		const char *p = raw.GetData();
		const idx_t n = raw.GetSize();
		const bool control = n >= 6 && memcmp(p, "EDI_DC", 6) == 0;
		// the other record type is NULL, not an error, so the function runs over a mixed table (#67)
		if (control == keep_last_untrimmed) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		const bool ascii = n >= end && IsAscii(p, n);
		if (ascii) {
			for (idx_t i = 0; i < N; i++) {
				const char *f = p + fields[i].offset;
				idx_t len = fields[i].length;
				if (!(keep_last_untrimmed && i + 1 == N)) {
					while (len > 0 && f[len - 1] == ' ') {
						len--;
					}
				}
				out[i][row] = StringVector::AddString(duckdb_compat::StructChild(children[i]), f, len);
			}
			continue;
		}
		auto rec = raw.GetString();
		// A record in character widths (a Unicode SAP's file port, #45): valid multi-byte UTF-8 that is
		// not its nominal byte length. Read as UTF-8, every field -- a slice between characters --
		// decodes to itself: index the characters once and cut every field from the index.
		const idx_t nominal = control ? erpl_idoc::CONTROL_RECORD_LEN : erpl_idoc::DATA_RECORD_LEN;
		if (encoding == erpl_idoc::TextEncoding::UTF8 && n != nominal &&
		    erpl_idoc::Utf8MultibyteChars(rec) != std::string::npos && erpl_idoc::IsWellFormedUtf8(rec)) {
			CharStarts(p, n, starts);
			const idx_t width = starts.size() - 1;
			if (width >= end) {
				for (idx_t i = 0; i < N; i++) {
					idx_t from = starts[fields[i].offset], to = starts[fields[i].offset + fields[i].length];
					if (!(keep_last_untrimmed && i + 1 == N)) {
						while (to > from && p[to - 1] == ' ') {
							to--;
						}
					}
					out[i][row] = StringVector::AddString(duckdb_compat::StructChild(children[i]), p + from, to - from);
				}
				continue;
			}
		}
		for (idx_t i = 0; i < N; i++) {
			auto text = erpl_idoc::DecodeText(GetFieldRaw(rec, fields[i]), encoding);
			if (!(keep_last_untrimmed && i + 1 == N)) {
				text = RTrim(text);
			}
			out[i][row] = StringVector::AddString(duckdb_compat::StructChild(children[i]), text);
		}
	}
	if (count == 1 && args.AllConstant()) {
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

	TableFunction records("__erpl_idoc_decode_records", {LogicalType::TABLE, LogicalType::VARCHAR}, nullptr,
	                      DecodeRecordsBind, nullptr, DecodeRecordsInitLocal);
	records.in_out_function = DecodeRecordsInOut;
	duckdb_compat::AddNamedParameter(records, "encoding", LogicalType::VARCHAR);
	RegisterDocTableFunction(
	    loader, std::move(records),
	    "Internal to sap_idoc_decode_fields; may change without notice. Decodes every field of every data "
	    "record of a relation with the shape of sap_idoc_read_raw "
	    "(document_key, record_type, raw_record) into the long rows sap_idoc_read_fields returns, followed by the "
	    "relation's other columns (a decoded column wins a name clash). Takes the "
	    "relation as a subquery; sap_idoc_decode_fields(rel, dict) takes a table name.",
	    {"SELECT * FROM __erpl_idoc_decode_records((SELECT * FROM sap_idoc_read_raw('flight.idoc')), 'dict.csv')"},
	    {"rel", "dict"});
}

} // namespace duckdb
