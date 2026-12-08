// sap_idoc_sap_records' batch WHERE clause (Edid4OptionLines), without SAP: every IDoc number once,
// lines of at most 72 characters, no token split, nothing but letters and digits inside quotes.
#include "catch.hpp"
#include "idoc_sap_options.hpp"

#include <regex>
#include <string>
#include <vector>

using namespace erpl_idoc;

namespace {
std::vector<std::string> Docnums(size_t n) {
	std::vector<std::string> d;
	for (size_t i = 0; i < n; i++) {
		auto s = std::to_string(i + 1);
		d.push_back(std::string(16 - s.size(), '0') + s);
	}
	return d;
}
} // namespace

TEST_CASE("EDID4 batch OPTIONS lines", "[idoc][sap_options]") {
	for (size_t n : {size_t(1), size_t(7), size_t(100), size_t(101), size_t(10000)}) {
		INFO("n = " << n);
		auto docs = Docnums(n);
		auto lines = Edid4OptionLines(docs, n);
		std::string joined;
		for (auto &l : lines) {
			REQUIRE(l.size() <= 72);
			REQUIRE(!l.empty());
			joined += l + " ";
		}
		// a token never spans two lines: every quoted number sits whole on one line
		size_t found = 0;
		for (auto &l : lines) {
			std::regex q("'([0-9]{16})'");
			for (auto it = std::sregex_iterator(l.begin(), l.end(), q); it != std::sregex_iterator(); ++it) {
				REQUIRE((*it)[1] == docs[found]);
				found++;
			}
		}
		REQUIRE(found == n);
		REQUIRE(joined.rfind("DOCNUM IN (", 0) == 0);
		REQUIRE(lines.back().substr(lines.back().size() - 1) == ")");
	}
	// only the first `count` numbers
	REQUIRE(Edid4OptionLines(Docnums(5), 2) == std::vector<std::string> {"DOCNUM IN ( '0000000000000001' , '0000000000000002' )"});
	// quotes and anything else are dropped from a number
	REQUIRE(Edid4OptionLines({"12' OR '1'='1"}, 1) == std::vector<std::string> {"DOCNUM IN ( '12OR11' )"});
}
