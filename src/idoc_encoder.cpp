#include "duckdb.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/time.hpp"

#include "idoc_functions.hpp"
#include "idoc_format.hpp"
#include "idoc_doc.hpp"
#include "idoc_scalar_compat.hpp"
#include "duckdb_compat.hpp"
#include "erpl_idoc_banner.hpp"

namespace duckdb {

using erpl_idoc::EncodeControl;
using erpl_idoc::EncodeDataRecord;
using erpl_idoc::EncodeSdata;

static std::string ValStr(const Value &v) {
	return v.IsNull() ? std::string() : v.ToString();
}
static int64_t ValI64(const Value &v) {
	return v.IsNull() ? 0 : v.GetValue<int64_t>();
}
static std::vector<std::string> ListStr(const Value &list) {
	std::vector<std::string> out;
	if (list.IsNull()) {
		return out;
	}
	for (auto &c : ListValue::GetChildren(list)) {
		out.push_back(ValStr(c));
	}
	return out;
}
static std::vector<int64_t> ListI64(const Value &list) {
	std::vector<int64_t> out;
	if (list.IsNull()) {
		return out;
	}
	for (auto &c : ListValue::GetChildren(list)) {
		out.push_back(ValI64(c));
	}
	return out;
}

// Characters, not bytes: a field holds so many characters, and a VARCHAR is UTF-8.
static idx_t CharLength(const std::string &s) {
	idx_t n = 0;
	for (unsigned char c : s) {
		if ((c & 0xC0) != 0x80) {
			n++;
		}
	}
	return n;
}

// A value that does not fit its field is an error, never a silent cut (#59, #60).
static void CheckText(const char *fun, const char *field, const std::string &value, idx_t width) {
	if (CharLength(value) > width) {
		throw InvalidInputException("%s: %s '%s' is %llu characters, the field holds %llu", fun, field, value,
		                            (unsigned long long)CharLength(value), (unsigned long long)width);
	}
}
static void CheckNumber(const char *fun, const char *field, int64_t value, int64_t max) {
	if (value < 0 || value > max) {
		throw InvalidInputException("%s: %s %lld does not fit the field (0 to %lld)", fun, field, (long long)value,
		                            (long long)max);
	}
}

// sap_idoc_encode_sdata(offsets LIST<INT>, lengths LIST<INT>, values LIST<VARCHAR>) -> VARCHAR(1000)
static void EncodeSdataFun(DataChunk &args, ExpressionState &state, Vector &result) {
	for (idx_t row = 0; row < args.size(); row++) {
		auto off = ListI64(args.data[0].GetValue(row));
		auto len = ListI64(args.data[1].GetValue(row));
		auto val = ListStr(args.data[2].GetValue(row));
		auto sdata = EncodeSdata(off, len, val);
		result.SetValue(row, Value(sdata));
	}
	if (args.size() == 1) {
		result.SetVectorType(VectorType::CONSTANT_VECTOR);
	}
}

// sap_idoc_encode_data_record(segnam, mandt, docnum, segnum, psgnum, hlevel, sdata) -> BLOB(1063)
// Reads the argument vectors directly instead of a Value per argument and row (perf plan phase 4).
// A NULL text is empty and a NULL number 0, as before.
static void EncodeDataRecordFun(DataChunk &args, ExpressionState &state, Vector &result) {
	static const char *fun = "sap_idoc_encode_data_record";
	const idx_t count = args.size();
	UnifiedVectorFormat f[7];
	for (idx_t i = 0; i < 7; i++) {
		args.data[i].ToUnifiedFormat(count, f[i]);
	}
	auto text = [&](idx_t col, idx_t row) {
		auto idx = f[col].sel->get_index(row);
		return f[col].validity.RowIsValid(idx) ? UnifiedVectorFormat::GetData<string_t>(f[col])[idx].GetString()
		                                       : std::string();
	};
	auto number = [&](idx_t col, idx_t row) -> int64_t {
		auto idx = f[col].sel->get_index(row);
		return f[col].validity.RowIsValid(idx) ? UnifiedVectorFormat::GetData<int64_t>(f[col])[idx] : 0;
	};
	const bool constant = count == 1 && args.AllConstant();
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto out = duckdb_compat::FlatData<string_t>(result);
	for (idx_t row = 0; row < count; row++) {
		auto segnam = text(0, row);
		auto mandt = text(1, row);
		auto docnum = number(2, row);
		auto segnum = number(3, row);
		auto psgnum = number(4, row);
		auto hlevel = number(5, row);
		auto sdata = text(6, row);
		CheckText(fun, "SEGNAM", segnam, 30);
		CheckText(fun, "MANDT", mandt, 3);
		CheckNumber(fun, "DOCNUM", docnum, 9999999999999999LL);
		CheckNumber(fun, "SEGNUM", segnum, 999999);
		CheckNumber(fun, "PSGNUM", psgnum, 999999);
		CheckNumber(fun, "HLEVEL", hlevel, 99);
		if (CharLength(sdata) > erpl_idoc::SDATA_LEN) {
			throw InvalidInputException("%s: SDATA is %llu characters, the field holds 1000", fun,
			                            (unsigned long long)CharLength(sdata));
		}
		out[row] = StringVector::AddStringOrBlob(result, EncodeDataRecord(segnam, mandt, docnum, segnum, psgnum, hlevel, sdata));
	}
	if (constant) {
		result.SetVectorType(VectorType::CONSTANT_VECTOR);
	}
}

// sap_idoc_encode_control(values) -> BLOB(524). values is either
//   - a LIST of all 36 EDI_DC40 fields, in order, or
//   - a STRUCT of the fields to set, by name ({idoctyp: ..., sndprn: ...}); the rest stay blank,
//     TABNAM defaults to EDI_DC40, CREDAT takes a DATE and CRETIM a TIME.
// A value too long for its field, a list of another length, or an unknown field name is an
// error (#59): a field shifted by one or cut short sends the IDoc to the wrong partner.
struct EncodeControlBindData : public FunctionData {
	bool by_name = false;
	vector<idx_t> field_of_child; // STRUCT form: the EDI_DC40 field each child sets
	unique_ptr<FunctionData> Copy() const override {
		auto copy = make_uniq<EncodeControlBindData>();
		copy->by_name = by_name;
		copy->field_of_child = field_of_child;
		return std::move(copy);
	}
	bool Equals(const FunctionData &other_p) const override {
		auto &o = other_p.Cast<EncodeControlBindData>();
		return by_name == o.by_name && field_of_child == o.field_of_child;
	}
};

static unique_ptr<FunctionData> EncodeControlBind(ClientContext &context, vector<unique_ptr<Expression>> &arguments,
                                                  LogicalType &return_type) {
	auto bind = make_uniq<EncodeControlBindData>();
	auto &type = idoc_compat::ExpressionType(*arguments[0]);
	if (type.id() == LogicalTypeId::STRUCT) {
		bind->by_name = true;
		for (auto &child : StructType::GetChildTypes(type)) {
			const std::string child_name = duckdb_compat::Str(child.first); // an Identifier on DuckDB 2.0
			idx_t found = erpl_idoc::EDI_DC40_FIELD_COUNT;
			for (idx_t f = 0; f < erpl_idoc::EDI_DC40_FIELD_COUNT; f++) {
				if (StringUtil::CIEquals(child_name, erpl_idoc::EDI_DC40_FIELDS[f].name)) {
					found = f;
				}
			}
			if (found == erpl_idoc::EDI_DC40_FIELD_COUNT) {
				throw BinderException("sap_idoc_encode_control: EDI_DC40 has no field %s (the fields are the "
				                      "columns of sap_idoc_read_control: idoctyp, mestyp, sndprn, rcvprn, arckey, ...)",
				                      StringUtil::Upper(child_name));
			}
			bind->field_of_child.push_back(found);
		}
	} else if (type.id() != LogicalTypeId::LIST && type.id() != LogicalTypeId::SQLNULL) {
		throw BinderException("sap_idoc_encode_control: values must be a STRUCT of fields by name, e.g. "
		                      "{idoctyp: 'ORDERS05', mestyp: 'ORDERS'}, or a LIST of all 36 EDI_DC40 fields");
	}
	return_type = LogicalType::BLOB;
	return std::move(bind);
}

static std::string ControlValueText(idx_t field, const Value &v) {
	if (v.IsNull()) {
		return std::string();
	}
	if (v.type().id() == LogicalTypeId::DATE) {
		int32_t y, m, d;
		auto date = v.GetValue<date_t>();
		if ((date != date_t::infinity() && date != date_t::ninfinity())) {
			Date::Convert(date, y, m, d);
		}
		if (!(date != date_t::infinity() && date != date_t::ninfinity()) || y < 1 || y > 9999) {
			throw InvalidInputException("sap_idoc_encode_control: %s: %s is outside the years 0001-9999 a date "
			                            "field holds",
			                            erpl_idoc::EDI_DC40_FIELDS[field].name, v.ToString());
		}
		char buf[16];
		snprintf(buf, sizeof(buf), "%04d%02d%02d", y, m, d);
		return buf;
	}
	if (v.type().id() == LogicalTypeId::TIME) {
		int32_t h, mi, sec, us;
		Time::Convert(v.GetValue<dtime_t>(), h, mi, sec, us);
		char buf[16];
		snprintf(buf, sizeof(buf), "%02d%02d%02d", h, mi, sec);
		return buf;
	}
	return v.ToString();
}

static void EncodeControlFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &bind = idoc_compat::BindData(state)->Cast<EncodeControlBindData>();
	for (idx_t row = 0; row < args.size(); row++) {
		auto input = args.data[0].GetValue(row);
		if (input.IsNull()) {
			result.SetValue(row, Value(LogicalType::BLOB));
			continue;
		}
		std::vector<std::string> fields(erpl_idoc::EDI_DC40_FIELD_COUNT);
		if (bind.by_name) {
			fields[0] = "EDI_DC40";
			auto &children = StructValue::GetChildren(input);
			for (idx_t i = 0; i < children.size(); i++) {
				auto f = bind.field_of_child[i];
				fields[f] = ControlValueText(f, children[i]);
			}
		} else {
			auto &children = ListValue::GetChildren(input);
			if (children.size() != erpl_idoc::EDI_DC40_FIELD_COUNT) {
				throw InvalidInputException(
				    "sap_idoc_encode_control: the list has %llu values, EDI_DC40 has 36 fields; pass all 36 in "
				    "order, or a STRUCT of the fields to set by name, e.g. {idoctyp: 'ORDERS05', arckey: 'K1'}",
				    (unsigned long long)children.size());
			}
			for (idx_t i = 0; i < children.size(); i++) {
				fields[i] = ControlValueText(i, children[i]);
			}
		}
		for (idx_t f = 0; f < fields.size(); f++) {
			auto &spec = erpl_idoc::EDI_DC40_FIELDS[f];
			CheckText("sap_idoc_encode_control", spec.name, fields[f], spec.length);
			for (unsigned char c : fields[f]) {
				if (c < 0x20 || c == 0x7F) {
					throw InvalidInputException("sap_idoc_encode_control: %s contains a control character 0x%02X",
					                            spec.name, static_cast<unsigned>(c));
				}
			}
		}
		result.SetValue(row, Value::BLOB_RAW(EncodeControl(fields)));
	}
	if (args.size() == 1) {
		result.SetVectorType(VectorType::CONSTANT_VECTOR);
	}
}

