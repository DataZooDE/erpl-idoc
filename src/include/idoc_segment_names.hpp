#pragma once

// Segment type or segment definition: which segment a data record's SEGNAM names.
//
// SAP knows a segment under two names: its type (E1EDK01, Z1MARAM), which EDID4 stores and IDoc-XML
// uses as the element name, and its definition (E2EDK01005, Z2MARAM000): the type with its '1'
// turned into a '2' plus a three-digit version, one per release that changed the segment. SAP's file
// port writes the DEFINITION into SEGNAM. The readers that work from a dictionary resolve such a name
// to the segment type and report the type, so a file-port file reads like EDID4.
//
// Pure C++, no DuckDB: unit-tested in test/cpp.

#include <cctype>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace erpl_idoc {

// The segment type SAP's naming rule makes of a segment definition -- E2EDK01005 -> E1EDK01,
// Z2MARAM000 -> Z1MARAM, /ABC/2SEG001 -> /ABC/1SEG -- or "" if `name` is not shaped like one (it must
// end in three digits and have the '2' after its namespace, if any).
inline std::string SegmentTypeOfDefinition(const std::string &name) {
	if (name.size() < 5) {
		return std::string();
	}
	for (size_t i = name.size() - 3; i < name.size(); i++) {
		if (!std::isdigit(static_cast<unsigned char>(name[i]))) {
			return std::string();
		}
	}
	std::string type = name.substr(0, name.size() - 3);
	size_t pos = 1; // E2..., Z2..., Y2...
	if (type[0] == '/') {
		auto close = type.find('/', 1);
		if (close == std::string::npos) {
			return std::string();
		}
		pos = close + 1; // /ABC/2...
	}
	if (pos >= type.size() || type[pos] != '2') {
		return std::string();
	}
	type[pos] = '1';
	return type;
}

// The segment names a dictionary (or segment structure) knows: its segment types and, where it has a
// segdef column, which type each definition belongs to.
class SegmentNames {
public:
	void AddType(const std::string &segnam) {
		if (!segnam.empty()) {
			types_.insert(segnam);
		}
	}
	void AddDefinition(const std::string &segdef, const std::string &segnam) {
		if (!segdef.empty() && !segnam.empty() && segdef != segnam) {
			definitions_.emplace(segdef, segnam);
		}
	}
	bool KnowsType(const std::string &segnam) const {
		return types_.count(segnam) > 0;
	}

	// The segment type `name` stands for: `name` itself when it is a known type; the type of a known
	// definition; else, by SAP's naming rule, the type of a definition of another release (E2EDK01004
	// with a dictionary of E2EDK01005), when that type is known; else `name` unchanged (unknown).
	std::string Resolve(const std::string &name) const {
		if (types_.count(name)) {
			return name;
		}
		auto it = definitions_.find(name);
		if (it != definitions_.end()) {
			return it->second;
		}
		auto type = SegmentTypeOfDefinition(name);
		if (!type.empty() && types_.count(type)) {
			return type;
		}
		return name;
	}

private:
	std::unordered_set<std::string> types_;
	std::unordered_map<std::string, std::string> definitions_;
};

} // namespace erpl_idoc
