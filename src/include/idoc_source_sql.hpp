#pragma once
// The SQL that reads a relation argument of the erpl_idoc functions: a file goes to its reader by
// extension; with records an IDoc file, a glob or a LIST of them goes to sap_idoc_read_raw (with
// filename, its filename column too); anything else is a table or view name. Shared by
// __erpl_idoc_source_sql and sap_idoc_validate's dispatch.

#include "duckdb.hpp"

#include <cstring>
#include <string>

namespace duckdb {

inline std::string SqlQuote(const std::string &s) {
	std::string out = "'";
	for (char c : s) {
		out += c;
		if (c == '\'') {
			out += '\'';
		}
	}
	return out + "'";
}

inline bool EndsWithCI(const std::string &s, const char *suffix) {
	auto n = strlen(suffix);
	return s.size() >= n && StringUtil::CIEquals(s.substr(s.size() - n), suffix);
}

inline std::string SourceSql(const Value &src, bool records, bool filename) {
	const std::string raw_opts = filename ? ", filename := true)" : ")";
	if (src.type().id() == LogicalTypeId::LIST) {
		if (!records) {
			throw InvalidInputException("erpl_idoc: a LIST of paths is only for IDoc files; give one file "
			                            "or table here");
		}
		std::string list = "[";
		for (auto &c : ListValue::GetChildren(src)) {
			if (c.IsNull()) {
				throw InvalidInputException("erpl_idoc: the LIST of paths holds a NULL");
			}
			list += (list.size() > 1 ? ", " : "") + SqlQuote(c.ToString());
		}
		return "SELECT * FROM sap_idoc_read_raw(" + list + "]" + raw_opts;
	}
	auto s = src.ToString();
	auto q = SqlQuote(s);
	if (EndsWithCI(s, ".csv") || EndsWithCI(s, ".csv.gz") || EndsWithCI(s, ".tsv")) {
		return "SELECT * FROM read_csv_auto(" + q + ")";
	}
	if (EndsWithCI(s, ".parquet")) {
		return "SELECT * FROM read_parquet(" + q + ")";
	}
	if (EndsWithCI(s, ".json")) {
		return "SELECT * FROM read_json_auto(" + q + ")";
	}
	if (records && (s.find('/') != std::string::npos || s.find('*') != std::string::npos || EndsWithCI(s, ".idoc") ||
	                EndsWithCI(s, ".txt") || EndsWithCI(s, ".dat"))) {
		return "SELECT * FROM sap_idoc_read_raw(" + q + raw_opts;
	}
	if (s.find('/') != std::string::npos) {
		return "SELECT * FROM read_csv_auto(" + q + ")";
	}
	return "SELECT * FROM " + s;
}


} // namespace duckdb
