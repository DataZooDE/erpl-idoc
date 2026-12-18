// sap_idoc_encode_segment(segnam, values STRUCT | MAP(VARCHAR, ...), dict) -> SDATA (#38)
//
// Places typed values at the dictionary's offsets, formatted the way SAP writes them
// into a segment, so the write side takes the same types the typed read returns:
//
//   DATS  <- DATE      YYYYMMDD
//   TIMS  <- TIME      HHMMSS
//   NUMC  <- integer/text, zero-padded to the field
//   DEC/CURR/QUAN <- a number, left-justified with every decimal of the field's
//                    domain and a trailing minus -- what SAP's generated BAPI-ALE
//                    outbound produces (MOVE-CORRESPONDING, then CONDENSE; e.g.
//                    ALE_ACC_BILLING_POST on A4H)
//   anything else  <- its text
//
// A value that does not fit is refused, never truncated: a cut amount or name is
// wrong data SAP would accept. The dictionary is constant per call site, so it is read
// once, at bind time. A constant segment name binds a STRUCT's fields to their rules once
// (the fast path); a segment name from a column (R2) reads every segment of the dictionary
// at bind and encodes each row by its own segment. values may also be a MAP with VARCHAR
// keys -- one row's field name -> value, as a fields relation pivots into -- whose keys are
// matched per row.
#include "idoc_child_connection.hpp"
#include "duckdb.hpp"
#include "duckdb/common/error_data.hpp"
#include <cmath>
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

#include "duckdb_compat.hpp"
#include "duckdb_compat/struct_vector.hpp"
#include "erpl_idoc_banner.hpp"
#include "idoc_dict_source.hpp"
#include "idoc_doc.hpp"
#include "idoc_format.hpp"
#include "idoc_functions.hpp"
#include "idoc_scalar_compat.hpp"

#include <algorithm>
#include <cstdio>

namespace duckdb {

namespace {

struct EncodeRule {
	std::string name;     // upper case
	int64_t offset = 0;
	int64_t length = 0;
	std::string datatype; // upper case
	int64_t decimals = -1;
};

struct EncodeSegmentBindData : public FunctionData {
	std::string segnam;
	// struct child index -> rule; one entry per child of the input struct
	vector<EncodeRule> rules;
	// sap_idoc_encode_segment_error only: why the encode refuses the call itself (an unknown segment
	// or field) -- every row's reason; empty when the arguments are fine
	std::string call_error;
	// R2: the segment name comes from a column (each row is encoded by its own segment)
	bool per_row = false;
	// R2: values is a MAP(VARCHAR, ...): its keys are matched per row
	bool map_values = false;
	// per_row or map_values: segment (upper case) -> field (upper case) -> rule; per_row holds
	// every segment of the dictionary, a constant name only its own
	std::map<std::string, std::map<std::string, EncodeRule>> segments;

