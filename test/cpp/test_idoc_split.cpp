// Ranges of a large file (perf plan phase 3b): PlanIdocRanges cuts at control records, and
// streaming every range from its bases gives exactly the records -- numbering included -- that
// streaming the whole file gives.
#include "catch.hpp"
#include "idoc_format.hpp"

#include <cstring>
#include <fstream>
#include <memory>
#include <string>

using namespace erpl_idoc;

namespace {

std::string Bytes(const std::string &path) {
	std::ifstream in(path, std::ios::binary);
	REQUIRE(in.good());
	return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

ByteSource Source(std::shared_ptr<std::string> data, size_t from, size_t to, size_t chunk = 4096) {
	auto pos = std::make_shared<size_t>(from);
	return [data, pos, to, chunk](char *dst, size_t n) -> size_t {
		size_t give = std::min({n, chunk, to - *pos});
		std::memcpy(dst, data->data() + *pos, give);
		*pos += give;
		return give;
	};
}

std::vector<IdocRecord> Stream(std::shared_ptr<std::string> data, size_t from, size_t to, Framing framing,
                               bool known, const IdocRange *range) {
	auto s = known ? RecordStreamer(Source(data, from, to), framing, false) : RecordStreamer::Auto(Source(data, from, to), false);
	if (range) {
		s.StartAt(range->base_document_key, range->base_record_index, range->start);
	}
	std::vector<IdocRecord> out;
	IdocRecord r;
	while (s.Next(r)) {
		out.push_back(r);
	}
	return out;
}

// n copies of the fixture's IDoc, with `extra` repeats of its last record for different sizes
std::string Image(size_t n, const std::string &sep) {
	auto recs = ParseImage(Bytes("test/fixtures/flight.idoc"), Framing::FIXED).records;
	std::string out;
	for (size_t i = 0; i < n; i++) {
		for (auto &r : recs) {
			for (size_t k = 0; k < (r.is_control ? 1 : 1 + i % 3); k++) {
				out += r.bytes + sep;
			}
		}
	}
	return out;
}

void CheckSplit(const std::string &image, Framing framing, uint64_t target) {
	auto data = std::make_shared<std::string>(image);
	auto whole = Stream(data, 0, data->size(), framing, true, nullptr);
	auto ranges = PlanIdocRanges(Source(data, 0, data->size()), data->size(), true, framing, target);
	INFO("image " << data->size() << " bytes, target " << target);
	REQUIRE(ranges.size() > 2);
	REQUIRE(ranges.front().start == 0);
	REQUIRE(ranges.back().end == data->size());
	std::vector<IdocRecord> joined;
	for (size_t i = 0; i < ranges.size(); i++) {
		if (i > 0) {
			REQUIRE(ranges[i].start == ranges[i - 1].end);              // the ranges tile the file
			REQUIRE(data->compare(ranges[i].start, 6, "EDI_DC") == 0);  // each starts at a control record
		}
		auto part = Stream(data, ranges[i].start, ranges[i].end, framing, true, &ranges[i]);
		joined.insert(joined.end(), part.begin(), part.end());
	}
	REQUIRE(joined.size() == whole.size());
	for (size_t i = 0; i < whole.size(); i++) {
		INFO("record " << i);
		REQUIRE(joined[i].document_key == whole[i].document_key);
		REQUIRE(joined[i].record_index == whole[i].record_index);
		REQUIRE(joined[i].is_control == whole[i].is_control);
		REQUIRE(joined[i].bytes == whole[i].bytes);
	}
}

} // namespace

TEST_CASE("ranges of a fixed-width file stream like the whole file", "[idoc][split]") {
	CheckSplit(Image(400, ""), Framing::FIXED, 50000);
}

TEST_CASE("ranges of LF and CRLF files stream like the whole file", "[idoc][split]") {
	CheckSplit(Image(400, "\n"), Framing::TERMINATED_LF, 40000);
	CheckSplit(Image(400, "\r\n"), Framing::TERMINATED_CRLF, 40000);
}

TEST_CASE("blank lines and records before the first control record keep their numbering", "[idoc][split]") {
	auto recs = ParseImage(Bytes("test/fixtures/flight.idoc"), Framing::FIXED).records;
	std::string img = recs[1].bytes + "\n\n" + Image(300, "\n");
	for (size_t i = 0; i < 50; i++) {
		img.insert(img.size() / 2 + i * 7, "");
	}
	CheckSplit(img, Framing::TERMINATED_LF, 30000);
}

TEST_CASE("no ranges for a small file, damage or IDoc-XML", "[idoc][split]") {
	auto small = std::make_shared<std::string>(Image(3, ""));
	REQUIRE(PlanIdocRanges(Source(small, 0, small->size()), small->size(), true, Framing::FIXED, 1 << 20).empty());
	// one byte missing mid-file: misaligned, left to the sequential reader to report
	auto img = Image(400, "");
	img.erase(img.size() / 2, 1);
	auto bad = std::make_shared<std::string>(img);
	REQUIRE(PlanIdocRanges(Source(bad, 0, bad->size()), bad->size(), true, Framing::FIXED, 50000).empty());
	auto xml = std::make_shared<std::string>("<?xml version=\"1.0\"?>" + std::string(300000, ' '));
	REQUIRE(PlanIdocRanges(Source(xml, 0, xml->size()), xml->size(), false, Framing::FIXED, 50000).empty());
}
