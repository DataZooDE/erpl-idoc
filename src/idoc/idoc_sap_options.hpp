#pragma once
// The WHERE clause of one EDID4 batch as RFC_READ_TABLE OPTIONS lines (sap_idoc_sap_records):
// "DOCNUM IN ( '...' , '...' )", lines of at most 72 characters, a token never split across two.
// IDoc numbers keep only their letters and digits, so nothing else reaches SAP's dynamic WHERE.
#include <cctype>
#include <string>
#include <vector>

namespace erpl_idoc {

inline std::vector<std::string> Edid4OptionLines(const std::vector<std::string> &docnums, size_t count) {
	std::vector<std::string> lines {"DOCNUM IN ("};
	for (size_t i = 0; i < count && i < docnums.size(); i++) {
		std::string doc;
		for (char c : docnums[i]) {
			if (std::isalnum(static_cast<unsigned char>(c))) {
				doc += c;
			}
		}
		auto token = "'" + doc + "'" + (i + 1 < count && i + 1 < docnums.size() ? " ," : " )");
		if (lines.back().size() + 1 + token.size() > 72) {
			lines.emplace_back();
		}
		lines.back() += (lines.back().empty() ? "" : " ") + token;
	}
	return lines;
}

} // namespace erpl_idoc
