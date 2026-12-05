#pragma once

// The typed decode rules shared by the file readers (sap_idoc_read_segment) and the
// table/scalar decoders (sap_idoc_decode, sap_idoc_decode_fields, #39): one place, so the
// two paths cannot drift apart. Moved here verbatim from idoc_typed_reader.cpp.

#include "duckdb.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/time.hpp"

#include "duckdb_compat.hpp"
#include "idoc_format.hpp"

#include <algorithm>
#include <string>

namespace duckdb {

using erpl_idoc::RTrim;

// One field's slicing rule taken from the dictionary.
struct TypedFieldRule {
	std::string name;
	int64_t offset;
	int64_t length;
	std::string datatype;
	int64_t field_pos = 0; // used by sap_idoc_read_fields (long form)
	// sap_idoc_read_segment(typed := true): SQL type this field decodes to.
	enum class Kind { TEXT, DATE, TIME, DECIMAL };
	Kind kind = Kind::TEXT;
	LogicalType type = LogicalType::VARCHAR;
	int64_t decimals = -1; // from the dictionary's optional `decimals` column; -1 = not supplied
};

inline std::string UpperAscii(std::string s) {
	for (auto &c : s) {
		c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
	}
	return s;
}

// Map a SAP DDIC datatype to a SQL type. SAP's IDOCTYPE_READ_COMPLETE reports no decimals, so
// DEC/CURR/QUAN only become DECIMAL when the dictionary supplies them; otherwise they stay text.
// NUMC stays text on purpose: leading zeros are significant for keys.
inline void ApplyTypedMapping(TypedFieldRule &rule) {
	auto dt = UpperAscii(rule.datatype);
	if (dt == "DATS") {
		rule.kind = TypedFieldRule::Kind::DATE;
		rule.type = LogicalType::DATE;
	} else if (dt == "TIMS") {
		rule.kind = TypedFieldRule::Kind::TIME;
		rule.type = LogicalType::TIME;
	} else if ((dt == "DEC" || dt == "CURR" || dt == "QUAN") && rule.decimals >= 0) {
		// precision covers the field's external length (and at least decimals + 1 digits); a field that
		// cannot fit DuckDB's DECIMAL(38) stays text rather than being silently capped
		auto width = std::max<int64_t>(rule.length, rule.decimals + 1);
		if (width <= 38) {
			rule.kind = TypedFieldRule::Kind::DECIMAL;
			rule.type = LogicalType::DECIMAL(static_cast<uint8_t>(width), static_cast<uint8_t>(rule.decimals));
		}
	}
}

// What a valid value looks like, for the strict-mode error message.
inline std::string ExpectedShape(const TypedFieldRule &f) {
	switch (f.kind) {
	case TypedFieldRule::Kind::DATE:
		return "a valid date as YYYYMMDD";
	case TypedFieldRule::Kind::TIME:
		return "a valid time as HHMMSS, 000000-235959";
	default:
		return "a decimal with at most " + std::to_string(f.decimals) + " fractional digits";
	}
}

inline bool AllDigits(const std::string &s) {
	return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

// Parse the (already decoded) text of one field. Returns false when the text is not a valid value
// of the field's type; blank text and the all-zero SAP date are a valid NULL.
inline bool ParseTypedValue(const TypedFieldRule &f, const std::string &raw, Value &out) {
	auto text = RTrim(raw);
	size_t lead = text.find_first_not_of(' ');
	text = lead == std::string::npos ? std::string() : text.substr(lead);
	out = Value(f.type); // NULL of the column type
	if (text.empty()) {
		return true;
	}
	switch (f.kind) {
	case TypedFieldRule::Kind::DATE: {
		if (text == "00000000") {
			return true;
		}
		if (text.size() != 8 || !AllDigits(text)) {
			return false;
		}
		int32_t y = std::stoi(text.substr(0, 4)), m = std::stoi(text.substr(4, 2)), d = std::stoi(text.substr(6, 2));
		if (y < 1 || !Date::IsValid(y, m, d)) {
			return false;
		}
		out = Value::DATE(Date::FromDate(y, m, d));
		return true;
	}
	case TypedFieldRule::Kind::TIME: {
		if (text.size() != 6 || !AllDigits(text)) {
			return false;
		}
		int32_t h = std::stoi(text.substr(0, 2)), mi = std::stoi(text.substr(2, 2)), sec = std::stoi(text.substr(4, 2));
		if (h > 23 || !Time::IsValidTime(h, mi, sec, 0)) { // DuckDB accepts 24:00:00; SAP TIMS does not
			return false;
		}
		out = Value::TIME(Time::FromTime(h, mi, sec, 0));
		return true;
	}
	case TypedFieldRule::Kind::DECIMAL: {
		// SAP writes a trailing minus ("5.000-"); a leading '+' is tolerated.
		if (text.back() == '-') {
			text = "-" + text.substr(0, text.size() - 1);
		} else if (text.front() == '+') {
			text.erase(0, 1);
		}
		if (text.find_first_not_of("-.0123456789") != std::string::npos) {
			return false;
		}
		// never round silently: more fractional digits than the dictionary's scale is invalid
		auto dot = text.find('.');
		if (dot != std::string::npos && static_cast<int64_t>(text.size() - dot - 1) > f.decimals) {
			return false;
		}
		string error;
		return duckdb_compat::TryCastValue(Value(text), f.type, out, &error, true);
	}
	default:
		return false;
	}
}


} // namespace duckdb