	unique_ptr<FunctionData> Copy() const override {
		auto copy = make_uniq<EncodeSegmentBindData>();
		copy->segnam = segnam;
		copy->rules = rules;
		copy->call_error = call_error;
		copy->per_row = per_row;
		copy->map_values = map_values;
		copy->segments = segments;
		return std::move(copy);
	}
	bool Equals(const FunctionData &other) const override {
		auto &o = other.Cast<EncodeSegmentBindData>();
		return segnam == o.segnam && rules.size() == o.rules.size() && call_error == o.call_error &&
		       per_row == o.per_row && map_values == o.map_values && segments.size() == o.segments.size();
	}
};

std::string Upper(std::string s) {
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
	return s;
}

idx_t Utf8Length(const std::string &s) {
	idx_t n = 0;
	for (unsigned char c : s) {
		if ((c & 0xC0) != 0x80) {
			n++;
		}
	}
	return n;
}

// A control character has no place in SDATA (#61): a line break splits the record in a file
// with one record per line -- as SAP's file port writes them -- and TAB, NUL and the rest are
// not text SAP expects.
void RejectControlChars(const std::string &segnam, const EncodeRule &r, const std::string &text) {
	for (unsigned char c : text) {
		if (c < 0x20 || c == 0x7F) {
			const char *what = c == '\n' ? " (a line break, LF)" : c == '\r' ? " (a line break, CR)"
			                   : c == '\t' ? " (TAB)" : "";
			throw InvalidInputException("sap_idoc_encode_segment: %s-%s: the value contains a control character "
			                            "0x%02X%s; replace it, e.g. regexp_replace(value, '[\\x00-\\x1F]', ' ', 'g')",
			                            segnam, r.name, static_cast<unsigned>(c), what);
		}
	}
}

// ERRORS: sap_idoc_encode_segment_error -- an unknown segment or field is the reason of every row, not an error
template <bool ERRORS>
unique_ptr<FunctionData> EncodeSegmentBind(ClientContext &context, vector<unique_ptr<Expression>> &arguments,
                                           LogicalType &return_type) {
	if (!arguments[2]->IsFoldable()) {
		throw BinderException("sap_idoc_encode_segment: dict must be constant (the dictionary is read once per "
		                      "call site)");
	}
	// R2: a segment name that is not constant is read per row
	const bool per_row = !arguments[0]->IsFoldable();
	Value segnam_v;
	if (!per_row) {
		segnam_v = ExpressionExecutor::EvaluateScalar(context, *arguments[0]);
	}
	auto dict_v = ExpressionExecutor::EvaluateScalar(context, *arguments[2]);
	if ((!per_row && segnam_v.IsNull()) || dict_v.IsNull()) {
		throw BinderException("sap_idoc_encode_segment: segnam and dict must not be NULL");
	}
	auto segnam = per_row ? std::string() : segnam_v.ToString();
	auto dict = dict_v.ToString();
	auto values_type = idoc_compat::ExpressionType(*arguments[1]);
	const bool map_values = values_type.id() == LogicalTypeId::MAP;
	if (!(values_type.id() == LogicalTypeId::STRUCT ||
	      (map_values && MapType::KeyType(values_type).id() == LogicalTypeId::VARCHAR))) {
		throw BinderException("sap_idoc_encode_segment: values must be a STRUCT or a MAP with VARCHAR keys, e.g. "
		                      "{airlineid: 'LH'} or MAP {'AIRLINEID': 'LH'}");
	}

	auto child_con = IdocChildConnection(context);
	auto &con = *child_con;
	// `decimals` is optional in a dictionary (older or hand-written ones lack it).
	auto probe = con.Query("SELECT * FROM " + DictSource(context, dict) + " LIMIT 0");
	if (probe->HasError()) {
		throw BinderException("sap_idoc_encode_segment: failed to read dictionary: " + DictErrorLine(probe->GetError()));
	}
	std::string decimals_expr = "NULL";
	for (auto &col : duckdb_compat::ResultNames(*probe)) {
		if (StringUtil::Lower(col) == "decimals") {
			decimals_expr = "TRY_CAST(\"" + StringUtil::Replace(col, "\"", "\"\"") + "\" AS BIGINT)";
		}
	}
	// one segment for a constant name; every segment of the dictionary for a name per row
	auto where = per_row ? std::string() : " WHERE upper(segnam) = upper('" + DictSqlEscape(segnam) + "')";
	auto result = con.Query("SELECT field_name, \"offset\", length, datatype, " + decimals_expr +
	                        ", upper(segnam) FROM " + DictSource(context, dict) + where + " ORDER BY segnam, field_pos");
	if (result->HasError()) {
		throw BinderException("sap_idoc_encode_segment: failed to read dictionary: " + DictErrorLine(result->GetError()));
	}
	std::map<std::string, std::map<std::string, EncodeRule>> segments;
	for (auto &row : duckdb_compat::FetchRows(*result)) {
		EncodeRule rule;
		rule.name = Upper(row[0].ToString());
		rule.offset = row[1].GetValue<int64_t>();
		rule.length = row[2].GetValue<int64_t>();
		rule.datatype = row[3].IsNull() ? "" : Upper(row[3].ToString());
		rule.decimals = row[4].IsNull() ? -1 : row[4].GetValue<int64_t>();
		auto seg = row[5].IsNull() ? std::string() : row[5].ToString();
		if (rule.offset < 0 || rule.length < 0 ||
		    rule.offset + rule.length > static_cast<int64_t>(erpl_idoc::SDATA_LEN)) {
			throw BinderException("sap_idoc_encode_segment: field %s-%s lies outside SDATA", per_row ? seg : segnam,
			                      rule.name);
		}
		segments[seg][rule.name] = rule;
	}
	auto bind = make_uniq<EncodeSegmentBindData>();
	bind->segnam = segnam;
	bind->per_row = per_row;
	bind->map_values = map_values;
	if (per_row) {
		bind->segments = std::move(segments);
		return std::move(bind);
	}
	std::map<std::string, EncodeRule> by_name;
	if (!segments.empty()) {
		by_name = std::move(segments.begin()->second);
	}
	auto refuse = [&](const std::string &reason) -> unique_ptr<FunctionData> {
		if (!ERRORS) {
			throw BinderException(reason);
		}
		bind->rules.clear();
		bind->call_error = reason;
		return std::move(bind);
	};
	if (by_name.empty()) {
		return refuse(StringUtil::Format("sap_idoc_encode_segment: segment %s is not in the dictionary", segnam));
	}
	if (map_values) {
		bind->segments[Upper(segnam)] = std::move(by_name);
		return std::move(bind);
	}
	for (auto &child : StructType::GetChildTypes(idoc_compat::ExpressionType(*arguments[1]))) {
		auto field = duckdb_compat::Str(child.first);
		auto it = by_name.find(Upper(field));
		if (it == by_name.end()) {
			return refuse(StringUtil::Format("sap_idoc_encode_segment: %s has no field %s", segnam, Upper(field)));
		}
		bind->rules.push_back(it->second);
	}
	return std::move(bind);
}

[[noreturn]] void TooLong(const std::string &segnam, const EncodeRule &r, const std::string &text) {
	throw InvalidInputException("sap_idoc_encode_segment: %s-%s: '%s' is %llu characters, the field holds %lld",
	                            segnam, r.name, text, static_cast<unsigned long long>(Utf8Length(text)),
	                            static_cast<long long>(r.length));
}

// A number as SAP's CONDENSEd packed value: digits, '.', every decimal, trailing minus.
// "1.5e+20" -> "150000000000000000000", "1e-05" -> "0.00001": a DOUBLE's shortest exact text
// without its exponent, so every digit it has is checked against the field
std::string ExpandExponent(const std::string &text) {
	auto e = text.find_first_of("eE");
	if (e == std::string::npos) {
		return text;
	}
	std::string mant = text.substr(0, e);
	int64_t exp = std::stoll(text.substr(e + 1));
	std::string sign;
	if (!mant.empty() && (mant[0] == '-' || mant[0] == '+')) {
		sign = mant[0] == '-' ? "-" : "";
		mant.erase(0, 1);
	}
	auto dot = mant.find('.');
	std::string digits = dot == std::string::npos ? mant : mant.substr(0, dot) + mant.substr(dot + 1);
	int64_t point = (dot == std::string::npos ? static_cast<int64_t>(mant.size()) : static_cast<int64_t>(dot)) + exp;
	if (point <= 0) {
		return sign + "0." + std::string(static_cast<size_t>(-point), '0') + digits;
	}
	if (point >= static_cast<int64_t>(digits.size())) {
		return sign + digits + std::string(static_cast<size_t>(point - static_cast<int64_t>(digits.size())), '0');
	}
	return sign + digits.substr(0, static_cast<size_t>(point)) + "." + digits.substr(static_cast<size_t>(point));
}

std::string FormatDecimal(const std::string &segnam, const EncodeRule &r, const Value &v) {
	std::string text;
	switch (v.type().id()) {
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::FLOAT: {
		// the shortest text that reads back as this value: a cast to DECIMAL first rounded it, so
		// 1.2300000001 slipped into a 2-decimal field as 1.23
		auto d = v.GetValue<double>();
		if (!std::isfinite(d)) {
			throw InvalidInputException("sap_idoc_encode_segment: %s-%s: %s is not a number (%s)", segnam, r.name,
			                            v.ToString(), r.datatype);
		}
		text = ExpandExponent(v.ToString());
		break;
	}
	default:
		text = StringUtil::Replace(v.ToString(), " ", "");
	}
	bool negative = false;
	if (!text.empty() && text.back() == '-') {
		negative = true;
		text.pop_back();
	}
	if (!text.empty() && (text.front() == '-' || text.front() == '+')) {
		negative = text.front() == '-';
		text.erase(0, 1);
	}
	auto dot = text.find('.');
	std::string whole = dot == std::string::npos ? text : text.substr(0, dot);
	std::string frac = dot == std::string::npos ? "" : text.substr(dot + 1);
	if (whole.empty() || whole.find_first_not_of("0123456789") != std::string::npos ||
	    frac.find_first_not_of("0123456789") != std::string::npos) {
		throw InvalidInputException("sap_idoc_encode_segment: %s-%s: '%s' is not a number (%s)", segnam, r.name,
		                            v.ToString(), r.datatype);
	}
	int64_t decimals = r.decimals >= 0 ? r.decimals : static_cast<int64_t>(frac.size());
	// More fractional digits than the field keeps is an error unless they are zeros.
	while (static_cast<int64_t>(frac.size()) > decimals) {
		if (frac.back() != '0') {
			throw InvalidInputException("sap_idoc_encode_segment: %s-%s: %s has more than %lld decimals", segnam,
			                            r.name, v.ToString(), static_cast<long long>(decimals));
		}
		frac.pop_back();
	}
	frac.resize(static_cast<size_t>(decimals), '0');
	bool zero = whole.find_first_not_of('0') == std::string::npos && frac.find_first_not_of('0') == std::string::npos;
	auto out = whole + (decimals > 0 ? "." + frac : "");
	if (negative && !zero) {
		out += "-";
	}
	return out;
}

std::string FormatValue(const std::string &segnam, const EncodeRule &r, const Value &v) {
	// NULL, and empty text -- which is how a typed read returns a blank NUMC/CHAR -- is blank.
	if (v.IsNull() || (v.type().id() == LogicalTypeId::VARCHAR && StringValue::Get(v).empty())) {
		return "";
	}
	auto type = v.type().id();
	if (type == LogicalTypeId::BOOLEAN) {
		// #69: SAP's flags are CHAR(1), X or blank
		if (r.datatype == "CHAR" && r.length == 1) {
			return BooleanValue::Get(v) ? "X" : "";
		}
		throw InvalidInputException("sap_idoc_encode_segment: %s-%s: a BOOLEAN goes into a CHAR(1) flag field "
		                            "(true is X, false is blank); this field is %s(%lld)",
		                            segnam, r.name, r.datatype, static_cast<long long>(r.length));
	}
	const bool numeric_field = r.datatype == "NUMC" || r.datatype == "DEC" || r.datatype == "CURR" ||
	                           r.datatype == "QUAN" || r.datatype == "INT1" || r.datatype == "INT2" ||
	                           r.datatype == "INT4" || r.datatype == "FLTP";
	if ((type == LogicalTypeId::DOUBLE || type == LogicalTypeId::FLOAT) && !numeric_field) {
		// #63: its text would carry float noise (0.30000000000000004) into the IDoc unnoticed
		throw InvalidInputException("sap_idoc_encode_segment: %s-%s is %s text; a DOUBLE such as %s would be "
		                            "written with float noise. Pass a DECIMAL, e.g. CAST(x AS DECIMAL(15,2)), "
		                            "or format it: printf('%%.2f', x)",
		                            segnam, r.name, r.datatype, v.ToString());
	}
	if ((r.datatype == "DATS" && type != LogicalTypeId::DATE) || (r.datatype == "TIMS" && type != LogicalTypeId::TIME)) {
		// #63: text (or a number) for a date or time is checked as SAP would read it
		const bool dats = r.datatype == "DATS";
		auto text = v.ToString();
		bool ok = text.size() == (dats ? 8u : 6u) && text.find_first_not_of("0123456789") == std::string::npos;
		if (ok && dats && text != "00000000") {
			int32_t y = std::stoi(text.substr(0, 4)), m = std::stoi(text.substr(4, 2)), d = std::stoi(text.substr(6, 2));
			ok = y >= 1 && Date::IsValid(y, m, d);
		} else if (ok && !dats) {
			ok = std::stoi(text.substr(0, 2)) < 24 && std::stoi(text.substr(2, 2)) < 60 &&
			     std::stoi(text.substr(4, 2)) < 60;
		}
		if (!ok) {
			throw InvalidInputException(dats ? "sap_idoc_encode_segment: %s-%s: '%s' is not a date; DATS takes a "
			                                   "DATE or text YYYYMMDD"
			                                 : "sap_idoc_encode_segment: %s-%s: '%s' is not a time; TIMS takes a "
			                                   "TIME or text HHMMSS",
			                            segnam, r.name, text);
		}
		return text;
	}
	if (r.datatype == "DATS" && type == LogicalTypeId::DATE) {
		int32_t y, m, d;
		auto date = v.GetValue<date_t>();
		if (!(date != date_t::infinity() && date != date_t::ninfinity())) {
			throw InvalidInputException("sap_idoc_encode_segment: %s-%s: %s is not a date SAP can hold", segnam,
			                            r.name, v.ToString());
		}
		Date::Convert(date, y, m, d);
		if (y < 1 || y > 9999) {
			throw InvalidInputException("sap_idoc_encode_segment: %s-%s: %s is outside the years 0001-9999 a DATS "
			                            "holds",
			                            segnam, r.name, v.ToString());
		}
		char buf[16];
		snprintf(buf, sizeof(buf), "%04d%02d%02d", y, m, d);
		return buf;
	}
	if (r.datatype == "TIMS" && type == LogicalTypeId::TIME) {
		int32_t h, mi, s, us;
		Time::Convert(v.GetValue<dtime_t>(), h, mi, s, us);
		char buf[16];
		snprintf(buf, sizeof(buf), "%02d%02d%02d", h, mi, s);
		return buf;
	}
	if (r.datatype == "NUMC") {
		auto text = v.ToString();
		if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos) {
			throw InvalidInputException("sap_idoc_encode_segment: %s-%s: '%s' is not a number (NUMC)", segnam, r.name,
			                            text);
		}
		if (static_cast<int64_t>(text.size()) > r.length) {
			TooLong(segnam, r, text);
		}
		return std::string(static_cast<size_t>(r.length) - text.size(), '0') + text;
	}
	if (r.datatype == "DEC" || r.datatype == "CURR" || r.datatype == "QUAN") {
		return FormatDecimal(segnam, r, v);
	}
	return v.ToString();
}

// One row's SDATA; throws InvalidInputException for a value that does not fit its field.
template <class ENTRIES>
std::string EncodeRow(const EncodeSegmentBindData &bind, const ENTRIES &entries, idx_t row,
                      std::vector<int64_t> &offsets, std::vector<int64_t> &lengths, std::vector<std::string> &values) {
	offsets.clear();
	lengths.clear();
	values.clear();
	for (idx_t i = 0; i < bind.rules.size(); i++) {
		auto &rule = bind.rules[i];
		auto text = FormatValue(bind.segnam, rule, duckdb_compat::StructChild(entries[i]).GetValue(row));
		RejectControlChars(bind.segnam, rule, text);
		if (static_cast<int64_t>(Utf8Length(text)) > rule.length) {
			TooLong(bind.segnam, rule, text);
		}
		offsets.push_back(rule.offset);
		lengths.push_back(rule.length);
		values.push_back(std::move(text));
	}
	return erpl_idoc::EncodeSdata(offsets, lengths, values);
}

// R2: one row whose segment comes from a column, or whose values are a MAP. Throws
// InvalidInputException for an unknown or NULL segment, an unknown field, or a value that does not fit.
std::string EncodeRowDynamic(const EncodeSegmentBindData &bind, const UnifiedVectorFormat &seg_f,
                             Vector &values_vec, idx_t row, std::vector<int64_t> &offsets,
                             std::vector<int64_t> &lengths, std::vector<std::string> &values) {
	std::string segnam = bind.segnam;
	const std::map<std::string, EncodeRule> *fields = nullptr;
	if (bind.per_row) {
		auto idx = seg_f.sel->get_index(row);
		if (!seg_f.validity.RowIsValid(idx)) {
			throw InvalidInputException("sap_idoc_encode_segment: segnam is NULL");
		}
		segnam = Upper(UnifiedVectorFormat::GetData<string_t>(seg_f)[idx].GetString());
		auto it = bind.segments.find(segnam);
		if (it == bind.segments.end()) {
			throw InvalidInputException("sap_idoc_encode_segment: segment %s is not in the dictionary", segnam);
		}
		fields = &it->second;
	} else {
		if (!bind.call_error.empty()) {
			throw InvalidInputException(bind.call_error);
		}
		fields = &bind.segments.begin()->second;
	}
	auto rule_of = [&](const std::string &name) -> const EncodeRule & {
		auto it = fields->find(Upper(name));
		if (it == fields->end()) {
			throw InvalidInputException("sap_idoc_encode_segment: %s has no field %s", segnam, Upper(name));
		}
		return it->second;
	};
	offsets.clear();
	lengths.clear();
	values.clear();
	auto put = [&](const EncodeRule &rule, const Value &v) {
		auto text = FormatValue(segnam, rule, v);
		RejectControlChars(segnam, rule, text);
		if (static_cast<int64_t>(Utf8Length(text)) > rule.length) {
			TooLong(segnam, rule, text);
		}
		offsets.push_back(rule.offset);
		lengths.push_back(rule.length);
		values.push_back(std::move(text));
	};
	// a NULL STRUCT or MAP is a blank segment
	if (FlatVector::Validity(values_vec).RowIsValid(row)) {
		if (bind.map_values) {
			auto map = values_vec.GetValue(row);
			for (auto &entry : MapValue::GetChildren(map)) {
				auto &kv = StructValue::GetChildren(entry);
				put(rule_of(kv[0].ToString()), kv[1]);
			}
		} else {
			// a STRUCT with a per-row segment: a field the row's segment lacks must be NULL
			auto &child_types = StructType::GetChildTypes(values_vec.GetType());
			auto &entries = StructVector::GetEntries(values_vec);
			for (idx_t i = 0; i < child_types.size(); i++) {
				auto v = duckdb_compat::StructChild(entries[i]).GetValue(row);
				if (v.IsNull()) {
					continue;
				}
				put(rule_of(duckdb_compat::Str(child_types[i].first)), v);
			}
		}
	}
	return erpl_idoc::EncodeSdata(offsets, lengths, values);
}

// ERRORS: sap_idoc_encode_segment_error -- per row the reason it would not encode, NULL when it would
template <bool ERRORS>
void EncodeSegmentFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &bind = idoc_compat::BindData(state)->Cast<EncodeSegmentBindData>();
	const idx_t count = args.size();
	if (bind.per_row || bind.map_values) {
		const bool constant = count == 1 && args.AllConstant();
		UnifiedVectorFormat seg_f;
		args.data[0].ToUnifiedFormat(count, seg_f);
		auto &values_vec = args.data[1];
		values_vec.Flatten(count);
		result.SetVectorType(VectorType::FLAT_VECTOR);
		auto out = duckdb_compat::FlatData<string_t>(result);
		std::vector<int64_t> offsets, lengths;
		std::vector<std::string> values;
		for (idx_t row = 0; row < count; row++) {
			if (!ERRORS) {
				out[row] = StringVector::AddString(
				    result, EncodeRowDynamic(bind, seg_f, values_vec, row, offsets, lengths, values));
				continue;
			}
			std::string reason;
			try {
				EncodeRowDynamic(bind, seg_f, values_vec, row, offsets, lengths, values);
			} catch (InvalidInputException &e) {
				reason = ErrorData(e).RawMessage();
			}
			if (reason.empty()) {
				FlatVector::SetNull(result, row, true);
			} else {
				out[row] = StringVector::AddString(result, reason);
			}
		}
		if (constant) {
			result.SetVectorType(VectorType::CONSTANT_VECTOR);
		}
		return;
	}
	// the STRUCT is flattened once per chunk and read field by field from its children, instead of
	// a STRUCT Value per row (perf plan phase 4)
	const bool constant = count == 1 && args.AllConstant();
	auto &values_vec = args.data[1];
	values_vec.Flatten(count);
	auto &entries = StructVector::GetEntries(values_vec);
	auto &validity = FlatVector::Validity(values_vec);
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto out = duckdb_compat::FlatData<string_t>(result);
	std::vector<int64_t> offsets, lengths;
	std::vector<std::string> values;
	for (idx_t row = 0; row < count; row++) {
		if (!ERRORS) {
			if (validity.RowIsValid(row)) {
				out[row] = StringVector::AddString(result, EncodeRow(bind, entries, row, offsets, lengths, values));
			} else { // a NULL struct is a blank segment
				offsets.clear();
				lengths.clear();
				values.clear();
				out[row] = StringVector::AddString(result, erpl_idoc::EncodeSdata(offsets, lengths, values));
			}
			continue;
		}
		std::string reason; // a NULL struct stays NULL, as for any function
		if (validity.RowIsValid(row) && !bind.call_error.empty()) {
			reason = bind.call_error;
		} else if (validity.RowIsValid(row)) {
			try {
				EncodeRow(bind, entries, row, offsets, lengths, values);
			} catch (InvalidInputException &e) {
				reason = ErrorData(e).RawMessage();
			}
		}
		if (reason.empty()) {
			FlatVector::SetNull(result, row, true);
		} else {
			out[row] = StringVector::AddString(result, reason);
		}
	}
	if (constant) {
		result.SetVectorType(VectorType::CONSTANT_VECTOR);
	}
}

} // namespace

