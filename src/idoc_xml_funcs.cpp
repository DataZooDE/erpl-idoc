#include "idoc_child_connection.hpp"
#include "duckdb.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/file_open_flags.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/common/string_util.hpp"

#include "idoc_functions.hpp"
#include "idoc_format.hpp"
#include "idoc_dict_source.hpp"
#include "idoc_doc.hpp"
#include "telemetry.hpp"
#include "idoc_xml.hpp"

#include <map>
#include "erpl_idoc_banner.hpp"
#include "duckdb_compat.hpp"

namespace duckdb {

using erpl_idoc::EmitIdocXml;
using erpl_idoc::ParseIdocXml;
using erpl_idoc::XmlField;
using erpl_idoc::XmlFieldValue;
using erpl_idoc::XmlIdoc;
using erpl_idoc::XmlSegment;

static std::string XmlReadWholeFile(ClientContext &context, const std::string &path) {
	auto &fs = FileSystem::GetFileSystem(context);
	auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
	auto size = static_cast<idx_t>(handle->GetFileSize());
	std::string buf;
	buf.resize(size);
	idx_t total = 0;
	while (total < size) {
		auto n = handle->Read(reinterpret_cast<void *>(&buf[total]), size - total);
		if (n <= 0) {
			throw IOException("short read on '%s'", path);
		}
		total += static_cast<idx_t>(n);
	}
	return buf;
}

// One field slicing rule from the dictionary.
struct FieldRule {
	std::string field_name;
	int64_t offset;
	int64_t length;
};
// Load dictionary rules grouped by segment, ordered by field_pos.
static std::map<std::string, vector<FieldRule>> LoadDictRules(ClientContext &context, const std::string &dict) {
	auto child_con = IdocChildConnection(context);
	auto &con = *child_con;
	auto res = con.Query("SELECT segnam, field_name, \"offset\", length FROM " + DictSource(context, dict) +
	                     " ORDER BY segnam, field_pos");
	if (res->HasError()) {
		throw BinderException("failed to read dictionary: " + DictErrorLine(res->GetError()));
	}
	auto res_rows = duckdb_compat::FetchRows(*res);
	std::map<std::string, vector<FieldRule>> rules;
	for (idx_t i = 0; i < res_rows.size(); i++) {
		auto seg = erpl_idoc::RTrim(res_rows[i][0].ToString());
		FieldRule r;
		r.field_name = res_rows[i][1].ToString();
		r.offset = res_rows[i][2].GetValue<int64_t>();
		r.length = res_rows[i][3].GetValue<int64_t>();
		rules[seg].push_back(std::move(r));
	}
	return rules;
}

// ===========================================================================
// sap_idoc_read_xml(path) — generic long: one row per field (control + segments)
// ===========================================================================
struct XmlPathBindData : public TableFunctionData {
	std::string path;
};
struct XmlLongRow {
	int64_t document_key;
	int64_t seq;
	std::string segnam;
	int32_t hlevel;
	std::string field_name;
	std::string value;
};
// An IDoc-XML file read one IDoc at a time (perf plan phase 5): the file is never held whole.
struct XmlFileStream {
	unique_ptr<FileHandle> handle;
	unique_ptr<erpl_idoc::IdocXmlStreamer> streamer;
	XmlFileStream(ClientContext &context, const std::string &path) {
		auto &fs = FileSystem::GetFileSystem(context);
		handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
		auto *h = handle.get();
		streamer = make_uniq<erpl_idoc::IdocXmlStreamer>([h](char *dst, size_t n) -> size_t {
			auto r = h->Read(reinterpret_cast<void *>(dst), n);
			return r > 0 ? static_cast<size_t>(r) : 0;
		});
	}
};

struct XmlLongGlobalState : public GlobalTableFunctionState {
	unique_ptr<XmlFileStream> stream;
	int64_t dk = 0;
	vector<XmlLongRow> rows; // the current IDoc's rows
	idx_t cursor = 0;
	idx_t MaxThreads() const override {
		return 1;
	}
	// the next IDoc's rows; false at the end of the file
	bool NextIdoc() {
		rows.clear();
		cursor = 0;
		XmlIdoc idoc;
		if (!stream->streamer->Next(idoc)) {
			return false;
		}
		dk++;
		int64_t seq = 0;
		for (auto &f : idoc.control) {
			rows.push_back(XmlLongRow{dk, seq, "EDI_DC40", 0, f.name, f.value});
		}
		for (auto &seg : idoc.segments) {
			seq++;
			if (seg.fields.empty()) {
				// still surface the segment (a field-less segment, e.g. all-blank fields)
				rows.push_back(XmlLongRow{dk, seq, seg.segnam, seg.hlevel, std::string(), std::string()});
				continue;
			}
			for (auto &f : seg.fields) {
				rows.push_back(XmlLongRow{dk, seq, seg.segnam, seg.hlevel, f.name, f.value});
			}
		}
		return true;
	}
};

static unique_ptr<FunctionData> ReadXmlBind(ClientContext &, TableFunctionBindInput &input,
                                            vector<LogicalType> &return_types, duckdb_compat::BindNames &names) {
	auto bind = make_uniq<XmlPathBindData>();
	bind->path = input.inputs[0].GetValue<string>();
	PostHogTelemetry::Instance().RecordFunctionCall("sap_idoc_read_xml");
	names = {"document_key", "seq", "segnam", "hlevel", "field_name", "value"};
	return_types = {LogicalType::BIGINT,  LogicalType::BIGINT,  LogicalType::VARCHAR,
	                LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::VARCHAR};
	return std::move(bind);
}
static unique_ptr<GlobalTableFunctionState> ReadXmlInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<XmlPathBindData>();
	auto state = make_uniq<XmlLongGlobalState>();
	state->stream = make_uniq<XmlFileStream>(context, bind.path);
	return std::move(state);
}
static void ReadXmlScan(ClientContext &, TableFunctionInput &data_p, DataChunk &output) {
	auto &gs = data_p.global_state->Cast<XmlLongGlobalState>();
	idx_t n = 0;
	while (n < STANDARD_VECTOR_SIZE) {
		if (gs.cursor >= gs.rows.size() && !gs.NextIdoc()) {
			break;
		}
		if (gs.cursor >= gs.rows.size()) {
			continue;
		}
		auto &r = gs.rows[gs.cursor++];
		output.SetValue(0, n, Value::BIGINT(r.document_key));
		output.SetValue(1, n, Value::BIGINT(r.seq));
		output.SetValue(2, n, Value(r.segnam));
		output.SetValue(3, n, Value::INTEGER(r.hlevel));
		output.SetValue(4, n, Value(r.field_name));
		output.SetValue(5, n, Value(erpl_idoc::RTrim(r.value)));
		n++;
	}
	duckdb_compat::SetChildCardinality(output, n);
}

