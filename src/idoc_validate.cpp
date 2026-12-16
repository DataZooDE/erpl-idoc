// sap_idoc_validate(rel, structure, dict [, encoding]) -- IDoc records checked against the segment
// structure and the dictionary, one IDoc at a time (perf plan phase 1).
//
// The SQL macro this replaces materialized every record of the input (~18 KB per IDoc: 9 GB at
// 500k IDocs). Here an IDoc is validated as soon as it is complete and then dropped:
//   - files (a path, a glob or a LIST): __erpl_idoc_validate_files streams each file through the
//     readers' RecordStreamer, one file per thread -- memory is one IDoc per thread;
//   - a table of records: grouped to one row per IDoc and validated by the in-out function
//     __erpl_idoc_validate_idocs -- memory is bounded by the user's own table.
// sap_idoc_validate itself only dispatches (bind_replace) and orders the findings.
//
// The rules, their rows and their messages are exactly those of the macro, including how it
// treats NULLs; test/sql/idoc_validate_differential.test holds the macro and compares.

#include "idoc_child_connection.hpp"
#include "duckdb.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/function/scalar/strftime_format.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"

#include "duckdb_compat.hpp"
#include "duckdb_compat/list_vector.hpp"
#include "erpl_idoc_banner.hpp"
#include "idoc_dict_source.hpp"
#include "idoc_doc.hpp"
#include "idoc_format.hpp"
#include "idoc_functions.hpp"
#include "idoc_multifile.hpp"
#include "idoc_source_sql.hpp"
#include "telemetry.hpp"

#include <map>
#include <set>
#include <unordered_map>