void RegisterIdocEncodeSegmentFunction(ExtensionLoader &loader) {
	ScalarFunction fun("sap_idoc_encode_segment", {LogicalType::VARCHAR, LogicalType::ANY, LogicalType::VARCHAR},
	                   LogicalType::VARCHAR, DATAZOO_GUARD(ERPL_IDOC_BANNER, EncodeSegmentFun<false>),
	                   idoc_compat::ScalarBind<EncodeSegmentBind<false>>());
	RegisterDocScalarFunction(
	    loader, std::move(fun),
	    "Build a 1000-character SDATA payload for one segment from typed values: struct fields are matched "
	    "to the dictionary's fields by name (case-insensitive) and placed at their offsets. DATE -> YYYYMMDD, "
	    "TIME -> HHMMSS, BOOLEAN -> X or blank in a CHAR(1) flag, NUMC zero-padded, DEC/CURR/QUAN left-justified "
	    "with every decimal of the field "
	    "(the dictionary's 'decimals') and a trailing minus -- as SAP's own BAPI-ALE outbound writes them. "
	    "A value longer than its field, more decimals than the field keeps, or an unknown field is an error; "
	    "a missing or NULL field is blank. values may also be a MAP with VARCHAR keys (field name -> value). "
	    "dict must be a constant; segnam may come from a column, then each row is encoded by its own "
	    "segment (an unknown or NULL segment is an error, and a STRUCT field the row's segment lacks must be NULL).",
	    {"SELECT sap_idoc_encode_segment('E1BPSBONEW', {airlineid: 'LH', connectid: 400, flightdate: DATE "
	     "'2030-12-15'}, 'fb.dict.parquet')",
	     "SELECT sap_idoc_encode_segment(segnam, map(list(field_name), list(value)), 'fb.dict.parquet') FROM fields "
	     "GROUP BY document_key, segnum, segnam"},
	    {"segnam", "values", "dict"});

	ScalarFunction err("sap_idoc_encode_segment_error", {LogicalType::VARCHAR, LogicalType::ANY, LogicalType::VARCHAR},
	                   LogicalType::VARCHAR, DATAZOO_GUARD(ERPL_IDOC_BANNER, EncodeSegmentFun<true>),
	                   idoc_compat::ScalarBind<EncodeSegmentBind<true>>());
	// A NULL segnam has a reason (not NULL): DuckDB's default NULL handling promises NULL out for NULL in.
	duckdb_compat::SetNullHandling(err, FunctionNullHandling::SPECIAL_HANDLING);
	RegisterDocScalarFunction(
	    loader, std::move(err),
	    "Why sap_idoc_encode_segment would reject a row: NULL when the values encode, otherwise the error the "
	    "encode would raise (a value longer than its field, not a date, too many decimals, ...). Lets one bad "
	    "row be reported with its reason instead of stopping the batch: keep the rows where it is NULL. "
	    "An unknown segment or field is the reason of every row (with segnam from a column: of the rows it "
	    "concerns, as is a NULL segnam); a dictionary that cannot be read still raises.",
	    {"SELECT k, sap_idoc_encode_segment_error('E1BPSBONEW', {airlineid: airline, passname: name}, "
	     "'fb.dict.parquet') AS reason FROM bookings WHERE reason IS NOT NULL"},
	    {"segnam", "values", "dict"});
}

} // namespace duckdb