// ===========================================================================
// sap_idoc_to_xml(flat_path, dict) — convert a flat IDoc file to IDoc-XML (one row).
// ===========================================================================
struct FlatDictBindData : public TableFunctionData {
	std::string path;
	std::string dict;
	erpl_idoc::TextEncoding encoding = erpl_idoc::TextEncoding::UTF8; // sap_idoc_to_xml only
};
struct SingleStringGlobalState : public GlobalTableFunctionState {
	std::string value;
	bool emitted = false;
	idx_t MaxThreads() const override {
		return 1;
	}
};
static unique_ptr<FunctionData> ToXmlBind(ClientContext &, TableFunctionBindInput &input,
                                          vector<LogicalType> &return_types, duckdb_compat::BindNames &names) {
	auto bind = make_uniq<FlatDictBindData>();
	bind->path = input.inputs[0].GetValue<string>();
	bind->dict = input.inputs[1].GetValue<string>();
	auto enc = duckdb_compat::FindNamedParameter(input.named_parameters, "encoding");
	if (enc && !enc->IsNull()) {
		bind->encoding = CheckedEncodingParam(*enc);
	}
	PostHogTelemetry::Instance().RecordFunctionCall("sap_idoc_to_xml");
	names = {"xml"};
	return_types = {LogicalType::VARCHAR};
	return std::move(bind);
}
static unique_ptr<GlobalTableFunctionState> ToXmlInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<FlatDictBindData>();
	auto data = XmlReadWholeFile(context, bind.path);
	auto parsed = erpl_idoc::ParseImageAuto(data);
	auto rules = LoadDictRules(context, bind.dict);
	// IDoc-XML names a segment by its type: a definition in SEGNAM (E2EDK01005, as SAP's file port
	// writes) becomes its type (E1EDK01)
	auto segment_names = LoadSegmentNames(context, bind.dict, "sap_idoc_to_xml");

	std::map<int64_t, XmlIdoc> by_doc;
	for (auto &rec : parsed.records) {
		auto &idoc = by_doc[rec.document_key];
		if (rec.is_control) {
			for (auto &fs : erpl_idoc::EDI_DC40_FIELDS) {
				idoc.control.push_back(XmlField{
				    fs.name, erpl_idoc::RTrim(erpl_idoc::DecodeText(erpl_idoc::GetFieldRaw(rec.bytes, fs), bind.encoding))});
			}
		} else {
			XmlSegment seg;
			seg.segnam = segment_names.Resolve(
			    erpl_idoc::RTrim(erpl_idoc::GetFieldRaw(rec.bytes, erpl_idoc::EDI_DD40_FIELDS[0])));
			auto hl = erpl_idoc::RTrim(erpl_idoc::GetFieldRaw(rec.bytes, erpl_idoc::EDI_DD40_FIELDS[5]));
			seg.hlevel = hl.empty() ? 1 : std::stoi(hl);
			auto sdata = erpl_idoc::GetFieldRaw(rec.bytes, erpl_idoc::EDI_DD40_FIELDS[6]);
			auto it = rules.find(seg.segnam);
			if (it == rules.end()) {
				// A segment with no dictionary entry is only safe to emit empty if it carries no data.
				if (sdata.find_first_not_of(' ') != std::string::npos) {
					throw InvalidInputException(
					    "sap_idoc_to_xml: segment '%s' (document %d, segment %d) has data but is not in the "
					    "dictionary (looked up by segnam); refusing to emit it empty",
					    seg.segnam, static_cast<int64_t>(rec.document_key), static_cast<int64_t>(idoc.segments.size() + 1));
				}
			} else {
				for (auto &fr : it->second) {
					std::string val;
					if (fr.offset >= 0 && fr.length >= 0 &&
					    static_cast<size_t>(fr.offset + fr.length) <= sdata.size()) {
						val = erpl_idoc::RTrim(erpl_idoc::DecodeText(erpl_idoc::SliceField(sdata, erpl_idoc::SDATA_LEN, fr.offset, fr.length), bind.encoding));
					}
					seg.fields.push_back(XmlField{fr.field_name, val});
				}
			}
			idoc.segments.push_back(std::move(seg));
		}
	}
	vector<XmlIdoc> idocs;
	for (auto &kv : by_doc) {
		idocs.push_back(std::move(kv.second));
	}
	auto state = make_uniq<SingleStringGlobalState>();
	state->value = EmitIdocXml(idocs);
	return std::move(state);
}
static void ToXmlScan(ClientContext &, TableFunctionInput &data_p, DataChunk &output) {
	auto &gs = data_p.global_state->Cast<SingleStringGlobalState>();
	if (gs.emitted) {
		duckdb_compat::SetChildCardinality(output, 0);
		return;
	}
	gs.emitted = true;
	output.SetValue(0, 0, Value(gs.value));
	duckdb_compat::SetChildCardinality(output, 1);
}

