#pragma once

// Pure, offline IDoc flat-file format core.
//
// This header intentionally has NO DuckDB and NO SAP/RFC dependencies — it models
// the byte layout of SAP IDoc flat files (control record EDI_DC40, data record
// EDI_DD40), record framing, fixed-width field slicing/emitting, and derived-field
// math. It is unit-testable in isolation (Catch2, test/cpp) and is the byte-exact
// round-trip anchor (SPEC NFR-1 / B9).

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace erpl_idoc {

// ---- Record geometry (verified from the flight.idoc fixture, VALIDATION.md §3) ----
constexpr size_t CONTROL_RECORD_LEN = 524;  // EDI_DC40
constexpr size_t DATA_RECORD_LEN = 1063;    // EDI_DD40 = 63-byte header + 1000-byte SDATA
constexpr size_t DATA_HEADER_LEN = 63;
constexpr size_t SDATA_LEN = 1000;

// A fixed-width field within a record.
struct FieldSpec {
	const char *name;
	size_t offset;
	size_t length;
};

// EDI_DC40 control record: 36 fields, total 524 bytes.
constexpr size_t EDI_DC40_FIELD_COUNT = 36;
extern const std::array<FieldSpec, EDI_DC40_FIELD_COUNT> EDI_DC40_FIELDS;

// EDI_DD40 data record header: 7 fields (last is the 1000-byte SDATA), total 1063 bytes.
constexpr size_t EDI_DD40_FIELD_COUNT = 7;
extern const std::array<FieldSpec, EDI_DD40_FIELD_COUNT> EDI_DD40_FIELDS;

// Framing variants (SPEC B8 / FR-R4).
enum class Framing {
	FIXED,           // contiguous fixed-width records, no separators (as validated)
	TERMINATED_LF,   // each record followed by '\n'
	TERMINATED_CRLF, // each record followed by "\r\n"
};

// True if a record's bytes are a control record (TABNAM begins with "EDI_DC").
bool IsControlRecord(const std::string &record);

// Detect framing of a whole IDoc file image. Throws std::runtime_error if the bytes
// match no known framing (used by auto-detect; callers may override).
Framing DetectFraming(const std::string &data);

// Split a file image into raw record byte-strings (terminators stripped), using the
// given framing. For FIXED, record boundaries are walked by record type: a record
// starting with "EDI_DC" is 524 bytes, otherwise 1063. Throws on misalignment /
// truncation (bounds-checked; safe on untrusted input — NFR-7).
std::vector<std::string> SplitRecords(const std::string &data, Framing framing);

// Re-join raw records into a file image with the given framing (inverse of Split).
std::string JoinRecords(const std::vector<std::string> &records, Framing framing);

// ---- Widths: bytes or characters (#45) ------------------------------------------
// SAP counts widths in characters. In a single-byte code page that is the byte count; a
// Unicode SAP writing UTF-8 (its file port in text mode, SDATA handed over by RFC) puts a
// two-byte 'ü' into one character of a field. A record is held as its file's bytes, so it is
// read in characters exactly when it is valid UTF-8 with a multi-byte character and its byte
// length is not the nominal width; a record exactly as many bytes wide as nominal is in byte
// widths (the fixed-width files erpl_idoc has always written), whatever it contains.

// The number of characters of valid UTF-8 text holding a multi-byte character; npos for
// anything else (ASCII, or bytes that are not UTF-8, such as latin-1).
size_t Utf8MultibyteChars(const std::string &s);
// Well-formed UTF-8: what DecodeText accepts for encoding utf-8.
bool IsWellFormedUtf8(const std::string &s);

// True if `s` is measured in characters rather than bytes, given its nominal width.
bool IsCharWidth(const std::string &s, size_t nominal);

// The width of `s` in the units it is measured in: characters for multi-byte UTF-8, else bytes.
size_t TextWidth(const std::string &s);

// `length` units at `offset`, in the units `s` is measured in (see IsCharWidth); clamped to
// the end of `s`, like std::string::substr.
std::string SliceField(const std::string &s, size_t nominal, size_t offset, size_t length);

// Pads `s` with blanks, or cuts it, to `width` units (characters for multi-byte UTF-8).
// FitWidth with the string already measured: `chars` is Utf8MultibyteChars(s).
std::string FitWidthKnown(const std::string &s, size_t width, size_t chars);
std::string FitWidth(const std::string &s, size_t width);

// The nominal width of a record: 524 for a control record, else 1063.
size_t NominalRecordLen(const std::string &record);

// Raw fixed-width field slice — exact bytes, no trimming (preserves trailing spaces
// so generic round-trip is the identity). Bounds-checked. Offsets count characters in a
// record measured in characters (IsCharWidth against NominalRecordLen).
std::string GetFieldRaw(const std::string &record, const FieldSpec &spec);

// Convenience: raw field by name over a field table. Throws if name not found.
std::string GetFieldRaw(const std::string &record, const std::array<FieldSpec, EDI_DC40_FIELD_COUNT> &fields,
                        const char *name);

// Write a value into a fixed-width field: right-pad with spaces, or truncate to the
// field length. Grows `record` to the field's end if needed.
void SetFieldRaw(std::string &record, const FieldSpec &spec, const std::string &value);

// A physical record with document grouping metadata (FR-R5: multiple IDocs per file).
struct IdocRecord {
	int64_t document_key;  // 1-based; increments at each control record
	int64_t record_index;  // 0-based position in the file
	bool is_control;       // true for EDI_DC40, false for EDI_DD40
	std::string bytes;     // exact record bytes (524 or 1063)
};

struct ParsedIdoc {
	Framing framing;
	std::vector<IdocRecord> records;
};

// Split a file image and attach document_key / record_index / type to each record.
// Data records inherit the document_key of the most recent control record.
ParsedIdoc ParseImage(const std::string &data, Framing framing);

// Convenience: detect framing then ParseImage.
ParsedIdoc ParseImageAuto(const std::string &data);

// Lenient FIXED split (FR-R8): walk records by type, stop at the first incomplete
// record (drops a trailing partial) instead of throwing. Safe on truncated input.
std::vector<std::string> SplitRecordsLenient(const std::string &data);

// Lenient parse: like ParseImage(FIXED) but salvages complete records from a
// truncated/garbled file. Never throws on short input (NFR-7).
ParsedIdoc ParseImageLenient(const std::string &data);

// ---- Streaming reader (constant memory, FR-R for large / many files) --------
// A pull source of bytes: fill up to `n` bytes into `dst`, return the number read
// (0 = end of stream). Lets the streamer read a file in bounded chunks without ever
// materializing the whole image — the DuckDB reader adapts FileHandle::Read to this.
using ByteSource = std::function<size_t(char *dst, size_t n)>;

// Detect framing from a bounded prefix (>= CONTROL_RECORD_LEN bytes): the byte after
// the first 524-byte control record is "\r\n" -> CRLF, "\n" -> LF, else FIXED (control
// and segment bytes never start with a newline). Throws if the prefix is too short.
Framing DetectFramingPrefix(const char *data, size_t size);

// Streams IdocRecords from a ByteSource one at a time, in O(record) memory regardless
// of file size. document_key / record_index are per-instance (per file), identical to
// ParseImage's per-file semantics. Not thread-safe — use one per thread/file.
class RecordStreamer {
public:
	// Explicit framing.
	RecordStreamer(ByteSource src, Framing framing, bool lenient);
	// Auto-detect framing from the leading bytes (bounded peek).
	static RecordStreamer Auto(ByteSource src, bool lenient);

	// Emit the next record into `out`; returns false at end of stream. Throws on
	// misaligned/truncated input unless lenient (then it stops cleanly).
	bool Next(IdocRecord &out);

	Framing framing() const { return framing_; }
	// Start numbering at these bases: the stream is a range of a larger file that starts at byte
	// `offset`, right before the IDoc with document_key `document_key + 1`, at record
	// `record_index` (perf plan phase 3b). A range not at the file's start has no byte order mark.
	void StartAt(int64_t document_key, int64_t record_index, size_t offset) {
		document_key_ = document_key;
		record_index_ = record_index;
		offset_ = offset;
		bom_checked_ = offset > 0;
	}
	// Peak internal buffer bytes held so far — for tests asserting bounded memory.
	size_t high_water() const { return high_water_; }

private:
	RecordStreamer(ByteSource src, Framing framing, bool framing_known, bool lenient);
	bool Fill(size_t need);            // ensure buf_ has >= need bytes (or EOF)
	bool Emit(std::string rec, IdocRecord &out);

	ByteSource src_;
	std::string buf_;                  // unconsumed bytes (bounded)
	Framing framing_ = Framing::FIXED;
	bool framing_known_ = false;
	bool lenient_ = false;
	bool eof_ = false;
	bool bom_checked_ = false;         // a leading UTF-8 BOM is skipped (#66)
	size_t offset_ = 0;                // bytes consumed, for error messages
	int64_t document_key_ = 0;
	int64_t record_index_ = 0;
	size_t high_water_ = 0;
};

// A byte range of a large IDoc file that one thread reads on its own (perf plan phase 3b). It
// starts at a control record -- so it holds whole IDocs -- and carries the numbering of the
// records before it.
struct IdocRange {
	uint64_t start;
	uint64_t end;
	int64_t base_document_key; // document_key of the last IDoc before the range
	int64_t base_record_index; // record_index of the range's first record
};

// Plan the ranges of a file of `size` bytes read through `src` from its start: one cut at the
// first control record at or past every `target` bytes. Returns no ranges -- read the file whole --
// when it is smaller than two targets, is IDoc-XML, or anything looks damaged (the sequential
// reader then reports it as it always has).
std::vector<IdocRange> PlanIdocRanges(ByteSource src, uint64_t size, bool framing_known, Framing framing,
                                      uint64_t target);

// Text encoding of the bytes in an IDoc file. Resolve it once (ResolveEncoding) and pass the
// enum to DecodeText on the scan path.
enum class TextEncoding { UTF8, ASCII, LATIN1, CP1252 };

// Case-insensitive names:
//   "utf-8"/"utf8"                          validated, then passed through
//   "ascii"/"us-ascii"                      bytes must be < 0x80
//   "latin-1"/"latin1"/"iso-8859-1"/...     each byte -> the code point of the same value
//                                           (what SAP's legacy binary mode does)
//   "cp1252"/"windows-1252"                 as latin-1, except 0x80-0x9F (EUR, quotes, ...)
// Throws std::runtime_error("unsupported encoding 'X' (supported: ...)") for anything else --
// call it at bind time so a typo fails the query instead of silently returning raw bytes.
TextEncoding ResolveEncoding(const std::string &encoding);

// Decode raw record bytes to UTF-8 for text output. Throws std::runtime_error for bytes that
// are not valid in the encoding (the message hints at latin-1/cp1252).
std::string DecodeText(const std::string &raw, TextEncoding encoding);
std::string DecodeText(const std::string &raw, const std::string &encoding); // = ResolveEncoding + decode

// Throws for an unsupported encoding name (= ResolveEncoding, result discarded).
void ValidateEncoding(const std::string &encoding);

// Trailing-space trim (right trim only) — for the friendly generic/typed views.
std::string RTrim(const std::string &s);

// Human-readable framing name / parse from string (for the COPY 'framing' option).
const char *FramingName(Framing framing);
Framing FramingFromString(const std::string &s); // "fixed" | "lf" | "crlf" (case-insensitive)

// ---- Writer composition (typed mode, FR-W2) --------------------------------
// Left zero-pad a non-negative integer to `width` (SAP numeric flat convention,
// e.g. DOCNUM(16), SEGNUM(6), HLEVEL(2)); truncates the low digits if too wide.
std::string ZeroPad(int64_t value, size_t width);

// Compose a 1000-byte SDATA from field slices. offsets/lengths/values are parallel
// arrays; each value is placed (space-padded/truncated) at its offset. Throws if a
// field would exceed SDATA bounds.
std::string EncodeSdata(const std::vector<int64_t> &offsets, const std::vector<int64_t> &lengths,
                        const std::vector<std::string> &values);

// Compose a 1063-byte EDI_DD40 data record. Numeric header fields are zero-padded to
// SAP widths; segnam/mandt/sdata are placed as-is (space-padded).
std::string EncodeDataRecord(const std::string &segnam, const std::string &mandt, int64_t docnum, int64_t segnum,
                             int64_t psgnum, int64_t hlevel, const std::string &sdata);

// Compose a 524-byte EDI_DC40 control record from up to 36 field values (in the
// EDI_DC40_FIELDS order); missing/short values are space-padded.
std::string EncodeControl(const std::vector<std::string> &values);

} // namespace erpl_idoc
