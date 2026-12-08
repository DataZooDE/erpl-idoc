#pragma once

// Slicing IDoc records into fields without a copy per field (perf plan phases 2 and 3).
//
// A record is classified once:
//   ASCII    -- exactly its nominal byte length, all bytes < 0x80: fields are byte slices, and
//               ASCII decodes to itself in every supported encoding;
//   UTF8     -- a Unicode SAP's record in character widths (#45): well-formed multi-byte UTF-8
//               that is not its nominal byte length; read as UTF-8 a slice between characters
//               decodes to itself, so the characters are indexed once and fields cut from it;
//   GENERAL  -- anything else: GetFieldRaw / SliceField / DecodeText per field, as before,
//               including their errors.
// Results of the fast modes point into the record; the general mode fills a scratch string.

#include "duckdb.hpp"

#include "duckdb_compat.hpp"
#include "idoc_format.hpp"
#include "idoc_typed_rules.hpp"

#include <cstring>
#include <string>

namespace duckdb {

// No byte >= 0x80: checked eight bytes at a time.
inline bool IdocIsAscii(const char *p, idx_t n) {
	idx_t i = 0;
	for (; i + 8 <= n; i += 8) {
		uint64_t w;
		memcpy(&w, p + i, 8);
		if (w & 0x8080808080808080ULL) {
			return false;
		}
	}
	for (; i < n; i++) {
		if (static_cast<unsigned char>(p[i]) >= 0x80) {
			return false;
		}
	}
	return true;
}

// The byte offset of every character start of valid UTF-8 text, plus its end.
inline void IdocCharStarts(const char *p, idx_t n, vector<uint32_t> &starts) {
	starts.clear();
	for (idx_t i = 0; i < n; i++) {
		if ((static_cast<unsigned char>(p[i]) & 0xC0) != 0x80) {
			starts.push_back(static_cast<uint32_t>(i));
		}
	}
	starts.push_back(static_cast<uint32_t>(n));
}

struct IdocSlice {
	const char *data;
	idx_t size;
};

class RecordSlicer {
public:
	enum class Mode { ASCII, UTF8, GENERAL };

	void Reset(const std::string &record, erpl_idoc::TextEncoding encoding) {
		rec_ = &record;
		encoding_ = encoding;
		sdata_ready_ = false;
		const idx_t nominal =
		    erpl_idoc::IsControlRecord(record) ? erpl_idoc::CONTROL_RECORD_LEN : erpl_idoc::DATA_RECORD_LEN;
		if (record.size() == nominal && IdocIsAscii(record.data(), record.size())) {
			mode_ = Mode::ASCII;
			width_ = record.size();
		} else if (encoding == erpl_idoc::TextEncoding::UTF8 && record.size() != nominal &&
		           erpl_idoc::Utf8MultibyteChars(record) != std::string::npos && erpl_idoc::IsWellFormedUtf8(record)) {
			mode_ = Mode::UTF8;
			IdocCharStarts(record.data(), record.size(), starts_);
			width_ = starts_.size() - 1;
		} else {
			mode_ = Mode::GENERAL;
		}
	}

	Mode GetMode() const {
		return mode_;
	}

	// A record field (EDI_DC40 / EDI_DD40), decoded with the encoding when `decode`, right-trimmed
	// when `rtrim` -- the slice of GetFieldRaw [+ DecodeText] [+ RTrim].
	IdocSlice Field(const erpl_idoc::FieldSpec &f, bool decode, bool rtrim) {
		if (mode_ != Mode::GENERAL && f.offset + f.length <= width_) {
			return Trim(Cut(f.offset, f.offset + f.length), rtrim);
		}
		scratch_ = erpl_idoc::GetFieldRaw(*rec_, f);
		if (decode) {
			scratch_ = erpl_idoc::DecodeText(scratch_, encoding_);
		}
		return Trim(IdocSlice {scratch_.data(), scratch_.size()}, rtrim);
	}