namespace duckdb {

namespace {

using erpl_idoc::EDI_DC40_FIELDS;
using erpl_idoc::EDI_DD40_FIELDS;
using erpl_idoc::GetFieldRaw;
using erpl_idoc::RTrim;

// ---- what an IDoc is checked against -------------------------------------------------------

template <class T>
struct Opt { // a nullable value, as SQL has them
	bool null = true;
	T v {};
	Opt() = default;
	Opt(T x) : null(false), v(std::move(x)) { // NOLINT: implicit, like a SQL value
	}
};
using OptStr = Opt<std::string>;

struct StRow {
	std::string segnam, parseg;
	Opt<int32_t> hlevel;
	Opt<bool> mandatory;
	Opt<int64_t> occmin, occmax;
	std::string idoctyp, cimtyp;
};

struct DictField {
	std::string segnam, name, datatype;
	Opt<int32_t> off, len, decimals;
};

struct Gap {
	int64_t off, len;
};

struct Rules {
	vector<StRow> st;
	std::unordered_map<std::string, idx_t> st_first; // segnam -> its first row (the macro's LEFT JOIN)
	std::unordered_map<std::string, vector<idx_t>> mandatory_children; // parseg -> mandatory rows
	std::set<std::string> idoctyps, cimtyps;
	std::unordered_map<std::string, vector<DictField>> dict;
	std::unordered_map<std::string, vector<Gap>> gaps;
	erpl_idoc::SegmentNames segment_names; // a record's SEGNAM may be a definition (SAP's file port)
	erpl_idoc::TextEncoding encoding = erpl_idoc::TextEncoding::UTF8;
};

std::vector<std::vector<Value>> QueryRows(ClientContext &context, const std::string &sql, const char *what) {
	auto child_con = IdocChildConnection(context);
	auto &con = *child_con;
	auto result = con.Query(sql);
	if (result->HasError()) {
		throw BinderException("sap_idoc_validate: cannot read the %s: %s", what, DictErrorLine(result->GetError()));
	}
	return duckdb_compat::FetchRows(*result);
}

template <class T>
Opt<T> OptOf(const Value &v) {
	return v.IsNull() ? Opt<T>() : Opt<T>(v.GetValue<T>());
}

shared_ptr<Rules> LoadRules(ClientContext &context, const Value &structure, const Value &dict,
                            erpl_idoc::TextEncoding encoding) {
	auto rules = make_shared_ptr<Rules>();
	rules->encoding = encoding;
	for (auto &row : QueryRows(context,
	                           "SELECT segnam, coalesce(parseg, ''), CAST(hlevel AS INTEGER), CAST(mandatory AS BOOLEAN), "
	                           "CAST(occmin AS BIGINT), CAST(occmax AS BIGINT), coalesce(idoctyp, ''), "
	                           "coalesce(cimtyp, '') FROM (" +
	                               SourceSql(context, structure, false, false) + ")",
	                           "structure")) {
		if (row[0].IsNull()) {
			continue; // joins nothing in the macro either
		}
		StRow s;
		s.segnam = row[0].ToString();
		s.parseg = row[1].ToString();
		s.hlevel = OptOf<int32_t>(row[2]);
		s.mandatory = OptOf<bool>(row[3]);
		s.occmin = OptOf<int64_t>(row[4]);
		s.occmax = OptOf<int64_t>(row[5]);
		s.idoctyp = row[6].ToString();
		s.cimtyp = row[7].ToString();
		auto i = rules->st.size();
		rules->st_first.emplace(s.segnam, i);
		if (!s.mandatory.null && s.mandatory.v) {
			rules->mandatory_children[s.parseg].push_back(i);
		}
		rules->idoctyps.insert(s.idoctyp);
		rules->cimtyps.insert(s.cimtyp);
		rules->st.push_back(std::move(s));
	}
	for (auto &row : QueryRows(context,
	                           "SELECT d.segnam, d.field_name, CAST(d.\"offset\" AS INTEGER), CAST(d.length AS INTEGER), "
	                           "upper(coalesce(d.datatype, '')), TRY_CAST(d.decimals AS INTEGER) FROM (" +
	                               SourceSql(context, dict, false, false) +
	                               " UNION ALL BY NAME SELECT NULL::INTEGER AS decimals WHERE false) d",
	                           "dictionary")) {
		if (row[0].IsNull()) {
			continue;
		}
		DictField f;
		f.segnam = row[0].ToString();
		f.name = row[1].IsNull() ? std::string() : row[1].ToString();
		f.off = OptOf<int32_t>(row[2]);
		f.len = OptOf<int32_t>(row[3]);
		f.datatype = row[4].ToString();
		f.decimals = OptOf<int32_t>(row[5]);
		rules->dict[f.segnam].push_back(std::move(f));
	}
	// The stretches of SDATA no field covers (the macro's `gaps`): sorted by (offset, length), a gap
	// before a field that starts past every earlier field's end, and the tail up to 1000.
	for (auto &entry : rules->dict) {
		vector<const DictField *> fields;
		for (auto &f : entry.second) {
			if (!f.off.null && !f.len.null) {
				fields.push_back(&f);
			}
		}
		std::sort(fields.begin(), fields.end(), [](const DictField *a, const DictField *b) {
			return a->off.v != b->off.v ? a->off.v < b->off.v : a->len.v < b->len.v;
		});
		auto &gaps = rules->gaps[entry.first];
		bool have_end = false;
		int64_t running = 0;
		for (auto *f : fields) {
			int64_t prev_end = have_end ? running : 0;
			if (f->off.v > prev_end) {
				gaps.push_back({prev_end, f->off.v - prev_end});
			}
			int64_t end = static_cast<int64_t>(f->off.v) + f->len.v;
			running = have_end ? std::max(running, end) : end;
			have_end = true;
		}
		if (have_end && running < 1000) {
			gaps.push_back({running, 1000 - running});
		}
	}
	for (auto &s : rules->st) {
		if (rules->dict.find(s.segnam) == rules->dict.end()) {
			rules->gaps[s.segnam].push_back({0, 1000});
		}
	}
	// segment definitions (E2EDK01005) from the structure's and the dictionary's segdef columns
	auto child_con = IdocChildConnection(context);
	auto &con = *child_con;
	AddSegmentNames(con, "(" + SourceSql(context, structure, false, false) + ")", "sap_idoc_validate", "structure",
	                rules->segment_names);
	AddSegmentNames(con, "(" + SourceSql(context, dict, false, false) + ")", "sap_idoc_validate", "dictionary",
	                rules->segment_names);
	return rules;
}

// ---- one IDoc --------------------------------------------------------------------------------

struct Ctl {
	std::string mandt, docnum, idoctyp, cimtyp;
};
struct Dat {
	std::string segnam, mandt, docnum, sdata;
	Opt<int32_t> segnum, psgnum, hlevel;
	vector<uint32_t> cp; // byte offset of every character of sdata, plus its end
};

struct IdocInput {
	bool any_record = false; // the IDoc exists (the macro's `docs`)
	vector<Ctl> ctl;
	vector<Dat> dat; // in record order
};

struct Finding {
	Opt<int32_t> segnum;
	OptStr segnam, field_name;
	const char *rule;
	OptStr message;
};

std::string Trim(const std::string &s) { // SQL trim(): blanks only
	auto b = s.find_first_not_of(' ');
	if (b == std::string::npos) {
		return std::string();
	}
	return s.substr(b, s.find_last_not_of(' ') - b + 1);
}

std::string LTrim(const std::string &s) {
	auto b = s.find_first_not_of(' ');
	return b == std::string::npos ? std::string() : s.substr(b);
}

idx_t CharLen(const std::string &s) {
	idx_t n = 0;
	for (unsigned char c : s) {
		n += (c & 0xC0) != 0x80;
	}
	return n;
}

Opt<int32_t> TryInt(const std::string &text) { // TRY_CAST(trim(x) AS INTEGER)
	auto t = Trim(text);
	int32_t out;
	if (TryCast::Operation<string_t, int32_t>(string_t(t), out, false)) {
		return out;
	}
	return Opt<int32_t>();
}

Ctl DecodeCtl(const std::string &rec, erpl_idoc::TextEncoding enc) {
	auto f = [&](idx_t i) { return RTrim(erpl_idoc::DecodeText(GetFieldRaw(rec, EDI_DC40_FIELDS[i]), enc)); };
	return Ctl {f(1), f(2), f(9), f(10)};
}

// A segment definition in SEGNAM (E2EDK01005, as SAP's file port writes) is checked and reported as its type.
Dat DecodeDat(const std::string &rec, const Rules &rules) {
	auto enc = rules.encoding;
	auto f = [&](idx_t i) { return erpl_idoc::DecodeText(GetFieldRaw(rec, EDI_DD40_FIELDS[i]), enc); };
	Dat d;
	d.segnam = rules.segment_names.Resolve(RTrim(f(0)));
	d.mandt = RTrim(f(1));
	d.docnum = RTrim(f(2));
	d.segnum = TryInt(RTrim(f(3)));
	d.psgnum = TryInt(RTrim(f(4)));
	d.hlevel = TryInt(RTrim(f(5)));
	d.sdata = f(6);
	for (uint32_t i = 0; i < d.sdata.size(); i++) {
		if ((static_cast<unsigned char>(d.sdata[i]) & 0xC0) != 0x80) {
			d.cp.push_back(i);
		}
	}
	d.cp.push_back(static_cast<uint32_t>(d.sdata.size()));
	return d;
}

// substr(sdata, start, len), 1-based, in characters
std::string Substr(const Dat &d, int64_t start, int64_t len) {
	int64_t n = static_cast<int64_t>(d.cp.size()) - 1;
	int64_t from = std::max<int64_t>(start, 1) - 1;
	int64_t to = std::min<int64_t>(start - 1 + len, n);
	if (len <= 0 || from >= n || to <= from) {
		return std::string();
	}
	return d.sdata.substr(d.cp[from], d.cp[to] - d.cp[from]);
}

bool AllDigits(const std::string &s, size_t n = 0) {
	if (s.empty() || (n && s.size() != n)) {
		return false;
	}
	for (char c : s) {
		if (c < '0' || c > '9') {
			return false;
		}
	}
	return true;
}

// regexp_full_match(v, '[+-]?([0-9]+(\.[0-9]*)?|\.[0-9]+)-?')
bool DecimalShape(const std::string &v) {
	size_t i = 0, n = v.size();
	if (i < n && (v[i] == '+' || v[i] == '-')) {
		i++;
	}
	size_t digits = 0;
	while (i < n && std::isdigit(static_cast<unsigned char>(v[i]))) {
		i++, digits++;
	}
	if (digits > 0) {
		if (i < n && v[i] == '.') {
			i++;
			while (i < n && std::isdigit(static_cast<unsigned char>(v[i]))) {
				i++;
			}
		}
	} else {
		if (i >= n || v[i] != '.') {
			return false;
		}
		i++;
		size_t frac = 0;
		while (i < n && std::isdigit(static_cast<unsigned char>(v[i]))) {
			i++, frac++;
		}
		if (frac == 0) {
			return false;
		}
	}
	if (i < n && v[i] == '-') {
		i++;
	}
	return i == n;
}

// length(regexp_extract(v, '\.([0-9]*)', 1))
int64_t FractionDigits(const std::string &v) {
	auto dot = v.find('.');
	if (dot == std::string::npos) {
		return 0;
	}
	int64_t n = 0;
	for (size_t i = dot + 1; i < v.size() && std::isdigit(static_cast<unsigned char>(v[i])); i++) {
		n++;
	}
	return n;
}

// try_strptime(v, format) IS NOT NULL
bool Strptime(const std::string &v, const char *format) {
	StrpTimeFormat f;
	StrTimeFormat::ParseFormatSpecifier(format, f);
	timestamp_t ts;
	return f.TryParseTimestamp(v.c_str(), v.size(), ts);
}

std::string Num(int64_t v) {
	return std::to_string(v);
}

void Validate(const IdocInput &in, const Rules &r, vector<Finding> &out) {
	auto add = [&](Opt<int32_t> segnum, OptStr segnam, OptStr field, const char *rule, OptStr msg) {
		out.push_back(Finding {segnum, std::move(segnam), std::move(field), rule, std::move(msg)});
	};
	const StRow *const none = nullptr;
	auto st_of = [&](const std::string &segnam) {
		auto it = r.st_first.find(segnam);
		return it == r.st_first.end() ? none : &r.st[it->second];
	};

	// segments by SEGNUM, for the parent lookup
	std::unordered_map<int32_t, vector<const Dat *>> by_segnum;
	for (auto &d : in.dat) {
		if (!d.segnum.null) {
			by_segnum[d.segnum.v].push_back(&d);
		}
	}

	for (idx_t pos = 0; pos < in.dat.size(); pos++) {
		auto &d = in.dat[pos];
		auto *s = st_of(d.segnam);
		if (!s) {
			add(d.segnum, d.segnam, OptStr(), "unknown_segment", "segment " + d.segnam + " is not in the structure");
		} else {
			if (d.hlevel.null != s->hlevel.null || (!d.hlevel.null && d.hlevel.v != s->hlevel.v)) {
				add(d.segnum, d.segnam, OptStr(), "wrong_hlevel",
				    d.hlevel.null || s->hlevel.null
				        ? OptStr()
				        : OptStr("HLEVEL " + Num(d.hlevel.v) + ", the structure says " + Num(s->hlevel.v)));
			}
			// wrong_parent: one row per segment carrying the PSGNUM (none: one row)
			vector<const Dat *> parents;
			if (!d.psgnum.null) {
				auto it = by_segnum.find(d.psgnum.v);
				if (it != by_segnum.end()) {
					parents = it->second;
				}
			}
			if (s->parseg.empty()) {
				if (!d.psgnum.null && d.psgnum.v != 0) {
					for (idx_t k = 0; k < std::max<idx_t>(parents.size(), 1); k++) {
						add(d.segnum, d.segnam, OptStr(), "wrong_parent",
						    "PSGNUM " + Num(d.psgnum.v) + ", but " + d.segnam + " has no parent");
					}
				}
			} else {
				if (parents.empty()) {
					parents.push_back(nullptr);
				}
				for (auto *p : parents) {
					if (!p || p->segnam != s->parseg) {
						add(d.segnum, d.segnam, OptStr(), "wrong_parent",
						    "PSGNUM " + (d.psgnum.null ? std::string("?") : Num(d.psgnum.v)) + " is " +
						        (p ? p->segnam : std::string("no segment")) + ", the parent must be " + s->parseg);
					}
				}
			}
		}
		if (d.segnum.null || d.segnum.v != static_cast<int64_t>(pos + 1)) {
			add(d.segnum, d.segnam, OptStr(), "segnum_not_canonical",
			    "SEGNUM " + (d.segnum.null ? std::string("?") : Num(d.segnum.v)) + " at position " + Num(pos + 1));
		}
		for (auto &c : in.ctl) {
			auto lz = [](const std::string &x) {
				auto t = Trim(x);
				auto i = t.find_first_not_of('0');
				return i == std::string::npos ? std::string() : t.substr(i);
			};
			if (lz(d.docnum) != lz(c.docnum)) {
				add(d.segnum, d.segnam, OptStr(), "docnum_mismatch",
				    "DOCNUM " + d.docnum +
				        (Trim(c.docnum).empty() ? std::string(", the control record's is blank")
				                                : ", the control record says " + c.docnum));
			}
			if (d.mandt != c.mandt) {
				add(d.segnum, d.segnam, OptStr(), "mandt_mismatch",
				    "MANDT " + d.mandt + ", the control record says " + c.mandt);
			}
		}
		// values, from the dictionary -- for every segment the dictionary describes
		auto fit = r.dict.find(d.segnam);
		if (fit != r.dict.end()) {
			for (auto &f : fit->second) {
				if (f.off.null || f.len.null) {
					continue;
				}
				auto raw = Substr(d, static_cast<int64_t>(f.off.v) + 1, f.len.v);
				auto v = Trim(raw);
				if (v.empty()) {
					continue;
				}
				auto q = "'" + v + "'";
				if (f.datatype == "NUMC" && !AllDigits(raw)) {
					add(d.segnum, d.segnam, f.name, "numc_invalid",
					    "'" + raw + "' is not a NUMC value (digits across the whole field)");
				} else if (f.datatype == "DATS" && v != "00000000" && !(AllDigits(v, 8) && Strptime(v, "%Y%m%d"))) {
					add(d.segnum, d.segnam, f.name, "dats_invalid", q + " is not a date (YYYYMMDD)");
				} else if (f.datatype == "TIMS" && !(AllDigits(v, 6) && Strptime(v, "%H%M%S"))) {
					add(d.segnum, d.segnam, f.name, "tims_invalid", q + " is not a time (HHMMSS)");
				} else if (f.datatype == "DEC" || f.datatype == "CURR" || f.datatype == "QUAN") {
					bool shape = DecimalShape(v);
					if (!shape || (!f.decimals.null && FractionDigits(v) > f.decimals.v)) {
						add(d.segnum, d.segnam, f.name, "dec_invalid",
						    shape ? q + " has more than " + Num(f.decimals.v) + " decimals"
						    : v.find(',') != std::string::npos
						        ? q + " is not a number: SAP writes a decimal point and no thousands separators"
						        : q + " is not a number");
					}
				}
			}
		}
	}

	// too_many: per (PSGNUM, segment) of the known segments
	struct Count {
		int64_t n = 0;
		Opt<int32_t> max_segnum;
		const StRow *st = nullptr;
		std::string segnam;
	};
	std::map<std::pair<Opt<int32_t>, std::string>, Count, std::function<bool(const std::pair<Opt<int32_t>, std::string> &,
	                                                                           const std::pair<Opt<int32_t>, std::string> &)>>
	    groups([](const std::pair<Opt<int32_t>, std::string> &a, const std::pair<Opt<int32_t>, std::string> &b) {
		    if (a.first.null != b.first.null) {
			    return a.first.null;
		    }
		    if (!a.first.null && a.first.v != b.first.v) {
			    return a.first.v < b.first.v;
		    }
		    return a.second < b.second;
	    });
	std::unordered_map<std::string, int64_t> count_all;                     // segment -> count in the IDoc
	std::map<std::pair<std::string, int32_t>, int64_t> count_under;          // (segment, PSGNUM) -> count
	for (auto &d : in.dat) {
		count_all[d.segnam]++;
		if (!d.psgnum.null) {
			count_under[{d.segnam, d.psgnum.v}]++;
		}
		auto *s = st_of(d.segnam);
		if (!s) {
			continue;
		}
		auto &g = groups[{d.psgnum, d.segnam}];
		g.n++;
		g.st = s;
		g.segnam = d.segnam;
		if (!d.segnum.null && (g.max_segnum.null || d.segnum.v > g.max_segnum.v)) {
			g.max_segnum = d.segnum.v;
		}
	}
	for (auto &e : groups) {
		auto &g = e.second;
		if (!g.st->occmax.null && g.n > g.st->occmax.v) {
			add(g.max_segnum, g.segnam, OptStr(), "too_many",
			    Num(g.n) + " x " + g.segnam +
			        (g.st->parseg.empty() ? std::string(" in one IDoc") : " under one " + g.st->parseg) +
			        ", at most " + Num(g.st->occmax.v));
		}
	}

	// mandatory_missing: each mandatory child of the IDoc (root) and of every segment instance
	auto check_children = [&](const std::string &parent, Opt<int32_t> parent_segnum) {
		auto it = r.mandatory_children.find(parent);
		if (it == r.mandatory_children.end()) {
			return;
		}
		for (auto i : it->second) {
			auto &ch = r.st[i];
			int64_t n = 0;
			if (ch.parseg.empty()) {
				auto c = count_all.find(ch.segnam);
				n = c == count_all.end() ? 0 : c->second;
			} else if (!parent_segnum.null) {
				auto c = count_under.find({ch.segnam, parent_segnum.v});
				n = c == count_under.end() ? 0 : c->second;
			}
			int64_t need = ch.occmin.null ? 1 : std::max<int64_t>(ch.occmin.v, 1);
			if (n < need) {
				OptStr msg = "mandatory segment " + ch.segnam + " is missing";
				if (!ch.parseg.empty()) {
					msg = parent_segnum.null ? OptStr()
					                         : OptStr(msg.v + " under " + ch.parseg + " #" + Num(parent_segnum.v));
				}
				add(Opt<int32_t>(), ch.segnam, OptStr(), "mandatory_missing", msg);
			}
		}
	};
	if (in.any_record) {
		check_children("", 0);
	}
	for (auto &d : in.dat) {
		check_children(d.segnam, d.segnum);
	}

	// the envelope
	for (auto &c : in.ctl) {
		auto list = [](const std::set<std::string> &values) {
			std::string s;
			for (auto &v : values) {
				s += (s.empty() ? "" : ",") + v;
			}
			return s;
		};
		if (!r.st.empty() && !r.idoctyps.count(c.idoctyp)) {
			add(Opt<int32_t>(), OptStr(), OptStr(), "idoctyp_mismatch",
			    "IDOCTYP " + c.idoctyp + ", the structure is for " + list(r.idoctyps));
		}
		if (!r.st.empty() && !r.cimtyps.count(c.cimtyp)) {
			add(Opt<int32_t>(), OptStr(), OptStr(), "cimtyp_mismatch",
			    "CIMTYP " + c.cimtyp + ", the structure is for " + list(r.cimtyps));
		}
	}
	if (in.any_record && in.ctl.empty()) {
		add(Opt<int32_t>(), OptStr(), OptStr(), "no_control_record", std::string("the document has no control record"));
	}
	if (in.ctl.size() > 1) {
		add(Opt<int32_t>(), OptStr(), OptStr(), "duplicate_control_record",
		    Num(static_cast<int64_t>(in.ctl.size())) + " control records; an IDoc has exactly one");
	}
	if (!in.ctl.empty() && in.dat.empty()) {
		add(Opt<int32_t>(), OptStr(), OptStr(), "no_data_records",
		    std::string("the IDoc has a control record but no segments"));
	}

	// data_outside_fields: the first non-blank character outside every field, per (SEGNUM, segment)
	std::map<std::pair<Opt<int32_t>, std::string>, int64_t,
	         std::function<bool(const std::pair<Opt<int32_t>, std::string> &, const std::pair<Opt<int32_t>, std::string> &)>>
	    outside(groups.key_comp());
	for (auto &d : in.dat) {
		if (!st_of(d.segnam)) {
			continue;
		}
		auto git = r.gaps.find(d.segnam);
		if (git == r.gaps.end()) {
			continue;
		}
		for (auto &g : git->second) {
			auto x = Substr(d, g.off + 1, g.len);
			auto lt = LTrim(x);
			if (lt.empty()) {
				continue;
			}
			int64_t at = g.off + static_cast<int64_t>(CharLen(x)) - static_cast<int64_t>(CharLen(lt)) + 1;
			auto key = std::make_pair(d.segnum, d.segnam);
			auto it = outside.find(key);
			if (it == outside.end() || at < it->second) {
				outside[key] = at;
			}
		}
	}
	for (auto &e : outside) {
		add(e.first.first, e.first.second, OptStr(), "data_outside_fields",
		    "non-blank characters at SDATA position " + Num(e.second) + " outside every field");
	}
}

// ---- writing findings into an output chunk -----------------------------------------------------

void SetStr(Vector &v, idx_t row, const OptStr &s) {
	if (s.null) {
		FlatVector::SetNull(v, row, true);
	} else {
		duckdb_compat::FlatData<string_t>(v)[row] = StringVector::AddString(v, s.v);
	}
}

// columns after filename and document_key: segnum, segnam, field_name, rule, severity, message
void WriteFinding(DataChunk &out, idx_t row, const Finding &f) {
	if (f.segnum.null) {
		FlatVector::SetNull(out.data[2], row, true);
	} else {
		duckdb_compat::FlatData<int32_t>(out.data[2])[row] = f.segnum.v;
	}
	SetStr(out.data[3], row, f.segnam);
	SetStr(out.data[4], row, f.field_name);
	SetStr(out.data[5], row, std::string(f.rule));
	SetStr(out.data[6], row, std::string(strcmp(f.rule, "no_data_records") == 0 ? "warning" : "error"));
	SetStr(out.data[7], row, f.message);
}

void FindingColumns(vector<LogicalType> &types, duckdb_compat::BindNames &names) {
	for (auto name : {"segnum", "segnam", "field_name", "rule", "severity", "message"}) {
		names.emplace_back(name);
	}
	types.push_back(LogicalType::INTEGER);
	for (int i = 0; i < 5; i++) {
		types.push_back(LogicalType::VARCHAR);
	}
}

template <class MAP>
erpl_idoc::TextEncoding EncodingParam(const MAP &np) {
	if (auto p = duckdb_compat::FindNamedParameter(np, "encoding"); p && !p->IsNull()) {
		return CheckedEncodingParam(*p);
	}
	return erpl_idoc::TextEncoding::UTF8;
}

// ---- __erpl_idoc_validate_files: stream files, one IDoc at a time -------------------------------

struct FilesBind : public TableFunctionData {
	vector<std::string> files;
	shared_ptr<Rules> rules;
};

struct FilesLocal : public IdocLocalState {
	bool open = false;      // an IDoc is being collected
	std::string file;       // ... from this file
	int64_t key = 0;        // ... with this document_key
	IdocInput idoc;
	vector<Finding> found;  // findings not yet emitted
	idx_t next = 0;
	std::string found_file;
	int64_t found_key = 0;
};

unique_ptr<FunctionData> FilesBindFun(ClientContext &context, TableFunctionBindInput &input,
                                      vector<LogicalType> &types, duckdb_compat::BindNames &names) {
	auto bind = make_uniq<FilesBind>();
	bind->files = IdocResolvePaths(context, input.inputs[0]);
	bind->rules = LoadRules(context, input.inputs[1], input.inputs[2], EncodingParam(input.named_parameters));
	names.emplace_back("filename");
	names.emplace_back("document_key");
	types = {LogicalType::VARCHAR, LogicalType::BIGINT};
	FindingColumns(types, names);
	return std::move(bind);
}

unique_ptr<GlobalTableFunctionState> FilesInitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<FilesBind>();
	return MakeIdocGlobal(context, bind.files, false, false, erpl_idoc::Framing::FIXED, false);
}

unique_ptr<LocalTableFunctionState> FilesInitLocal(ExecutionContext &, TableFunctionInitInput &,
                                                   GlobalTableFunctionState *) {
	return make_uniq<FilesLocal>();
}

void FilesScan(ClientContext &context, TableFunctionInput &data, DataChunk &output) {
	auto &bind = data.bind_data->Cast<FilesBind>();
	auto &g = data.global_state->Cast<IdocGlobalState>();
	auto &l = data.local_state->Cast<FilesLocal>();
	auto &rules = *bind.rules;
	idx_t row = 0;
	auto finish = [&]() {
		l.found.clear();
		l.next = 0;
		Validate(l.idoc, rules, l.found);
		l.found_file = l.file;
		l.found_key = l.key;
		l.idoc = IdocInput();
		l.open = false;
	};
	while (row < STANDARD_VECTOR_SIZE) {
		if (l.next < l.found.size()) {
			duckdb_compat::FlatData<string_t>(output.data[0])[row] =
			    StringVector::AddString(output.data[0], l.found_file);
			duckdb_compat::FlatData<int64_t>(output.data[1])[row] = l.found_key;
			WriteFinding(output, row, l.found[l.next++]);
			row++;
			continue;
		}
		if (!IdocPeek(context, g, l)) {
			if (l.open) {
				finish();
				continue;
			}
			break;
		}
		auto &rec = l.pending;
		if (l.open && (rec.document_key != l.key || l.current_file != l.file)) {
			finish(); // the next IDoc (or file) begins: this one is complete
			continue;
		}
		if (!l.open) {
			l.open = true;
			l.file = l.current_file;
			l.key = rec.document_key;
		}
		l.idoc.any_record = true;
		if (rec.is_control) {
			l.idoc.ctl.push_back(DecodeCtl(rec.bytes, rules.encoding));
		} else {
			l.idoc.dat.push_back(DecodeDat(rec.bytes, rules));
		}
		IdocConsume(l);
	}
	duckdb_compat::SetChildCardinality(output, row);
}

// ---- __erpl_idoc_validate_idocs: one input row per IDoc (in-out) -----------------------------------

struct IdocsBind : public TableFunctionData {
	shared_ptr<Rules> rules;
	idx_t file_col = 0, key_col = 0, types_col = 0, records_col = 0;
};

struct IdocsLocal : public LocalTableFunctionState {
	idx_t row = 0;
	bool done_row = false; // findings of `row` computed
	vector<Finding> found;
	idx_t next = 0;
};

unique_ptr<FunctionData> IdocsBindFun(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                      duckdb_compat::BindNames &names) {
	auto bind = make_uniq<IdocsBind>();
	auto in_names = duckdb_compat::Strs(input.input_table_names);
	idx_t found = 0;
	for (idx_t c = 0; c < in_names.size(); c++) {
		auto &n = in_names[c];
		if (StringUtil::CIEquals(n, "filename")) {
			bind->file_col = c, found |= 1;
		} else if (StringUtil::CIEquals(n, "document_key")) {
			bind->key_col = c, found |= 2;
		} else if (StringUtil::CIEquals(n, "types")) {
			bind->types_col = c, found |= 4;
		} else if (StringUtil::CIEquals(n, "records")) {
			bind->records_col = c, found |= 8;
		}
	}
	if (found != 15) {
		throw BinderException("__erpl_idoc_validate_idocs: needs the columns filename, document_key, types, records");
	}
	bind->rules = LoadRules(context, input.inputs[1], input.inputs[2], EncodingParam(input.named_parameters));
	names.emplace_back("filename");
	names.emplace_back("document_key");
	types = {LogicalType::VARCHAR, input.input_table_types[bind->key_col]};
	FindingColumns(types, names);
	return std::move(bind);
}

unique_ptr<LocalTableFunctionState> IdocsInitLocal(ExecutionContext &, TableFunctionInitInput &,
                                                   GlobalTableFunctionState *) {
	return make_uniq<IdocsLocal>();
}

IdocInput ReadIdocRow(DataChunk &input, const IdocsBind &bind, idx_t row) {
	IdocInput idoc;
	idoc.any_record = true;
	auto &types_vec = input.data[bind.types_col];
	auto &recs_vec = input.data[bind.records_col];
	UnifiedVectorFormat tf, rf;
	types_vec.ToUnifiedFormat(input.size(), tf);
	recs_vec.ToUnifiedFormat(input.size(), rf);
	auto ti = tf.sel->get_index(row), ri = rf.sel->get_index(row);
	if (!tf.validity.RowIsValid(ti) || !rf.validity.RowIsValid(ri)) {
		return idoc;
	}
	auto tlist = UnifiedVectorFormat::GetData<list_entry_t>(tf)[ti];
	auto rlist = UnifiedVectorFormat::GetData<list_entry_t>(rf)[ri];
	auto &tchild = ListVector::GetEntry(types_vec);
	auto &rchild = ListVector::GetEntry(recs_vec);
	UnifiedVectorFormat tcf, rcf;
	tchild.ToUnifiedFormat(ListVector::GetListSize(types_vec), tcf);
	rchild.ToUnifiedFormat(ListVector::GetListSize(recs_vec), rcf);
	auto tdata = UnifiedVectorFormat::GetData<string_t>(tcf);
	auto rdata = UnifiedVectorFormat::GetData<string_t>(rcf);
	for (idx_t k = 0; k < tlist.length && k < rlist.length; k++) {
		auto tk = tcf.sel->get_index(tlist.offset + k), rk = rcf.sel->get_index(rlist.offset + k);
		if (!tcf.validity.RowIsValid(tk) || !rcf.validity.RowIsValid(rk)) {
			continue;
		}
		auto type = tdata[tk].GetString();
		auto rec = rdata[rk].GetString();
		if (type == "C" || type == "control") {
			if (erpl_idoc::IsControlRecord(rec)) { // sap_idoc_control_fields is NULL for anything else
				idoc.ctl.push_back(DecodeCtl(rec, bind.rules->encoding));
			}
		} else if (type == "D" || type == "data") {
			if (!erpl_idoc::IsControlRecord(rec)) {
				idoc.dat.push_back(DecodeDat(rec, *bind.rules));
			}
		}
	}
	return idoc;
}

OperatorResultType IdocsInOut(ExecutionContext &context, TableFunctionInput &data, DataChunk &input,
                              DataChunk &output) {
	auto &bind = data.bind_data->Cast<IdocsBind>();
	auto &l = data.local_state->Cast<IdocsLocal>();
	idx_t out = 0;
	while (l.row < input.size() && out < STANDARD_VECTOR_SIZE) {
		if (!l.done_row) {
			l.found.clear();
			l.next = 0;
			Validate(ReadIdocRow(input, bind, l.row), *bind.rules, l.found);
			l.done_row = true;
		}
		while (l.next < l.found.size() && out < STANDARD_VECTOR_SIZE) {
			output.SetValue(0, out, input.GetValue(bind.file_col, l.row));
			output.SetValue(1, out, input.GetValue(bind.key_col, l.row));
			WriteFinding(output, out, l.found[l.next++]);
			out++;
		}
		if (l.next >= l.found.size()) {
			l.row++;
			l.done_row = false;
		}
	}
	duckdb_compat::SetChildCardinality(output, out);
	if (l.row < input.size()) {
		return OperatorResultType::HAVE_MORE_OUTPUT;
	}
	l.row = 0;
	l.done_row = false;
	return OperatorResultType::NEED_MORE_INPUT;
}

// ---- sap_idoc_validate: the dispatch -------------------------------------------------------------

std::string Literal(const Value &v) {
	if (v.type().id() == LogicalTypeId::LIST) {
		std::string s = "[";
		for (auto &c : ListValue::GetChildren(v)) {
			s += (s.size() > 1 ? ", " : "") + SqlQuote(c.ToString());
		}
		return s + "]";
	}
	return SqlQuote(v.ToString());
}

unique_ptr<TableRef> ValidateBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	PostHogTelemetry::Instance().RecordFunctionCall("sap_idoc_validate");
	for (idx_t i = 0; i < 3; i++) {
		if (input.inputs[i].IsNull()) {
			throw BinderException("sap_idoc_validate: rel, structure and dict must not be NULL");
		}
	}
	auto &rel = input.inputs[0];
	std::string encoding = "utf-8";
	if (auto p = duckdb_compat::FindNamedParameter(input.named_parameters, "encoding"); p && !p->IsNull()) {
		encoding = p->ToString();
	}
	auto args = ", " + Literal(input.inputs[1]) + ", " + Literal(input.inputs[2]) + ", encoding := " + SqlQuote(encoding);
	auto source = SourceSql(context, rel, true, true);
	std::string sql;
	if (rel.type().id() == LogicalTypeId::LIST || StringUtil::StartsWith(source, "SELECT * FROM sap_idoc_read_raw(")) {
		sql = "SELECT * FROM __erpl_idoc_validate_files(" + Literal(rel) + args + ")";
	} else {
		sql = "SELECT * FROM __erpl_idoc_validate_idocs((SELECT filename, document_key, "
		      "list(record_type ORDER BY record_index) AS types, list(raw_record::BLOB ORDER BY record_index) AS records "
		      "FROM (" +
		      source +
		      " UNION ALL BY NAME SELECT NULL::VARCHAR AS filename WHERE false) GROUP BY filename, document_key)" +
		      args + ")";
	}
	sql += " ORDER BY filename NULLS FIRST, document_key, segnum NULLS FIRST, rule";
	auto statements = duckdb_compat::ParseStatements(context, sql);
	auto select = unique_ptr_cast<SQLStatement, SelectStatement>(std::move(statements[0]));
	return make_uniq<SubqueryRef>(std::move(select));
}

} // namespace