// ===========================================================================
// sap_idoc_xml_to_records(xml_path, dict) — convert IDoc-XML to flat records
// (document_key, record_index, record_type, raw_record BLOB) for COPY (FORMAT sap_idoc).
// ===========================================================================
struct RawRec {
	int64_t document_key;
	int64_t record_index;
	bool is_control;
	std::string bytes;
};
struct RawRecGlobalState : public GlobalTableFunctionState {
	unique_ptr<XmlFileStream> stream;
	std::map<std::string, vector<FieldRule>> rules;
	int64_t dk = 0, ri = 0;
	vector<RawRec> recs; // the current IDoc's records
	idx_t cursor = 0;
	idx_t MaxThreads() const override {
		return 1;
	}
	// the next IDoc's records; false at the end of the file
	bool NextIdoc() {
		recs.clear();
		cursor = 0;
		XmlIdoc idoc;
		if (!stream->streamer->Next(idoc)) {
			return false;
		}
		dk++;
		// control record: 36 EDI_DC40 fields in order, values from XML (by name)
		vector<std::string> cvals;
		for (auto &fs : erpl_idoc::EDI_DC40_FIELDS) {
			cvals.push_back(XmlFieldValue(idoc.control, fs.name));
		}
		recs.push_back(RawRec{dk, ri++, true, erpl_idoc::EncodeControl(cvals)});

		auto docnum = XmlFieldValue(idoc.control, "DOCNUM");
		int64_t docnum_i = docnum.empty() ? 0 : std::stoll(docnum);
		auto mandt = XmlFieldValue(idoc.control, "MANDT");

		// recompute SEGNUM (sequential) and PSGNUM (parent = last segnum at hlevel-1)
		std::map<int, int64_t> last_at_level;
		int64_t segnum = 0;
		for (auto &seg : idoc.segments) {
			segnum++;
			int64_t psgnum = 0;
			auto pit = last_at_level.find(seg.hlevel - 1);
			if (seg.hlevel > 1 && pit != last_at_level.end()) {
				psgnum = pit->second;
			}
			last_at_level[seg.hlevel] = segnum;

			// SDATA from dict rules + segment field values (by name)
			auto it = rules.find(seg.segnam);
			std::string sdata(erpl_idoc::SDATA_LEN, ' ');
			if (it == rules.end()) {
				// A segment with no dictionary entry is only safe to write blank if the XML gave it no fields.
				if (!seg.fields.empty()) {
					throw InvalidInputException(
					    "sap_idoc_xml_to_records: segment '%s' (document %d, segment %d) has fields but is not in "
					    "the dictionary (looked up by segnam); refusing to write a blank SDATA",
					    seg.segnam, dk, segnum);
				}
			} else {
				vector<int64_t> offs, lens;
				vector<std::string> vals;
				for (auto &fr : it->second) {
					offs.push_back(fr.offset);
					lens.push_back(fr.length);
					vals.push_back(XmlFieldValue(seg.fields, fr.field_name));
				}
				sdata = erpl_idoc::EncodeSdata(offs, lens, vals);
			}
			auto rec = erpl_idoc::EncodeDataRecord(seg.segnam, mandt, docnum_i, segnum, psgnum, seg.hlevel, sdata);
			recs.push_back(RawRec{dk, ri++, false, std::move(rec)});
		}
		return true;
	}
};
static unique_ptr<FunctionData> XmlToRecBind(ClientContext &, TableFunctionBindInput &input,
                                             vector<LogicalType> &return_types, duckdb_compat::BindNames &names) {
	auto bind = make_uniq<FlatDictBindData>();
	bind->path = input.inputs[0].GetValue<string>();
	bind->dict = input.inputs[1].GetValue<string>();
	PostHogTelemetry::Instance().RecordFunctionCall("sap_idoc_xml_to_records");
	names = {"document_key", "record_index", "record_type", "raw_record"};
	return_types = {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::VARCHAR, LogicalType::BLOB};
	return std::move(bind);
}
static unique_ptr<GlobalTableFunctionState> XmlToRecInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<FlatDictBindData>();
	auto state = make_uniq<RawRecGlobalState>();
	state->rules = LoadDictRules(context, bind.dict);
	state->stream = make_uniq<XmlFileStream>(context, bind.path);
	return std::move(state);
}
static void XmlToRecScan(ClientContext &, TableFunctionInput &data_p, DataChunk &output) {
	auto &gs = data_p.global_state->Cast<RawRecGlobalState>();
	idx_t n = 0;
	while (n < STANDARD_VECTOR_SIZE) {
		if (gs.cursor >= gs.recs.size() && !gs.NextIdoc()) {
			break;
		}
		auto &r = gs.recs[gs.cursor++];
		output.SetValue(0, n, Value::BIGINT(r.document_key));
		output.SetValue(1, n, Value::BIGINT(r.record_index));
		output.SetValue(2, n, Value(r.is_control ? "C" : "D"));
		output.SetValue(3, n, Value::BLOB_RAW(r.bytes));
		n++;
	}
	duckdb_compat::SetChildCardinality(output, n);
}

