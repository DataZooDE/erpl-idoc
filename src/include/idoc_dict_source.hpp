#pragma once

// Shared, injection-hardened handling of a "dictionary source" argument — a file
// path (.csv/.parquet/.json), a table/view name, or an explicit relation expression.
// Used by sap_idoc_read_segment, sap_idoc_dict_offsets and sap_idoc_dict_validate so the same
// safety rules apply everywhere.

#include "duckdb.hpp"
#include "duckdb/main/connection.hpp"

#include "duckdb_compat.hpp"
#include "idoc_segment_names.hpp"

#include <cctype>
#include <string>

namespace duckdb {

// The first line of an error from reading a dictionary: DuckDB appends the SQL generated around the
// user's argument ("LINE 1: SELECT field_name, ..."), which only confuses (#67).
inline std::string DictErrorLine(const std::string &error) {
	auto nl = error.find('\n');
	return nl == std::string::npos ? error : error.substr(0, nl);
}

inline std::string DictSqlEscape(const std::string &s) {
	std::string out;
	for (char c : s) {
		if (c == '\'') {
			out += "''";
		} else {
			out += c;
		}
	}
	return out;
}

inline bool DictIsSafeIdentifier(const std::string &s) {
	if (s.empty()) {
		return false;
	}
	for (char c : s) {
		if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.' || c == '$' || c == '"')) {
			return false;
		}
	}
	return true;
}

// Turn a dictionary (or any table-shaped) source into a SQL FROM expression -- the one rule every
// erpl_idoc function follows: a file by its extension, in any case (.csv, .csv.gz, .tsv, .parquet,
// .json); a relation expression (contains '(') as trusted SQL; another path (with / or \) as CSV;
// else a table or view name, which must be an identifier. File paths become quoted-literal reader
// calls (injection-safe).
inline std::string DictSource(const std::string &dict) {
	auto ends_with = [&](const char *suf) {
		std::string s(suf);
		return dict.size() >= s.size() && StringUtil::CIEquals(dict.substr(dict.size() - s.size()), s);
	};
	if (ends_with(".csv") || ends_with(".csv.gz") || ends_with(".tsv")) {
		return "read_csv_auto('" + DictSqlEscape(dict) + "')";
	}
	if (ends_with(".parquet")) {
		return "read_parquet('" + DictSqlEscape(dict) + "')";
	}
	if (ends_with(".json")) {
		return "read_json_auto('" + DictSqlEscape(dict) + "')";
	}
	if (dict.find('(') != std::string::npos) {
		return dict; // explicit relation expression — trusted SQL
	}
	if (dict.find('/') != std::string::npos || dict.find('\\') != std::string::npos) {
		return "read_csv_auto('" + DictSqlEscape(dict) + "')"; // path without a known extension
	}
	if (!DictIsSafeIdentifier(dict)) {
		throw BinderException(
		    "dictionary '%s' is not a file path, a valid table/view name, or a relation expression", dict);
	}
	return dict; // validated table / view identifier
}

// Adds the segment names of a dictionary or segment structure to `names`: every segnam as a segment
// type and, where the relation has a segdef column (sap_idoc_dictionary and sap_idoc_structure have one),
// segdef -> segnam. `from` is a SQL FROM expression (DictSource, or a parenthesised query).
inline void AddSegmentNames(Connection &con, const std::string &from, const char *fname, const char *what,
                            erpl_idoc::SegmentNames &names) {
	auto probe = con.Query("SELECT * FROM " + from + " LIMIT 0");
	if (probe->HasError()) {
		throw BinderException("%s: cannot read the %s: %s", fname, what, DictErrorLine(probe->GetError()));
	}
	bool has_segdef = false;
	for (auto &col : duckdb_compat::ResultNames(*probe)) {
		has_segdef = has_segdef || StringUtil::CIEquals(col, "segdef");
	}
	auto result = con.Query("SELECT DISTINCT trim(CAST(segnam AS VARCHAR)), " +
	                        std::string(has_segdef ? "trim(CAST(segdef AS VARCHAR))" : "NULL::VARCHAR") + " FROM " +
	                        from);
	if (result->HasError()) {
		throw BinderException("%s: cannot read the %s: %s", fname, what, DictErrorLine(result->GetError()));
	}
	for (auto &row : duckdb_compat::FetchRows(*result)) {
		if (row[0].IsNull()) {
			continue;
		}
		auto segnam = row[0].ToString();
		names.AddType(segnam);
		if (!row[1].IsNull()) {
			names.AddDefinition(row[1].ToString(), segnam);
		}
	}
}

inline erpl_idoc::SegmentNames LoadSegmentNames(ClientContext &context, const std::string &dict, const char *fname) {
	Connection con(*context.db);
	erpl_idoc::SegmentNames names;
	AddSegmentNames(con, DictSource(dict), fname, "dictionary", names);
	return names;
}

} // namespace duckdb