	// A field of SDATA (offset and length from the dictionary, clamped to SDATA as SliceField
	// does), decoded, right-trimmed when `rtrim`.
	IdocSlice SdataField(int64_t offset, int64_t length, bool rtrim) {
		const idx_t sdata_off = erpl_idoc::EDI_DD40_FIELDS[6].offset;
		if (mode_ != Mode::GENERAL && width_ >= sdata_off + erpl_idoc::SDATA_LEN) {
			const idx_t sdata_width = erpl_idoc::SDATA_LEN;
			idx_t first = std::min<idx_t>(static_cast<idx_t>(offset), sdata_width);
			idx_t last = std::min<idx_t>(first + static_cast<idx_t>(length), sdata_width);
			return Trim(Cut(sdata_off + first, sdata_off + last), rtrim);
		}
		if (!sdata_ready_) {
			sdata_ = erpl_idoc::GetFieldRaw(*rec_, erpl_idoc::EDI_DD40_FIELDS[6]);
			sdata_ready_ = true;
		}
		scratch_ = erpl_idoc::DecodeText(
		    erpl_idoc::SliceField(sdata_, erpl_idoc::SDATA_LEN, static_cast<size_t>(offset), static_cast<size_t>(length)),
		    encoding_);
		return Trim(IdocSlice {scratch_.data(), scratch_.size()}, rtrim);
	}

private:
	IdocSlice Cut(idx_t first_char, idx_t last_char) const {
		const char *p = rec_->data();
		if (mode_ == Mode::ASCII) {
			return {p + first_char, last_char - first_char};
		}
		return {p + starts_[first_char], static_cast<idx_t>(starts_[last_char] - starts_[first_char])};
	}
	static IdocSlice Trim(IdocSlice s, bool rtrim) {
		if (rtrim) {
			while (s.size > 0 && s.data[s.size - 1] == ' ') {
				s.size--;
			}
		}
		return s;
	}

	const std::string *rec_ = nullptr;
	erpl_idoc::TextEncoding encoding_ = erpl_idoc::TextEncoding::UTF8;
	Mode mode_ = Mode::GENERAL;
	idx_t width_ = 0;
	vector<uint32_t> starts_;
	std::string scratch_, sdata_;
	bool sdata_ready_ = false;
};

inline void IdocPutString(Vector &v, idx_t row, IdocSlice s) {
	duckdb_compat::FlatData<string_t>(v)[row] = StringVector::AddString(v, s.data, s.size);
}

// One typed value written into its child vector; false when the field's text is invalid.
inline bool IdocWriteTyped(const TypedFieldRule &f, const std::string &text, Vector &v, idx_t row) {
	Value value;
	if (!ParseTypedValue(f, text, value)) {
		return false;
	}
	if (value.IsNull()) {
		FlatVector::SetNull(v, row, true);
		return true;
	}
	switch (f.kind) {
	case TypedFieldRule::Kind::DATE:
		duckdb_compat::FlatData<date_t>(v)[row] = value.GetValue<date_t>();
		break;
	case TypedFieldRule::Kind::TIME:
		duckdb_compat::FlatData<dtime_t>(v)[row] = value.GetValue<dtime_t>();
		break;
	case TypedFieldRule::Kind::DECIMAL:
		switch (f.type.InternalType()) {
		case PhysicalType::INT16:
			duckdb_compat::FlatData<int16_t>(v)[row] = value.GetValueUnsafe<int16_t>();
			break;
		case PhysicalType::INT32:
			duckdb_compat::FlatData<int32_t>(v)[row] = value.GetValueUnsafe<int32_t>();
			break;
		case PhysicalType::INT64:
			duckdb_compat::FlatData<int64_t>(v)[row] = value.GetValueUnsafe<int64_t>();
			break;
		default:
			duckdb_compat::FlatData<hugeint_t>(v)[row] = value.GetValueUnsafe<hugeint_t>();
			break;
		}
		break;
	default:
		break;
	}
	return true;
}

} // namespace duckdb
