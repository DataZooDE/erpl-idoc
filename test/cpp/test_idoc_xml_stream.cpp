// IDoc-XML read one IDoc at a time (perf plan phase 5): IdocXmlStreamer gives exactly what the DOM
// parse (ParseIdocXml) gives, holds a bounded buffer whatever the file's size, and keeps the DOM
// parse's errors.
#include "catch.hpp"
#include "idoc_format.hpp"
#include "idoc_xml.hpp"

#include <cstring>
#include <fstream>
#include <memory>
#include <string>

using namespace erpl_idoc;

namespace {

std::string FileBytes(const std::string &path) {
	std::ifstream in(path, std::ios::binary);
	REQUIRE(in.good());
	return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// all IDocs of `xml`, streamed with reads of at most `chunk` bytes
std::vector<XmlIdoc> Stream(const std::string &xml, size_t chunk, size_t *high_water = nullptr) {
	auto data = std::make_shared<std::string>(xml);
	auto pos = std::make_shared<size_t>(0);
	IdocXmlStreamer s([data, pos, chunk](char *dst, size_t n) -> size_t {
		size_t give = std::min({n, chunk, data->size() - *pos});
		memcpy(dst, data->data() + *pos, give);
		*pos += give;
		return give;
	});
	std::vector<XmlIdoc> out;
	XmlIdoc idoc;
	while (s.Next(idoc)) {
		out.push_back(idoc);
	}
	if (high_water) {
		*high_water = s.high_water();
	}
	return out;
}

void RequireSame(const std::vector<XmlIdoc> &a, const std::vector<XmlIdoc> &b) {
	REQUIRE(a.size() == b.size());
	for (size_t i = 0; i < a.size(); i++) {
		INFO("IDoc " << i);
		REQUIRE(a[i].control.size() == b[i].control.size());
		for (size_t k = 0; k < a[i].control.size(); k++) {
			REQUIRE(a[i].control[k].name == b[i].control[k].name);
			REQUIRE(a[i].control[k].value == b[i].control[k].value);
		}
		REQUIRE(a[i].segments.size() == b[i].segments.size());
		for (size_t k = 0; k < a[i].segments.size(); k++) {
			auto &x = a[i].segments[k];
			auto &y = b[i].segments[k];
			REQUIRE(x.segnam == y.segnam);
			REQUIRE(x.hlevel == y.hlevel);
			REQUIRE(x.fields.size() == y.fields.size());
			for (size_t f = 0; f < x.fields.size(); f++) {
				REQUIRE(x.fields[f].name == y.fields[f].name);
				REQUIRE(x.fields[f].value == y.fields[f].value);
			}
		}
	}
}

// the fixture's IDOC element, `n` times, inside one root
std::string ManyIdocs(size_t n) {
	auto one = FileBytes("test/fixtures/flight.xml");
	auto start = one.find("<IDOC");
	auto end = one.find("</IDOC>") + 7;
	std::string idoc = one.substr(start, end - start);
	std::string out = "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<FLIGHTBOOKING_CREATEFROMDAT01>\n";
	for (size_t i = 0; i < n; i++) {
		out += idoc + "\n";
	}
	return out + "</FLIGHTBOOKING_CREATEFROMDAT01>\n";
}

} // namespace

TEST_CASE("streamed IDoc-XML equals the DOM parse on the fixtures", "[idoc][xml][stream]") {
	// the fixture, and IDocs with namespaced names (/BA1/... is written _-BA1_-...) as EmitIdocXml writes them
	XmlIdoc ns;
	ns.control = {{"TABNAM", "EDI_DC40"}, {"IDOCTYP", "/BA1/F4_FX_CREATE01"}, {"DOCNUM", "42"}};
	ns.segments = {{"/BA1/E1HEAD", 1, {{"/1BS/FIELD1", "a & b < c"}}}, {"/BA1/E1ITEM", 2, {{"QTY", "5"}}}};
	for (auto xml : {FileBytes("test/fixtures/flight.xml"), EmitIdocXml({ns, ns, ns})}) {
		for (size_t chunk : {1, 7, 4096, 1 << 20}) {
			INFO("chunk " << chunk);
			RequireSame(Stream(xml, chunk), ParseIdocXml(xml));
		}
	}
}

TEST_CASE("streamed IDoc-XML holds a bounded buffer on a large file", "[idoc][xml][stream]") {
	auto xml = ManyIdocs(20000); // ~30 MB
	size_t hw = 0;
	auto streamed = Stream(xml, 65536, &hw);
	REQUIRE(streamed.size() == 20000);
	RequireSame(streamed, ParseIdocXml(xml));
	INFO("high_water " << hw << " of " << xml.size());
	REQUIRE(hw < 256 * 1024);
}

TEST_CASE("prolog, comments, CDATA, processing instructions and attributes", "[idoc][xml][stream]") {
	std::string xml = "\xEF\xBB\xBF<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
	                  "<!-- exported by a partner > with a comment -->\n"
	                  "<ROOT attr=\"a > b\" other='<x>'>\n"
	                  "  <!-- before the IDoc -->\n"
	                  "  <IDOC BEGIN=\"1\">\n"
	                  "    <EDI_DC40 SEGMENT=\"1\"><DOCNUM>1</DOCNUM><ARCKEY><![CDATA[A</IDOC>B]]></ARCKEY></EDI_DC40>\n"
	                  "    <E1X SEGMENT=\"1\"><F>a &amp; b</F><!-- </IDOC> --></E1X>\n"
	                  "  </IDOC>\n"
	                  "  <IDOC BEGIN=\"1\"><EDI_DC40 SEGMENT=\"1\"><DOCNUM>2</DOCNUM></EDI_DC40><E1Y SEGMENT=\"1\"/></IDOC>\n"
	                  "</ROOT>\n<!-- trailing -->\n";
	RequireSame(Stream(xml, 3), ParseIdocXml(xml));
	auto idocs = Stream(xml, 3);
	REQUIRE(XmlFieldValue(idocs[0].control, "ARCKEY") == "A</IDOC>B");
	REQUIRE(idocs[0].segments[0].fields[0].value == "a & b");
}

TEST_CASE("an IDOC at the root is one document", "[idoc][xml][stream]") {
	std::string xml = "<IDOC BEGIN=\"1\"><EDI_DC40 SEGMENT=\"1\"><DOCNUM>7</DOCNUM></EDI_DC40></IDOC>";
	RequireSame(Stream(xml, 5), ParseIdocXml(xml));
}

TEST_CASE("streamed IDoc-XML keeps the DOM parse's errors", "[idoc][xml][stream][safety]") {
	auto msg = [](const std::string &xml) {
		try {
			Stream(xml, 16);
		} catch (std::exception &e) {
			return std::string(e.what());
		}
		return std::string("no error");
	};
	REQUIRE(msg("<R><IDOC><EDI_DC40><D>1</D></EDI_DC40></IDOC><DROPPED>x</DROPPED></R>")
	            .find("unexpected element <DROPPED> under the root") != std::string::npos);
	REQUIRE(msg("<R><IDOC><EDI_DC40><D>1</D></EDI_DC40></IDOC></R><R><IDOC><EDI_DC40><D>2</D></EDI_DC40></IDOC></R>")
	            .find("more than one root element") != std::string::npos);
	REQUIRE(msg("<R></R>").find("no <IDOC> element found") != std::string::npos);
	REQUIRE(msg("<R><IDOC></IDOC></R>").find("neither a control record nor segments") != std::string::npos);
	REQUIRE(msg("") .find("no root element") != std::string::npos);
	REQUIRE(msg("<FOO><IDOC><EDI_DC40><X>1</X></EDI_DC40>") != "no error"); // unclosed
	REQUIRE(msg("not xml at all") != "no error");
	REQUIRE(msg("<R><IDOC><EDI_DC40><X>1</Y></EDI_DC40></IDOC></R>") != "no error"); // mismatched tags
}

TEST_CASE("a byte-order mark is allowed only at the start of the file", "[idoc][xml][stream][safety]") {
	// more than the streamer's compaction threshold (64 KiB) of blanks before the root's end, then a
	// stray 0xEF right after it: compaction puts that byte at the buffer's start, and the BOM allowance once looked
	// at the buffer position, not the file's
	std::string xml = "<R><IDOC><EDI_DC40><DOCNUM>1</DOCNUM></EDI_DC40></IDOC>" + std::string(70000, ' ') +
	                  "</R>\xEF";
	std::string err = "no error";
	try {
		Stream(xml, 4096);
	} catch (std::exception &e) {
		err = e.what();
	}
	REQUIRE(err != "no error");
	// at the start it is fine
	REQUIRE(Stream("\xEF\xBB\xBF<R><IDOC><EDI_DC40><DOCNUM>1</DOCNUM></EDI_DC40></IDOC></R>", 7).size() == 1);
}
