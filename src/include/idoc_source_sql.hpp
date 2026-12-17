#pragma once
// The SQL that reads a relation argument of the erpl_idoc functions: a query (the text starts with
// '(' or ends with ')') runs as one checked subquery, whatever it holds; a file goes to its reader by
// extension; with records an IDoc file, a glob or a LIST of them goes to sap_idoc_read_raw (with
// filename, its filename column too); anything else is a table or view name. Shared by
// __erpl_idoc_source_sql and sap_idoc_validate's dispatch.

#include "duckdb.hpp"
#include "idoc_dict_source.hpp"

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

// A relation argument is a query when its text, blanks around it ignored, starts with '(' or ends
// with ')': '(SELECT ...)' or a relation call such as sap_idoc_read_raw('dir/x.idoc'). Decided before
// the path rule, so a '/' inside a query (a path literal, a division, a string) does not make it a file.
inline bool SourceIsQuery(const std::string &s) {
	auto first = s.find_first_not_of(" \t\r\n");
	auto last = s.find_last_not_of(" \t\r\n");
	return first != std::string::npos && (s[first] == '(' || s[last] == ')');
}

inline std::string SourceSql(ClientContext &context, const Value &src, bool records, bool filename) {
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
	if (SourceIsQuery(s)) {
		return "SELECT * FROM " + DictQuerySource(context, s);
	}
	auto q = SqlQuote(s);
	// an IDoc file (records only) before the shared rule for everything else
	const bool table_file = EndsWithCI(s, ".csv") || EndsWithCI(s, ".csv.gz") || EndsWithCI(s, ".tsv") ||
	                        EndsWithCI(s, ".parquet") || EndsWithCI(s, ".json");
	if (records && !table_file &&
	    (s.find('/') != std::string::npos || s.find('\\') != std::string::npos || s.find('*') != std::string::npos ||
	     EndsWithCI(s, ".idoc") || EndsWithCI(s, ".txt") || EndsWithCI(s, ".dat"))) {
		return "SELECT * FROM sap_idoc_read_raw(" + q + raw_opts;
	}
	return "SELECT * FROM " + DictSource(context, s);
}


} // namespace duckdb
