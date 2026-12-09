#include "idoc_format.hpp"

#include <cctype>
#include <cstring>
#include <stdexcept>

namespace erpl_idoc {

// ---- Field tables (offsets/widths verified from flight.idoc, VALIDATION.md §3) ----

const std::array<FieldSpec, EDI_DC40_FIELD_COUNT> EDI_DC40_FIELDS = {{
    {"TABNAM", 0, 10},    {"MANDT", 10, 3},    {"DOCNUM", 13, 16},  {"DOCREL", 29, 4},
    {"STATUS", 33, 2},    {"DIRECT", 35, 1},   {"OUTMOD", 36, 1},   {"EXPRSS", 37, 1},
    {"TEST", 38, 1},      {"IDOCTYP", 39, 30}, {"CIMTYP", 69, 30},  {"MESTYP", 99, 30},
    {"MESCOD", 129, 3},   {"MESFCT", 132, 3},  {"STD", 135, 1},     {"STDVRS", 136, 6},
    {"STDMES", 142, 6},   {"SNDPOR", 148, 10}, {"SNDPRT", 158, 2},  {"SNDPFC", 160, 2},
    {"SNDPRN", 162, 10},  {"SNDSAD", 172, 21}, {"SNDLAD", 193, 70}, {"RCVPOR", 263, 10},
    {"RCVPRT", 273, 2},   {"RCVPFC", 275, 2},  {"RCVPRN", 277, 10}, {"RCVSAD", 287, 21},
    {"RCVLAD", 308, 70},  {"CREDAT", 378, 8},  {"CRETIM", 386, 6},  {"REFINT", 392, 14},
    {"REFGRP", 406, 14},  {"REFMES", 420, 14}, {"ARCKEY", 434, 70}, {"SERIAL", 504, 20},
}};

const std::array<FieldSpec, EDI_DD40_FIELD_COUNT> EDI_DD40_FIELDS = {{
    {"SEGNAM", 0, 30}, {"MANDT", 30, 3},  {"DOCNUM", 33, 16}, {"SEGNUM", 49, 6},
    {"PSGNUM", 55, 6}, {"HLEVEL", 61, 2}, {"SDATA", 63, SDATA_LEN},
}};

bool IsControlRecord(const std::string &record) {
	// Control records carry TABNAM = "EDI_DC40"; any "EDI_DC" prefix marks the envelope.
	return record.size() >= 6 && record.compare(0, 6, "EDI_DC") == 0;
}

// Walk a byte image as contiguous fixed-width records. A record beginning with
// "EDI_DC" is a 524-byte control record; otherwise a 1063-byte data record. Returns
// false (without partial output) if the walk does not consume the buffer exactly.
static bool TryWalkFixed(const std::string &data, std::vector<std::string> &out) {
	std::vector<std::string> records;
	size_t pos = 0;
	const size_t len = data.size();
	while (pos < len) {
		size_t block = (len - pos >= 6 && data.compare(pos, 6, "EDI_DC") == 0) ? CONTROL_RECORD_LEN
		                                                                       : DATA_RECORD_LEN;
		if (pos + block > len) {
			return false; // truncated / misaligned
		}
		records.push_back(data.substr(pos, block));
		pos += block;
	}
	out = std::move(records);
	return true;
}

Framing DetectFraming(const std::string &data) {
	if (data.size() < CONTROL_RECORD_LEN) {
		throw std::runtime_error("IDoc image too short to contain a control record (" +
		                         std::to_string(data.size()) + " < " + std::to_string(CONTROL_RECORD_LEN) + ")");
	}
	// Prefer contiguous fixed-width (the validated production layout).
	std::vector<std::string> tmp;
	if (TryWalkFixed(data, tmp)) {
		return Framing::FIXED;
	}
	// Otherwise inspect the byte right after the first 524-byte record for a terminator.
	if (data.size() > CONTROL_RECORD_LEN + 1 && data[CONTROL_RECORD_LEN] == '\r' &&
	    data[CONTROL_RECORD_LEN + 1] == '\n') {
		return Framing::TERMINATED_CRLF;
	}
	if (data.size() > CONTROL_RECORD_LEN && data[CONTROL_RECORD_LEN] == '\n') {
		return Framing::TERMINATED_LF;
	}
	throw std::runtime_error("Unable to detect IDoc framing (neither contiguous fixed-width nor LF/CRLF-terminated)");
}


// SAP's file port writes a data record only as long as its segment -- TRANSFER ... LENGTH
// SEGLEN + 63, one line each (FORM WRITE_TO_FILE of IDOCS_OUTPUT_TO_FILE; captured on A4H,
// test/fixtures/w43_1100.idoc). A line-framed data record shorter than the full width is
// therefore padded with blanks, which is what the missing tail of SDATA is. Anything longer
// than a record, a control record of another width, or a line shorter than a data record's
// header stays an error.
// A UTF-8 file of a Unicode SAP counts that width in characters (#45; w43_utf8.idoc): such a line
// is padded to 1063 characters. A line of exactly 1063 bytes is a full record already.
// Returns the line's character count after padding (Utf8MultibyteChars: npos when not multi-byte
// UTF-8), or kWidthUnknown when it did not need to measure -- so the width check below does not
// measure again (perf plan phase 4: these scans dominated reading and writing UTF-8 files).
static const size_t kWidthUnknown = std::string::npos - 1;

static size_t PadShortDataRecord(std::string &line) {
	if (IsControlRecord(line) || line.size() == DATA_RECORD_LEN) {
		return kWidthUnknown;
	}
	auto multibyte = Utf8MultibyteChars(line);
	auto width = multibyte == std::string::npos ? line.size() : multibyte;
	if (width < DATA_RECORD_LEN && width >= DATA_HEADER_LEN) {
		line.append(DATA_RECORD_LEN - width, ' ');
		if (multibyte != std::string::npos) {
			multibyte += DATA_RECORD_LEN - width;
		}
	}
	return multibyte;
}

// A line-framed record has its full width in bytes or, in multi-byte UTF-8, in characters.
static bool HasRecordWidth(const std::string &line, size_t expected, size_t multibyte = kWidthUnknown) {
	if (line.size() == expected) {
		return true;
	}
	if (multibyte == kWidthUnknown) {
		multibyte = Utf8MultibyteChars(line);
	}
	return multibyte != std::string::npos && multibyte == expected;
}

std::vector<std::string> SplitRecords(const std::string &data, Framing framing) {
	if (framing == Framing::FIXED) {
		std::vector<std::string> out;
		if (!TryWalkFixed(data, out)) {
			throw std::runtime_error("IDoc image is not aligned to fixed-width records (truncated or wrong framing)");
		}
		return out;
	}

	// Terminated framing: split on '\n', stripping a trailing '\r' for CRLF.
	std::vector<std::string> out;
	size_t pos = 0;
	const size_t len = data.size();
	while (pos < len) {
		size_t nl = data.find('\n', pos);
		if (nl == std::string::npos) {
			// trailing chunk without a terminator
			std::string tail = data.substr(pos);
			if (!tail.empty()) {
				out.push_back(std::move(tail));
			}
			break;
		}
		std::string line = data.substr(pos, nl - pos);
		if (framing == Framing::TERMINATED_CRLF && !line.empty() && line.back() == '\r') {
			line.pop_back();
		}
		const size_t line_width = PadShortDataRecord(line);
		// Validate record geometry so malformed terminated records fail early with a
		// clear error rather than surfacing as bad rows downstream.
		size_t expected = IsControlRecord(line) ? CONTROL_RECORD_LEN : DATA_RECORD_LEN;
		if (!HasRecordWidth(line, expected, line_width)) {
			throw std::runtime_error("malformed terminated IDoc record #" + std::to_string(out.size()) +
			                         ": got " + std::to_string(line.size()) + " bytes, expected " +
			                         std::to_string(expected));
		}
		out.push_back(std::move(line));
		pos = nl + 1;
	}
	return out;
}

std::string JoinRecords(const std::vector<std::string> &records, Framing framing) {
	std::string out;
	const char *term = (framing == Framing::TERMINATED_CRLF) ? "\r\n"
	                   : (framing == Framing::TERMINATED_LF)  ? "\n"
	                                                          : "";
	for (const auto &rec : records) {
		out += rec;
		out += term;
	}
	return out;
}

size_t Utf8MultibyteChars(const std::string &s) {
	size_t chars = 0;
	bool multibyte = false;
	const auto *p = reinterpret_cast<const unsigned char *>(s.data());
	const size_t n = s.size();
	for (size_t i = 0; i < n; chars++) {
		unsigned char c = p[i];
		size_t len;
		uint32_t cp;
		if (c < 0x80) {
			i++;
			continue;
		} else if ((c & 0xE0) == 0xC0) {
			len = 2, cp = c & 0x1F;
		} else if ((c & 0xF0) == 0xE0) {
			len = 3, cp = c & 0x0F;
		} else if ((c & 0xF8) == 0xF0) {
			len = 4, cp = c & 0x07;
		} else {
			return std::string::npos;
		}
		if (len > n - i) {
			return std::string::npos;
		}
		for (size_t k = 1; k < len; k++) {
			if ((p[i + k] & 0xC0) != 0x80) {
				return std::string::npos;
			}
			cp = (cp << 6) | (p[i + k] & 0x3F);
		}
		// overlong forms, surrogates and code points past U+10FFFF are not UTF-8
		static const uint32_t min_cp[5] = {0, 0, 0x80, 0x800, 0x10000};
		if (cp < min_cp[len] || (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) {
			return std::string::npos;
		}
		multibyte = true;
		i += len;
	}
	return multibyte ? chars : std::string::npos;
}

bool IsCharWidth(const std::string &s, size_t nominal) {
	return s.size() != nominal && Utf8MultibyteChars(s) != std::string::npos;
}

size_t TextWidth(const std::string &s) {
	auto chars = Utf8MultibyteChars(s);
	return chars == std::string::npos ? s.size() : chars;
}

// The byte position of character `chars` of valid UTF-8 text (its end if it is shorter).
static size_t Utf8BytePos(const std::string &s, size_t from, size_t chars) {
	size_t i = from;
	while (i < s.size() && chars > 0) {
		i++;
		while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) {
			i++;
		}
		chars--;
	}
	return i;
}

std::string SliceField(const std::string &s, size_t nominal, size_t offset, size_t length) {
	if (!IsCharWidth(s, nominal)) {
		return offset >= s.size() ? std::string() : s.substr(offset, length);
	}
	size_t start = Utf8BytePos(s, 0, offset);
	return s.substr(start, Utf8BytePos(s, start, length) - start);
}

std::string FitWidthKnown(const std::string &s, size_t width, size_t chars) {
	if (chars == std::string::npos) {
		std::string out = s.substr(0, width);
		out.resize(width, ' ');
		return out;
	}
	if (chars >= width) {
		return s.substr(0, Utf8BytePos(s, 0, width));
	}
	return s + std::string(width - chars, ' ');
}

std::string FitWidth(const std::string &s, size_t width) {
	auto chars = Utf8MultibyteChars(s);
	if (chars == std::string::npos) {
		std::string out = s.substr(0, width);
		out.resize(width, ' ');
		return out;
	}
	if (chars >= width) {
		return s.substr(0, Utf8BytePos(s, 0, width));
	}
	return s + std::string(width - chars, ' ');
}

size_t NominalRecordLen(const std::string &record) {
	return IsControlRecord(record) ? CONTROL_RECORD_LEN : DATA_RECORD_LEN;
}

std::string GetFieldRaw(const std::string &record, const FieldSpec &spec) {
	if (IsCharWidth(record, NominalRecordLen(record))) {
		auto width = TextWidth(record);
		if (spec.offset > width || spec.length > width - spec.offset) {
			throw std::runtime_error(std::string("field '") + spec.name + "' at offset " +
			                         std::to_string(spec.offset) + " length " + std::to_string(spec.length) +
			                         " exceeds record width " + std::to_string(width) + " characters");
		}
		return SliceField(record, NominalRecordLen(record), spec.offset, spec.length);
	}
	// Overflow-safe: never form offset+length (which can wrap for adversarial specs).
	if (spec.offset > record.size() || spec.length > record.size() - spec.offset) {
		throw std::runtime_error(std::string("field '") + spec.name + "' at offset " +
		                         std::to_string(spec.offset) + " length " + std::to_string(spec.length) +
		                         " exceeds record size " + std::to_string(record.size()));
	}
	return record.substr(spec.offset, spec.length);
}

std::string GetFieldRaw(const std::string &record, const std::array<FieldSpec, EDI_DC40_FIELD_COUNT> &fields,
                        const char *name) {
	for (const auto &f : fields) {
		if (std::strcmp(f.name, name) == 0) {
			return GetFieldRaw(record, f);
		}
	}
	throw std::runtime_error(std::string("unknown field '") + name + "'");
}

void SetFieldRaw(std::string &record, const FieldSpec &spec, const std::string &value) {
	// Guard against overflow when growing the record to the field's end.
	if (spec.length > record.max_size() - spec.offset) {
		throw std::runtime_error(std::string("field '") + spec.name + "' offset/length too large");
	}
	if (record.size() < spec.offset + spec.length) {
		record.resize(spec.offset + spec.length, ' ');
	}
	for (size_t i = 0; i < spec.length; i++) {
		record[spec.offset + i] = (i < value.size()) ? value[i] : ' ';
	}
}

ParsedIdoc ParseImage(const std::string &data, Framing framing) {
	ParsedIdoc result;
	result.framing = framing;
	auto records = SplitRecords(data, framing);
	int64_t document_key = 0;
	int64_t idx = 0;
	for (auto &rec : records) {
		bool is_control = IsControlRecord(rec);
		if (is_control) {
			document_key++;
		}
		result.records.push_back(IdocRecord{document_key, idx, is_control, std::move(rec)});
		idx++;
	}
	return result;
}

ParsedIdoc ParseImageAuto(const std::string &data) {
	return ParseImage(data, DetectFraming(data));
}

std::vector<std::string> SplitRecordsLenient(const std::string &data) {
	std::vector<std::string> out;
	size_t pos = 0;
	const size_t len = data.size();
	while (pos < len) {
		size_t block = (len - pos >= 6 && data.compare(pos, 6, "EDI_DC") == 0) ? CONTROL_RECORD_LEN
		                                                                       : DATA_RECORD_LEN;
		if (pos + block > len) {
			break; // drop the trailing partial record
		}
		out.push_back(data.substr(pos, block));
		pos += block;
	}
	return out;
}

ParsedIdoc ParseImageLenient(const std::string &data) {
	ParsedIdoc result;
	result.framing = Framing::FIXED;
	auto records = SplitRecordsLenient(data);
	int64_t document_key = 0;
	int64_t idx = 0;
	for (auto &rec : records) {
		bool is_control = IsControlRecord(rec);
		if (is_control) {
			document_key++;
		}
		result.records.push_back(IdocRecord{document_key, idx, is_control, std::move(rec)});
		idx++;
	}
	return result;
}

// ---- Streaming reader -------------------------------------------------------

Framing DetectFramingPrefix(const char *data, size_t size) {
	if (size < CONTROL_RECORD_LEN) {
		throw std::runtime_error("IDoc image too short to detect framing (" + std::to_string(size) + " < " +
		                         std::to_string(CONTROL_RECORD_LEN) + ")");
	}
	if (size > CONTROL_RECORD_LEN + 1 && data[CONTROL_RECORD_LEN] == '\r' && data[CONTROL_RECORD_LEN + 1] == '\n') {
		return Framing::TERMINATED_CRLF;
	}
	if (size > CONTROL_RECORD_LEN && data[CONTROL_RECORD_LEN] == '\n') {
		return Framing::TERMINATED_LF;
	}
	return Framing::FIXED;
}

RecordStreamer::RecordStreamer(ByteSource src, Framing framing, bool framing_known, bool lenient)
    : src_(std::move(src)), framing_(framing), framing_known_(framing_known), lenient_(lenient) {
}

RecordStreamer::RecordStreamer(ByteSource src, Framing framing, bool lenient)
    : RecordStreamer(std::move(src), framing, /*framing_known=*/true, lenient) {
}

RecordStreamer RecordStreamer::Auto(ByteSource src, bool lenient) {
	return RecordStreamer(std::move(src), Framing::FIXED, /*framing_known=*/false, lenient);
}

bool RecordStreamer::Fill(size_t need) {
	char tmp[8192];
	while (buf_.size() < need && !eof_) {
		size_t n = src_(tmp, sizeof(tmp));
		if (n == 0) {
			eof_ = true;
			break;
		}
		buf_.append(tmp, n);
		if (buf_.size() > high_water_) {
			high_water_ = buf_.size();
		}
	}
	return buf_.size() >= need;
}

bool RecordStreamer::Emit(std::string rec, IdocRecord &out) {
	bool is_control = IsControlRecord(rec);
	if (is_control) {
		document_key_++;
	}
	out = IdocRecord{document_key_, record_index_++, is_control, std::move(rec)};
	return true;
}

// A data record in a fixed-width file: a segment name (letters, digits, '_', '/', then blanks) and
// numeric SEGNUM / HLEVEL. Anything else means the file is misaligned: a byte missing or extra
// before this record, so every later record would be read shifted (#66).
static bool PlausibleDataRecord(const std::string &rec) {
	size_t i = 0;
	while (i < 30 && (std::isalnum(static_cast<unsigned char>(rec[i])) || rec[i] == '_' || rec[i] == '/')) {
		i++;
	}
	if (i == 0) {
		return false;
	}
	for (; i < 30; i++) {
		if (rec[i] != ' ') {
			return false;
		}
	}
	auto numeric = [&](size_t from, size_t n) {
		for (size_t k = from; k < from + n; k++) {
			if (!std::isdigit(static_cast<unsigned char>(rec[k])) && rec[k] != ' ') {
				return false;
			}
		}
		return true;
	};
	return numeric(49, 6) && numeric(55, 6) && numeric(61, 2); // SEGNUM, PSGNUM, HLEVEL
}

static std::string NotAligned(int64_t record, size_t offset) {
	return "the file ends inside record #" + std::to_string(record) + " (byte " + std::to_string(offset) +
	       "): it is truncated, or a byte is missing or extra before it (a byte order mark, CR line ends, blanks "
	       "trimmed by an editor), or it has another framing";
}

std::vector<IdocRange> PlanIdocRanges(ByteSource src, uint64_t size, bool framing_known, Framing framing,
                                      uint64_t target) {
	std::vector<IdocRange> ranges;
	if (target == 0 || size < 2 * target) {
		return ranges;
	}
	// a sliding window over the file: `buf` holds bytes [base, base + buf.size())
	std::string buf;
	uint64_t base = 0;
	bool eof = false;
	auto fill = [&](uint64_t upto) { // make bytes up to `upto` (absolute, exclusive) available
		char tmp[1 << 16];
		while (base + buf.size() < upto && !eof) {
			size_t n = src(tmp, sizeof(tmp));
			if (n == 0) {
				eof = true;
				break;
			}
			buf.append(tmp, n);
		}
		return base + buf.size() >= upto;
	};
	auto drop_before = [&](uint64_t pos) { // forget bytes before `pos`
		if (pos > base + (1 << 20)) {
			buf.erase(0, pos - base);
			base = pos;
		}
	};
	auto at = [&](uint64_t pos) -> const char * { return buf.data() + (pos - base); };

	uint64_t pos = 0;
	if (fill(3) && buf.compare(0, 3, "\xEF\xBB\xBF") == 0) {
		pos = 3;
	}
	if (!fill(pos + CONTROL_RECORD_LEN + 2)) {
		return ranges;
	}
	if (*at(pos) == '<') {
		return ranges; // IDoc-XML is read whole
	}
	if (!framing_known) {
		framing = DetectFramingPrefix(at(pos), base + buf.size() - pos);
	}
	int64_t records = 0, controls = 0;
	uint64_t range_start = 0, next_cut = target;
	int64_t range_doc = 0, range_rec = 0;
	while (true) {
		uint64_t rec_start = pos, rec_end;
		bool control;
		if (framing == Framing::FIXED) {
			if (!fill(pos + 6)) {
				if (base + buf.size() == pos) {
					break; // clean end
				}
				return {}; // truncated
			}
			control = memcmp(at(pos), "EDI_DC", 6) == 0;
			uint64_t len = control ? CONTROL_RECORD_LEN : DATA_RECORD_LEN;
			if (!fill(pos + len)) {
				return {};
			}
			if (!control && !PlausibleDataRecord(std::string(at(pos), DATA_HEADER_LEN))) {
				return {}; // misaligned: the sequential reader reports where
			}
			rec_end = pos + len;
		} else {
			// one line; blank lines are skipped, as the streamer does
			fill(pos + 1);
			if (base + buf.size() <= pos) {
				break;
			}
			const char *nl = nullptr;
			while (true) {
				nl = static_cast<const char *>(memchr(at(pos), '\n', base + buf.size() - pos));
				if (nl || eof) {
					break;
				}
				if (base + buf.size() - pos > DATA_RECORD_LEN * 4 + 2) {
					return {}; // a line far longer than any record: leave it to the reader
				}
				fill(base + buf.size() + (1 << 16));
			}
			uint64_t line_end = nl ? base + (nl - buf.data()) : base + buf.size();
			rec_end = nl ? line_end + 1 : line_end;
			uint64_t len = line_end - pos;
			if (len > 0 && framing == Framing::TERMINATED_CRLF && *at(line_end - 1) == '\r') {
				len--;
			}
			if (len == 0) {
				pos = rec_end;
				drop_before(pos);
				continue;
			}
			control = len >= 6 && memcmp(at(pos), "EDI_DC", 6) == 0;
		}
		if (control && rec_start >= next_cut && rec_start > range_start) {
			ranges.push_back({range_start, rec_start, range_doc, range_rec});
			range_start = rec_start;
			range_doc = controls;
			range_rec = records;
			while (next_cut <= rec_start) {
				next_cut += target;
			}
		}
		records++;
		controls += control;
		pos = rec_end;
		drop_before(pos);
	}
	if (ranges.empty()) {
		return ranges;
	}
	ranges.push_back({range_start, pos, range_doc, range_rec});
	return ranges;
}

bool RecordStreamer::Next(IdocRecord &out) {
	if (!bom_checked_) {
		bom_checked_ = true;
		Fill(3);
		if (buf_.compare(0, 3, "\xEF\xBB\xBF") == 0) {
			buf_.erase(0, 3);
			offset_ += 3;
		}
	}
	if (!framing_known_) {
		Fill(CONTROL_RECORD_LEN + 2);
		if (buf_.empty()) {
			return false;
		}
		framing_ = DetectFramingPrefix(buf_.data(), buf_.size());
		framing_known_ = true;
	}

	if (framing_ == Framing::FIXED) {
		if (!Fill(6)) {
			if (buf_.empty()) {
				return false; // clean end of stream
			}
			if (lenient_) {
				buf_.clear();
				return false;
			}
			throw std::runtime_error(NotAligned(record_index_, offset_));
		}
		size_t block = (buf_.compare(0, 6, "EDI_DC") == 0) ? CONTROL_RECORD_LEN : DATA_RECORD_LEN;
		if (!Fill(block)) {
			if (lenient_) {
				buf_.clear();
				return false; // drop the trailing partial record
			}
			throw std::runtime_error(NotAligned(record_index_, offset_));
		}
		if (block == DATA_RECORD_LEN && !PlausibleDataRecord(buf_)) {
			if (lenient_) {
				buf_.clear();
				eof_ = true;
				return false; // stop at the damage: everything after it would be read shifted
			}
			throw std::runtime_error("record #" + std::to_string(record_index_) + " (byte " + std::to_string(offset_) +
			                         ") is neither a control record (EDI_DC40) nor a data record: the file is "
			                         "misaligned, a byte is missing or extra before it");
		}
		std::string rec = buf_.substr(0, block);
		buf_.erase(0, block);
		offset_ += block;
		return Emit(std::move(rec), out);
	}

	// TERMINATED_LF / TERMINATED_CRLF: read until the next '\n', bounded by one record -- 1063
	// characters, up to four bytes each in UTF-8 (#45), as the range planner bounds it. Blank lines
	// are skipped (#66).
	for (;;) {
	size_t nl;
	while ((nl = buf_.find('\n')) == std::string::npos) {
		if (buf_.size() > DATA_RECORD_LEN * 4 + 2) {
			if (lenient_) {
				buf_.clear();
				return false;
			}
			throw std::runtime_error("terminated IDoc record exceeds maximum length without a terminator");
		}
		size_t before = buf_.size();
		Fill(before + 4096);
		if (buf_.size() == before) {
			break; // EOF reached with no further data
		}
	}
	if (nl == std::string::npos) {
		if (buf_.empty()) {
			return false;
		}
		// trailing record without a terminator (last line)
		std::string line = std::move(buf_);
		buf_.clear();
		if (framing_ == Framing::TERMINATED_CRLF && !line.empty() && line.back() == '\r') {
			line.pop_back();
		}
		if (line.empty()) {
			return false;
		}
		const size_t line_width = PadShortDataRecord(line);
		if (!lenient_) {
			size_t expected = IsControlRecord(line) ? CONTROL_RECORD_LEN : DATA_RECORD_LEN;
			if (!HasRecordWidth(line, expected, line_width)) {
				throw std::runtime_error("malformed terminated IDoc record: got " + std::to_string(line.size()) +
				                         " bytes, expected " + std::to_string(expected));
			}
		}
		return Emit(std::move(line), out);
	}
	std::string line = buf_.substr(0, nl);
	buf_.erase(0, nl + 1);
	offset_ += nl + 1;
	if (framing_ == Framing::TERMINATED_CRLF && !line.empty() && line.back() == '\r') {
		line.pop_back();
	}
	if (line.empty()) {
		continue;
	}
	const size_t line_width = PadShortDataRecord(line);
	if (!lenient_) {
		size_t expected = IsControlRecord(line) ? CONTROL_RECORD_LEN : DATA_RECORD_LEN;
		if (!HasRecordWidth(line, expected, line_width)) {
			throw std::runtime_error("malformed terminated IDoc record #" + std::to_string(record_index_) + " (byte " +
			                         std::to_string(offset_ - nl - 1) + "): got " + std::to_string(line.size()) +
			                         " bytes, expected " + std::to_string(expected));
		}
	}
	return Emit(std::move(line), out);
	}
}

namespace {

// Code points of 0x80-0x9F in Windows-1252. The five undefined bytes (81 8D 8F 90 9D) map to
// the C1 control of the same value, as latin-1 (and browsers) do.
const unsigned CP1252_HIGH[32] = {0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
                                  0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
                                  0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
                                  0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178};

void AppendUtf8(std::string &out, unsigned cp) {
	if (cp < 0x80) {
		out += static_cast<char>(cp);
	} else if (cp < 0x800) {
		out += static_cast<char>(0xC0 | (cp >> 6));
		out += static_cast<char>(0x80 | (cp & 0x3F));
	} else {
		out += static_cast<char>(0xE0 | (cp >> 12));
		out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
		out += static_cast<char>(0x80 | (cp & 0x3F));
	}
}

// Strict UTF-8 check: no overlong forms, no surrogates, nothing above U+10FFFF.
bool IsValidUtf8(const std::string &s) {
	size_t i = 0, n = s.size();
	while (i < n) {
		unsigned char c = static_cast<unsigned char>(s[i]);
		size_t len;
		unsigned cp;
		if (c < 0x80) {
			i++;
			continue;
		} else if (c >= 0xC2 && c <= 0xDF) {
			len = 2;
			cp = c & 0x1F;
		} else if (c >= 0xE0 && c <= 0xEF) {
			len = 3;
			cp = c & 0x0F;
		} else if (c >= 0xF0 && c <= 0xF4) {
			len = 4;
			cp = c & 0x07;
		} else {
			return false;
		}
		if (i + len > n) {
			return false;
		}
		for (size_t k = 1; k < len; k++) {
			unsigned char cc = static_cast<unsigned char>(s[i + k]);
			if ((cc & 0xC0) != 0x80) {
				return false;
			}
			cp = (cp << 6) | (cc & 0x3F);
		}
		if ((len == 3 && cp < 0x800) || (len == 4 && (cp < 0x10000 || cp > 0x10FFFF)) ||
		    (cp >= 0xD800 && cp <= 0xDFFF)) {
			return false;
		}
		i += len;
	}
	return true;
}

} // namespace

TextEncoding ResolveEncoding(const std::string &encoding) {
	std::string lower;
	for (char c : encoding) {
		lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}
	if (lower == "utf-8" || lower == "utf8") {
		return TextEncoding::UTF8;
	}
	if (lower == "ascii" || lower == "us-ascii") {
		return TextEncoding::ASCII;
	}
	if (lower == "latin-1" || lower == "latin1" || lower == "iso-8859-1" || lower == "iso8859-1") {
		return TextEncoding::LATIN1;
	}
	if (lower == "cp1252" || lower == "windows-1252") {
		return TextEncoding::CP1252;
	}
	throw std::runtime_error("unsupported encoding '" + encoding +
	                         "' (supported: utf-8, ascii, latin-1 (iso-8859-1), cp1252 (windows-1252))");
}

void ValidateEncoding(const std::string &encoding) {
	ResolveEncoding(encoding);
}

bool IsWellFormedUtf8(const std::string &s) {
	return IsValidUtf8(s);
}

std::string DecodeText(const std::string &raw, TextEncoding e) {
	// Fast path: all-ASCII text is identical in every supported encoding (the common case).
	bool high = false;
	for (unsigned char c : raw) {
		if (c >= 0x80) {
			high = true;
			break;
		}
	}
	if (!high) {
		return raw;
	}
	if (e == TextEncoding::ASCII) {
		throw std::runtime_error("IDoc text is not ASCII; pass encoding := 'utf-8', 'latin-1' or 'cp1252'");
	}
	if (e == TextEncoding::UTF8) {
		if (!IsValidUtf8(raw)) {
			throw std::runtime_error("IDoc text is not valid UTF-8; if the file is single-byte (e.g. written by "
			                         "SAP in a non-Unicode code page), pass encoding := 'latin-1' or 'cp1252'");
		}
		return raw;
	}
	std::string out;
	out.reserve(raw.size() * 2);
	for (unsigned char c : raw) {
		if (e == TextEncoding::CP1252 && c >= 0x80 && c <= 0x9F) {
			AppendUtf8(out, CP1252_HIGH[c - 0x80]);
		} else {
			AppendUtf8(out, c);
		}
	}
	return out;
}

std::string DecodeText(const std::string &raw, const std::string &encoding) {
	return DecodeText(raw, ResolveEncoding(encoding));
}

std::string RTrim(const std::string &s) {
	size_t end = s.size();
	while (end > 0 && s[end - 1] == ' ') {
		end--;
	}
	return s.substr(0, end);
}

const char *FramingName(Framing framing) {
	switch (framing) {
	case Framing::FIXED:
		return "fixed";
	case Framing::TERMINATED_LF:
		return "lf";
	case Framing::TERMINATED_CRLF:
		return "crlf";
	}
	return "fixed";
}

std::string ZeroPad(int64_t value, size_t width) {
	if (value < 0) {
		value = 0;
	}
	std::string digits = std::to_string(value);
	if (digits.size() >= width) {
		return digits.substr(digits.size() - width); // keep low-order digits
	}
	return std::string(width - digits.size(), '0') + digits;
}

std::string EncodeSdata(const std::vector<int64_t> &offsets, const std::vector<int64_t> &lengths,
                        const std::vector<std::string> &values) {
	if (offsets.size() != lengths.size() || offsets.size() != values.size()) {
		throw std::runtime_error("EncodeSdata: offsets/lengths/values length mismatch");
	}
	// One slot per character position: a value is placed by character (#45), so a two-byte UTF-8
	// 'ü' takes one position, as in a Unicode SAP. A value that is not UTF-8 (latin-1 bytes) is
	// placed byte by byte. Slots hold up to 4 bytes each, so nothing is allocated per position
	// (perf plan phase 4: a vector of 1000 strings per segment dominated encoding).
	// All-ASCII values (the usual case): fields are copied straight into a blank SDATA.
	bool ascii = true;
	for (size_t i = 0; ascii && i < values.size(); i++) {
		for (unsigned char c : values[i]) {
			if (c >= 0x80) {
				ascii = false;
				break;
			}
		}
	}
	if (ascii) {
		std::string sdata(SDATA_LEN, ' ');
		for (size_t i = 0; i < offsets.size(); i++) {
			if (offsets[i] < 0 || lengths[i] < 0 || offsets[i] > static_cast<int64_t>(SDATA_LEN) ||
			    lengths[i] > static_cast<int64_t>(SDATA_LEN) - offsets[i]) {
				throw std::runtime_error("EncodeSdata: field at offset " + std::to_string(offsets[i]) +
				                         " length " + std::to_string(lengths[i]) + " exceeds SDATA bounds");
			}
			auto n = std::min<size_t>(values[i].size(), static_cast<size_t>(lengths[i]));
			memcpy(&sdata[static_cast<size_t>(offsets[i])], values[i].data(), n);
			// a shorter value leaves the field's rest blank; a field written twice is overwritten
			if (n < static_cast<size_t>(lengths[i])) {
				memset(&sdata[static_cast<size_t>(offsets[i]) + n], ' ', static_cast<size_t>(lengths[i]) - n);
			}
		}
		return sdata;
	}
	struct Slot {
		char b[4];
		uint8_t n;
	};
	Slot slots[SDATA_LEN];
	bool wide = false;
	for (size_t i = 0; i < SDATA_LEN; i++) {
		slots[i].b[0] = ' ';
		slots[i].n = 1;
	}
	for (size_t i = 0; i < offsets.size(); i++) {
		// Overflow-safe bounds test (never form offset+length on int64 inputs).
		if (offsets[i] < 0 || lengths[i] < 0 || offsets[i] > static_cast<int64_t>(SDATA_LEN) ||
		    lengths[i] > static_cast<int64_t>(SDATA_LEN) - offsets[i]) {
			throw std::runtime_error("EncodeSdata: field at offset " + std::to_string(offsets[i]) +
			                         " length " + std::to_string(lengths[i]) + " exceeds SDATA bounds");
		}
		const auto &v = values[i];
		const bool utf8 = Utf8MultibyteChars(v) != std::string::npos;
		size_t pos = 0;
		for (size_t k = 0; k < static_cast<size_t>(lengths[i]); k++) {
			auto &slot = slots[static_cast<size_t>(offsets[i]) + k];
			if (pos < v.size()) {
				size_t next = utf8 ? Utf8BytePos(v, pos, 1) : pos + 1;
				size_t n = std::min<size_t>(next - pos, 4);
				memcpy(slot.b, v.data() + pos, n);
				slot.n = static_cast<uint8_t>(n);
				wide |= n > 1;
				pos = next;
			} else {
				slot.b[0] = ' ';
				slot.n = 1;
			}
		}
	}
	size_t total = 0;
	for (size_t i = 0; i < SDATA_LEN; i++) {
		total += slots[i].n;
	}
	std::string sdata(total, ' ');
	char *w = &sdata[0];
	for (size_t i = 0; i < SDATA_LEN; i++) {
		memcpy(w, slots[i].b, slots[i].n);
		w += slots[i].n;
	}
	(void)wide;
	return sdata;
}

std::string EncodeDataRecord(const std::string &segnam, const std::string &mandt, int64_t docnum, int64_t segnum,
                             int64_t psgnum, int64_t hlevel, const std::string &sdata) {
	std::string rec(DATA_RECORD_LEN, ' ');
	SetFieldRaw(rec, EDI_DD40_FIELDS[0], segnam);                 // SEGNAM(30)
	SetFieldRaw(rec, EDI_DD40_FIELDS[1], mandt);                  // MANDT(3)
	SetFieldRaw(rec, EDI_DD40_FIELDS[2], ZeroPad(docnum, 16));    // DOCNUM(16)
	SetFieldRaw(rec, EDI_DD40_FIELDS[3], ZeroPad(segnum, 6));     // SEGNUM(6)
	SetFieldRaw(rec, EDI_DD40_FIELDS[4], ZeroPad(psgnum, 6));     // PSGNUM(6)
	SetFieldRaw(rec, EDI_DD40_FIELDS[5], ZeroPad(hlevel, 2));     // HLEVEL(2)
	// SDATA(1000), in characters when it holds multi-byte UTF-8 (#45)
	rec.resize(DATA_HEADER_LEN);
	rec += FitWidth(sdata, SDATA_LEN);
	return rec;
}

std::string EncodeControl(const std::vector<std::string> &values) {
	std::string rec(CONTROL_RECORD_LEN, ' ');
	for (size_t i = 0; i < EDI_DC40_FIELDS.size() && i < values.size(); i++) {
		SetFieldRaw(rec, EDI_DC40_FIELDS[i], values[i]);
	}
	return rec;
}

Framing FramingFromString(const std::string &s) {
	std::string lower;
	for (char c : s) {
		lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}
	if (lower == "fixed" || lower == "contiguous") {
		return Framing::FIXED;
	}
	if (lower == "lf" || lower == "newline" || lower == "terminated_lf") {
		return Framing::TERMINATED_LF;
	}
	if (lower == "crlf" || lower == "terminated_crlf") {
		return Framing::TERMINATED_CRLF;
	}
	throw std::runtime_error("unknown framing '" + s + "' (expected 'fixed', 'lf' or 'crlf')");
}

} // namespace erpl_idoc
