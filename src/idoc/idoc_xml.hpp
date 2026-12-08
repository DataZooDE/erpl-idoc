#pragma once

// Pure, offline IDoc-XML model (parse + emit) built on tinyxml2. No DuckDB, no SAP.
// IDoc-XML is the self-describing serialization: the root element is the basic type
// (IDOCTYP), each <IDOC> holds a control record <EDI_DC40> and segment elements whose
// leaf children are named fields. Hierarchy is XML nesting (hlevel = nesting depth).

#include "idoc_format.hpp"

#include <string>
#include <vector>

namespace erpl_idoc {

struct XmlField {
	std::string name;
	std::string value;
};

struct XmlSegment {
	std::string segnam;
	int hlevel;                    // 1 for a direct child of <IDOC>, +1 per nesting
	std::vector<XmlField> fields;  // leaf field elements of this segment
};

struct XmlIdoc {
	std::vector<XmlField> control;   // EDI_DC40 fields
	std::vector<XmlSegment> segments; // flattened, in document order, with hlevel
};

// Parse an IDoc-XML document into one XmlIdoc per <IDOC>. Throws std::runtime_error on
// malformed XML or a structure that is not recognizably IDoc-XML.
std::vector<XmlIdoc> ParseIdocXml(const std::string &xml);

// IDoc-XML read one IDoc at a time (perf plan phase 5): a scanner walks the byte stream at the
// document level -- prolog, comments, processing instructions, CDATA, a DOCTYPE, the root -- and
// cuts out each <IDOC>...</IDOC>, which tinyxml2 then parses alone. Memory is one IDoc plus a
// bounded read buffer, whatever the file's size. Results and errors are those of ParseIdocXml;
// an error may come after the IDocs before it were returned.
class IdocXmlStreamer {
public:
	explicit IdocXmlStreamer(ByteSource src);
	// The next IDoc; false at the end of the document. Throws std::runtime_error as ParseIdocXml does.
	bool Next(XmlIdoc &out);
	// Peak bytes buffered so far -- for tests asserting bounded memory.
	size_t high_water() const {
		return high_water_;
	}

private:
	bool Fill(size_t need);                  // make buf_ hold >= need bytes; false at the end
	size_t Find(const char *s, size_t from); // index of s at or after from (reading on); npos at the end
	size_t SkipMarkup(size_t at);            // past the comment/PI/CDATA/DOCTYPE starting at `at`
	size_t TagEnd(size_t at);                // past the '>' of the tag starting at `at`
	std::string TagName(size_t at);          // the name of the tag starting at `at`
	size_t ElementEnd(size_t at);            // past the end of the element whose start tag is at `at`
	void Compact();

	ByteSource src_;
	std::string buf_;
	size_t pos_ = 0;
	size_t dropped_ = 0; // bytes Compact() dropped: a BOM is only allowed at the file's start
	bool eof_ = false;
	size_t high_water_ = 0;
	bool root_open_ = false; // inside the root element that wraps the IDOCs
	bool root_seen_ = false;
	std::string root_name_;
	size_t idocs_ = 0;
	bool done_ = false;
};

// Emit IDoc-XML for the given IDocs. Segment nesting is rebuilt from hlevel (a segment
// at level L nests inside the most recent preceding segment at level L-1). Empty field
// values are omitted; the root element name is the control's IDOCTYP.
std::string EmitIdocXml(const std::vector<XmlIdoc> &idocs);

// Look up a control/segment field value by (case-insensitive) name; "" if absent.
std::string XmlFieldValue(const std::vector<XmlField> &fields, const std::string &name);

} // namespace erpl_idoc