void RegisterIdocEncoderFunctions(ExtensionLoader &loader) {
	RegisterDocScalarFunction(
	    loader,
	    ScalarFunction("sap_idoc_encode_sdata",
	                   {LogicalType::LIST(LogicalType::BIGINT), LogicalType::LIST(LogicalType::BIGINT),
	                    LogicalType::LIST(LogicalType::VARCHAR)},
	                   LogicalType::VARCHAR, DATAZOO_GUARD(ERPL_IDOC_BANNER, EncodeSdataFun)),
	    "Compose a 1000-byte IDoc SDATA payload by placing each value at its (offset, length) — the "
	    "parallel lists come from the segment dictionary. Values are space-padded/truncated to width.",
	    {"SELECT sap_idoc_encode_sdata([0,3], [3,4], ['LH','0400'])"}, {"offsets", "lengths", "values"});

	RegisterDocScalarFunction(
	    loader,
	    ScalarFunction("sap_idoc_encode_data_record",
	                   {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::BIGINT,
	                    LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::VARCHAR},
	                   LogicalType::BLOB, DATAZOO_GUARD(ERPL_IDOC_BANNER, EncodeDataRecordFun)),
	    "Compose a 1063-byte EDI_DD40 data record (BLOB). Numeric header fields (docnum, segnum, psgnum, "
	    "hlevel) are zero-padded to SAP widths; segnam/mandt/sdata are placed as-is. A value that does not "
	    "fit its field is an error.",
	    {"SELECT sap_idoc_encode_data_record('E1BPSBONEW','001',0,2,1,2, "
	     "sap_idoc_encode_sdata([0,3], [3,4], ['LH','0400']))"},
	    {"segnam", "mandt", "docnum", "segnum", "psgnum", "hlevel", "sdata"});

	RegisterDocScalarFunction(
	    loader,
	    ScalarFunction("sap_idoc_encode_control", {LogicalType::ANY}, LogicalType::BLOB,
	                   DATAZOO_GUARD(ERPL_IDOC_BANNER, EncodeControlFun),
	                   idoc_compat::ScalarBind<EncodeControlBind>()),
	    "Compose a 524-byte EDI_DC40 control record (BLOB). values is a STRUCT of the fields to set, by name "
	    "(the columns of sap_idoc_read_control; TABNAM defaults to EDI_DC40, CREDAT takes a DATE, CRETIM a "
	    "TIME), or a LIST of all 36 fields in EDI_DC40 order. A value too long for its field, a list of "
	    "another length or an unknown field is an error.",
	    {"SELECT sap_idoc_encode_control({mandt: '001', direct: '2', idoctyp: 'ORDERS05', mestyp: 'ORDERS', "
	     "sndprn: 'PARTNER1', rcvprn: 'A4HCLNT001', arckey: 'PO-4711'})"},
	    {"values"});
}

} // namespace duckdb