void RegisterIdocXmlFunctions(ExtensionLoader &loader) {
	RegisterDocTableFunction(
	    loader, TableFunction("sap_idoc_read_xml", {LogicalType::VARCHAR}, DATAZOO_GUARD(ERPL_IDOC_BANNER, ReadXmlScan),
	                  DATAZOO_GUARD(ERPL_IDOC_BANNER, ReadXmlBind), ReadXmlInit),
	    "Read an IDoc-XML file as generic long rows: document_key, seq, segnam, hlevel, field_name, value "
	    "(control fields appear as segnam='EDI_DC40', hlevel 0). IDoc-XML is self-describing, so no dictionary "
	    "is needed.",
	    {"SELECT * FROM sap_idoc_read_xml('flight.xml')"}, {"path"});

	TableFunction to_xml("sap_idoc_to_xml", {LogicalType::VARCHAR, LogicalType::VARCHAR},
	                     DATAZOO_GUARD(ERPL_IDOC_BANNER, ToXmlScan), DATAZOO_GUARD(ERPL_IDOC_BANNER, ToXmlBind),
	                     ToXmlInit);
	duckdb_compat::AddNamedParameter(to_xml, "encoding", LogicalType::VARCHAR); // flat bytes -> the XML's UTF-8
	RegisterDocTableFunction(
	    loader, std::move(to_xml),
	    "Convert a flat IDoc file to IDoc-XML (returns one row with the XML text). The dictionary names each "
	    "SDATA field. 'encoding' ('utf-8' default, 'latin-1' or 'cp1252') says how the flat bytes become the "
	    "UTF-8 of the XML. Inverse of sap_idoc_xml_to_records.",
	    {"SELECT xml FROM sap_idoc_to_xml('flight.idoc', 'flight_dict.csv')",
	     "SELECT xml FROM sap_idoc_to_xml('legacy.idoc', 'dict.csv', encoding := 'cp1252')"},
	    {"flat_path", "dict", "encoding"});

	RegisterDocTableFunction(
	    loader,
	    TableFunction("sap_idoc_xml_to_records", {LogicalType::VARCHAR, LogicalType::VARCHAR}, DATAZOO_GUARD(ERPL_IDOC_BANNER, XmlToRecScan),
	                  XmlToRecBind, XmlToRecInit),
	    "Convert an IDoc-XML file to flat records (document_key, record_index, record_type, raw_record BLOB), "
	    "recomputing SEGNUM/PSGNUM from the XML nesting and packing SDATA per the dictionary. Feed raw_record "
	    "to COPY (FORMAT sap_idoc) to write a flat file.",
	    {"COPY (SELECT raw_record FROM sap_idoc_xml_to_records('flight.xml','flight_dict.csv') ORDER BY "
	     "record_index) TO 'flight.idoc' (FORMAT sap_idoc)"},
	    {"xml_path", "dict"});
}

} // namespace duckdb