void RegisterIdocValidateFunctions(ExtensionLoader &loader) {
	TableFunction files("__erpl_idoc_validate_files", {LogicalType::ANY, LogicalType::VARCHAR, LogicalType::VARCHAR},
	                    DATAZOO_GUARD(ERPL_IDOC_BANNER, FilesScan), FilesBindFun, FilesInitGlobal, FilesInitLocal);
	duckdb_compat::AddNamedParameter(files, "encoding", LogicalType::VARCHAR);
	RegisterDocTableFunction(loader, std::move(files),
	                         "Internal to sap_idoc_validate: validates IDoc files one IDoc at a time.", {},
	                         {"paths", "structure", "dict"});

	TableFunction idocs("__erpl_idoc_validate_idocs", {LogicalType::TABLE, LogicalType::VARCHAR, LogicalType::VARCHAR},
	                    nullptr, IdocsBindFun, nullptr, IdocsInitLocal);
	idocs.in_out_function = IdocsInOut;
	duckdb_compat::AddNamedParameter(idocs, "encoding", LogicalType::VARCHAR);
	RegisterDocTableFunction(loader, std::move(idocs),
	                         "Internal to sap_idoc_validate: validates IDocs given one per row (records as a list).",
	                         {}, {"idocs", "structure", "dict"});

	TableFunction validate("sap_idoc_validate", {LogicalType::ANY, LogicalType::VARCHAR, LogicalType::VARCHAR},
	                       nullptr, nullptr);
	validate.bind_replace = ValidateBindReplace;
	duckdb_compat::AddNamedParameter(validate, "encoding", LogicalType::VARCHAR);
	RegisterDocTableFunction(
	    loader, std::move(validate),
	    "Validate IDoc records before sending: rel is an IDoc file, a glob, a LIST of files, or a table with the shape "
	    "of sap_idoc_read_raw, checked against the segment structure (sap_idoc_structure) and the dictionary. One row "
	    "per problem: filename, document_key, segnum, segnam, field_name, rule, severity, message; none means sound. "
	    "Rules: unknown_segment, wrong_parent, wrong_hlevel, too_many, mandatory_missing, segnum_not_canonical, "
	    "docnum_mismatch, mandt_mismatch, idoctyp_mismatch, cimtyp_mismatch, no_control_record, "
	    "duplicate_control_record, no_data_records (a warning), numc_invalid, dats_invalid, tims_invalid, dec_invalid, "
	    "data_outside_fields. Files are validated one IDoc at a time, in constant memory.",
	    {"SELECT * FROM sap_idoc_validate('outbound', 'flight.structure.parquet', 'flight.dict.parquet');"},
	    {"rel", "structure", "dict"});
}

} // namespace duckdb
