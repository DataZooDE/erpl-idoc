#include "duckdb.hpp"
#include "duckdb/catalog/default/default_functions.hpp"
#include "duckdb/catalog/default/default_table_functions.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include "idoc_functions.hpp"
#include "duckdb_compat.hpp"

namespace duckdb {

// SQL macros shipped as part of the extension. They compose erpl_rfc at the SQL
// layer (no RFC in erpl_idoc's C++). Macros are lazily bound, so registering them
// here is fine even when erpl_rfc is not loaded — they only error if called without
// it (e.g. on a detached, SAP-less host, which uses the persisted dictionary file
// instead).
//
// Ergonomics note: a table macro cannot build the sap_rfc_invoke argument from its
// own parameter, because sap_rfc_invoke executes the RFC at *bind* time — the value
// must already be a constant there. The two-macro split works around this: the
// scalar sap_idoc_params(...) builds the parameter struct from literals at the call
// site (foldable to a constant), and the table macro sap_idoc_dictionary(params)
// passes that struct straight through.
//
//   SELECT * FROM sap_idoc_dictionary(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01'));
//   COPY   (SELECT * FROM sap_idoc_dictionary(sap_idoc_params('MATMAS05')))
//          TO 'matmas05.dict.parquet' (FORMAT parquet);

// Scalar macros as one "(params) AS body" definition each: DuckDB 2.0 replaced
// DefaultMacro's parameter arrays with that string, and duckdb_compat builds the
// same macro from it on every line.
struct IdocScalarMacro {
	const char *name;
	const char *definition;
};
static const IdocScalarMacro IDOC_SCALAR_MACROS[] = {
    // Build the IDOCTYPE_READ_COMPLETE import-parameter struct for sap_rfc_invoke.
    {"sap_idoc_params",
     "(idoctyp, cimtyp := '', version := '4') AS "
     "struct_pack(\"PI_IDOCTYP\" := idoctyp, \"PI_CIMTYP\" := cimtyp, \"PI_VERSION\" := version)"},
    {nullptr, nullptr}};

static const DefaultTableMacro IDOC_TABLE_MACROS[] = {
    // Fetch + normalize a segment dictionary (SPEC B4 schema) from a live system.
    // `params` must be a struct with PI_IDOCTYP/PI_CIMTYP/PI_VERSION (use
    // sap_idoc_params). Struct fields are read with bracket access so they are not
    // mis-parsed as table.column references.
    {DEFAULT_SCHEMA,
     "sap_idoc_dictionary",
     {"params", nullptr},
     {{nullptr, nullptr}},
     "WITH raw AS (SELECT PE_HEADER, PT_FIELDS, PT_SEGMENTS "
     "             FROM sap_rfc_invoke('IDOCTYPE_READ_COMPLETE', params)), "
     "     segs AS (SELECT s.SEGMENTTYP AS seg, s.SEGMENTDEF AS segdef, s.MUSTFL = 'X' AS mustfl "
     "              FROM raw, UNNEST(PT_SEGMENTS) AS t(s)), "
     // #36: the segment structures store every field as CHAR, so the decimals of a
     // DEC/CURR/QUAN field live on its domain (DD01L). One constant read of all
     // decimal domains (~1500 rows on A4H) -- a per-field filter cannot be built
     // here, since sap_read_table's arguments must be constant at bind time.
     "     dom AS (SELECT DOMNAME AS domname, CAST(DECIMALS AS INTEGER) AS decimals "
     "             FROM sap_read_table('DD01L', FILTER='AS4LOCAL = ''A'' AND DATATYPE IN (''DEC'',''CURR'',''QUAN'')', "
     "                                 COLUMNS=['DOMNAME', 'DECIMALS'])) "
     "SELECT params['PI_IDOCTYP'] AS idoctyp, params['PI_CIMTYP'] AS cimtyp, "
     "       (SELECT PE_HEADER.RELEASED FROM raw) AS release, "
     "       f.SEGMENTTYP AS segnam, "
     "       (SELECT segdef FROM segs WHERE seg = f.SEGMENTTYP LIMIT 1) AS segdef, "
     "       CAST(f.FIELD_POS AS INTEGER) AS field_pos, f.FIELDNAME AS field_name, "
     "       CAST(f.BYTE_FIRST AS INTEGER) AS \"offset\", CAST(f.EXTLEN AS INTEGER) AS length, "
     "       f.DATATYPE AS datatype, f.ROLLNAME AS data_element, f.DESCRP AS description, "
     "       coalesce((SELECT mustfl FROM segs WHERE seg = f.SEGMENTTYP LIMIT 1), false) AS mandatory, "
     "       CASE WHEN f.DATATYPE IN ('DEC', 'CURR', 'QUAN') "
     "            THEN (SELECT decimals FROM dom WHERE dom.domname = f.DOMNAME) END AS decimals "
     "FROM raw, UNNEST(PT_FIELDS) AS t(f) ORDER BY segnam, field_pos"},
    // #36: the segment tree. One row per segment of the (extended) type, in SAP's
    // order (nr), with its parent, level, occurrences and mandatory flag.
    {DEFAULT_SCHEMA,
     "sap_idoc_structure",
     {"params", nullptr},
     {{nullptr, nullptr}},
     "WITH raw AS (SELECT PE_HEADER, PT_SEGMENTS "
     "             FROM sap_rfc_invoke('IDOCTYPE_READ_COMPLETE', params)) "
     "SELECT params['PI_IDOCTYP'] AS idoctyp, params['PI_CIMTYP'] AS cimtyp, "
     "       (SELECT PE_HEADER.RELEASED FROM raw) AS release, "
     "       s.SEGMENTTYP AS segnam, s.SEGMENTDEF AS segdef, CAST(s.NR AS INTEGER) AS nr, "
     "       s.PARSEG AS parseg, CAST(s.HLEVEL AS INTEGER) AS hlevel, s.MUSTFL = 'X' AS mandatory, "
     "       CAST(s.OCCMIN AS BIGINT) AS occmin, CAST(s.OCCMAX AS BIGINT) AS occmax "
     "FROM raw, UNNEST(PT_SEGMENTS) AS t(s) ORDER BY nr"},
    // #36: structural problems of a segment structure relation (file or table), one row
    // each; empty = sound. Offline, no RFC.
    {DEFAULT_SCHEMA,
     "sap_idoc_structure_validate",
     {"src", nullptr},
     {{nullptr, nullptr}},
     "WITH RECURSIVE s AS (SELECT segnam, coalesce(parseg, '') AS parseg, CAST(hlevel AS INTEGER) AS hlevel, "
     "                            CAST(occmin AS BIGINT) AS occmin, CAST(occmax AS BIGINT) AS occmax "
     "                     FROM query_table(src)), "
     "     names AS (SELECT DISTINCT segnam, hlevel FROM s), "
     "     walk(start, cur, depth) AS ( "
     "       SELECT segnam, parseg, 1 FROM s WHERE parseg <> '' "
     "       UNION "
     "       SELECT w.start, p.parseg, w.depth + 1 FROM walk w JOIN s p ON p.segnam = w.cur "
     "       WHERE p.parseg <> '' AND w.depth <= (SELECT count(*) FROM s)), "
     "     problems AS ( "
     "       SELECT segnam, 'duplicate segment' AS problem FROM s GROUP BY segnam HAVING count(*) > 1 "
     "       UNION ALL SELECT segnam, 'unknown parent' FROM s "
     "                 WHERE parseg <> '' AND parseg NOT IN (SELECT segnam FROM names) "
     "       UNION ALL SELECT segnam, 'occmin > occmax' FROM s WHERE occmin > occmax "
     "       UNION ALL SELECT s.segnam, 'hlevel is not the parent''s + 1' FROM s JOIN names p ON p.segnam = s.parseg "
     "                 WHERE s.hlevel <> p.hlevel + 1 "
     "       UNION ALL SELECT start, 'parent cycle' FROM walk WHERE cur = start) "
     "SELECT DISTINCT segnam, problem FROM problems ORDER BY segnam, problem"},
    // #37: SEGNUM / PSGNUM / HLEVEL of each segment, from the structure. `rel` is a table
    // (or file) with document_key, ord (order within the document) and segnam; every
    // other column passes through. PSGNUM is the nearest earlier segment of the parent's
    // type in the same document.
    {DEFAULT_SCHEMA,
     "sap_idoc_number",
     {"rel", "structure", nullptr},
     {{nullptr, nullptr}},
     "WITH s0 AS (SELECT *, row_number() OVER (PARTITION BY document_key ORDER BY ord) AS __segnum "
     "            FROM query_table(rel)), "
     "     st AS (SELECT DISTINCT segnam AS __seg, coalesce(parseg, '') AS __parseg, "
     "                   CAST(hlevel AS INTEGER) AS __hlevel FROM query_table(structure)), "
     "     j AS (SELECT s0.*, st.__parseg, st.__hlevel FROM s0 LEFT JOIN st ON st.__seg = s0.segnam), "
     "     par AS (SELECT c.document_key AS __dk, c.__segnum AS __sn, max(p.__segnum) AS __psg "
     "             FROM j c JOIN j p ON p.document_key = c.document_key AND p.segnam = c.__parseg "
     "                              AND p.__segnum < c.__segnum "
     "             WHERE c.__parseg <> '' GROUP BY ALL) "
     "SELECT COLUMNS(c -> c NOT IN ('__segnum', '__parseg', '__hlevel', '__dk', '__sn', '__psg', "
     "                              'segnum', 'psgnum', 'hlevel')), "
     "       CAST(j.__segnum AS INTEGER) AS segnum, "
     "       CAST(CASE WHEN j.__hlevel IS NULL "
     "                 THEN error('sap_idoc_number: document ' || j.document_key || ': segment ' || j.segnam || "
     "                            ' is not in the structure') "
     "                 WHEN j.__parseg = '' THEN 0 "
     "                 ELSE coalesce(par.__psg, error('sap_idoc_number: document ' || j.document_key || "
     "                      ': segment ' || j.segnam || ' (position ' || j.__segnum || ') comes before its parent ' "
     "                      || j.__parseg)) END AS INTEGER) AS psgnum, "
     "       j.__hlevel AS hlevel "
     "FROM j LEFT JOIN par ON par.__dk = j.document_key AND par.__sn = j.__segnum "
     "ORDER BY j.document_key, j.__segnum"},
    // #39: decode a table of records (sap_idoc_read_raw shape) by name.
    {DEFAULT_SCHEMA,
     "sap_idoc_decode_fields",
     {"rel", "dict", nullptr},
     {{"encoding", "'utf-8'"}, {nullptr, nullptr}},
     "SELECT * FROM sap_idoc_decode_records((SELECT * FROM query_table(rel)), dict, encoding := encoding)"},
    // #40: check IDoc records (a file, or a table with the shape of sap_idoc_read_raw)
    // against the segment structure and the dictionary. One row per problem; empty = sound.
    // A mandatory child is checked under every instance of its parent (or once per document
    // for a top-level segment); data_outside_fields scans SDATA for characters no field covers.
    {DEFAULT_SCHEMA,
     "sap_idoc_validate",
     {"rel", "structure", "dict", nullptr},
     {{"encoding", "'utf-8'"}, {nullptr, nullptr}},
     "WITH recs AS ( "
     "  SELECT document_key, record_index, record_type, raw_record "
     "  FROM query(CASE WHEN rel LIKE '%/%' OR rel ILIKE '%.idoc' OR rel ILIKE '%.txt' OR rel ILIKE '%.dat' "
     "                  THEN 'SELECT * FROM sap_idoc_read_raw(''' || replace(rel, '''', '''''') || ''')' "
     "                  ELSE 'SELECT * FROM ' || rel END)), "
     "ctl AS ( "
     "  SELECT document_key, f.mandt, f.docnum, f.idoctyp, f.cimtyp "
     "  FROM (SELECT document_key, sap_idoc_control_fields(raw_record, encoding) AS f "
     "        FROM recs WHERE record_type IN ('C', 'control'))), "
     "dat AS ( "
     "  SELECT document_key, record_index, f.segnam, f.mandt, f.docnum, f.sdata, "
     "         TRY_CAST(trim(f.segnum) AS INTEGER) AS segnum, TRY_CAST(trim(f.psgnum) AS INTEGER) AS psgnum, "
     "         TRY_CAST(trim(f.hlevel) AS INTEGER) AS hlevel, "
     "         row_number() OVER (PARTITION BY document_key ORDER BY record_index) AS pos "
     "  FROM (SELECT document_key, record_index, sap_idoc_data_fields(raw_record, encoding) AS f "
     "        FROM recs WHERE record_type IN ('D', 'data'))), "
     "st AS ( "
     "  SELECT segnam, coalesce(parseg, '') AS parseg, CAST(hlevel AS INTEGER) AS hlevel, "
     "         CAST(mandatory AS BOOLEAN) AS mandatory, CAST(occmin AS BIGINT) AS occmin, "
     "         CAST(occmax AS BIGINT) AS occmax, coalesce(idoctyp, '') AS idoctyp, coalesce(cimtyp, '') AS cimtyp "
     "  FROM query_table(structure)), "
     "types AS (SELECT DISTINCT idoctyp, cimtyp FROM st), "
     "dict AS ( "
     "  SELECT d.segnam, d.field_name, CAST(d.\"offset\" AS INTEGER) AS off, CAST(d.length AS INTEGER) AS len, "
     "         upper(coalesce(d.datatype, '')) AS datatype, TRY_CAST(d.decimals AS INTEGER) AS decimals "
     "  FROM (SELECT * FROM query_table(dict) UNION ALL BY NAME SELECT NULL::INTEGER AS decimals WHERE false) d), "
     "docs AS (SELECT DISTINCT document_key FROM recs), "
     "j AS (SELECT dat.*, st.parseg, st.hlevel AS st_hlevel, st.occmax, st.segnam IS NOT NULL AS known "
     "      FROM dat LEFT JOIN st USING (segnam)), "
     "vals AS ( "
     "  SELECT j.document_key, j.segnum, j.segnam, d.field_name, d.datatype, d.decimals, "
     "         trim(substr(j.sdata, d.off + 1, d.len)) AS v "
     "  FROM j JOIN dict d USING (segnam)), "
     "problems AS ( "
     "  SELECT document_key, segnum, segnam, NULL AS field_name, 'unknown_segment' AS rule, "
     "         'segment ' || segnam || ' is not in the structure' AS message "
     "  FROM j WHERE NOT known "
     "  UNION ALL "
     "  SELECT document_key, segnum, segnam, NULL, 'wrong_hlevel', "
     "         'HLEVEL ' || hlevel || ', the structure says ' || st_hlevel "
     "  FROM j WHERE known AND hlevel IS DISTINCT FROM st_hlevel "
     "  UNION ALL "
     "  SELECT c.document_key, c.segnum, c.segnam, NULL, 'wrong_parent', "
     "         CASE WHEN c.parseg = '' THEN 'PSGNUM ' || c.psgnum || ', but ' || c.segnam || ' has no parent' "
     "              ELSE 'PSGNUM ' || coalesce(c.psgnum::VARCHAR, '?') || ' is ' || coalesce(p.segnam, 'no segment') || "
     "                   ', the parent must be ' || c.parseg END "
     "  FROM j c LEFT JOIN dat p ON p.document_key = c.document_key AND p.segnum = c.psgnum "
     "  WHERE c.known AND CASE WHEN c.parseg = '' THEN coalesce(c.psgnum, 0) <> 0 "
     "                         ELSE p.segnam IS DISTINCT FROM c.parseg END "
     "  UNION ALL "
     "  SELECT document_key, max(segnum), segnam, NULL, 'too_many', "
     "         count(*) || ' x ' || segnam || ' under one parent, at most ' || any_value(occmax) "
     "  FROM j WHERE known GROUP BY document_key, psgnum, segnam HAVING count(*) > any_value(occmax) "
     "  UNION ALL "
     "  SELECT inst.document_key, NULL, ch.segnam, NULL, 'mandatory_missing', "
     "         'mandatory segment ' || ch.segnam || ' is missing' || "
     "         CASE WHEN ch.parseg = '' THEN '' ELSE ' under ' || ch.parseg || ' #' || inst.segnum END "
     "  FROM (SELECT document_key, segnam, segnum FROM dat "
     "        UNION ALL SELECT document_key, '', 0 FROM docs) inst "
     "  JOIN st ch ON ch.parseg = inst.segnam AND ch.mandatory "
     "  WHERE (SELECT count(*) FROM dat k WHERE k.document_key = inst.document_key AND k.segnam = ch.segnam "
     "           AND (ch.parseg = '' OR k.psgnum = inst.segnum)) < greatest(ch.occmin, 1) "
     "  UNION ALL "
     "  SELECT document_key, segnum, segnam, NULL, 'segnum_not_canonical', "
     "         'SEGNUM ' || coalesce(segnum::VARCHAR, '?') || ' at position ' || pos "
     "  FROM dat WHERE segnum IS DISTINCT FROM pos "
     "  UNION ALL "
     "  SELECT d.document_key, d.segnum, d.segnam, NULL, 'docnum_mismatch', "
     "         'DOCNUM ' || d.docnum || ', the control record says ' || c.docnum "
     "  FROM dat d JOIN ctl c USING (document_key) "
     "  WHERE ltrim(trim(d.docnum), '0') <> ltrim(trim(c.docnum), '0') "
     "  UNION ALL "
     "  SELECT d.document_key, d.segnum, d.segnam, NULL, 'mandt_mismatch', "
     "         'MANDT ' || d.mandt || ', the control record says ' || c.mandt "
     "  FROM dat d JOIN ctl c USING (document_key) WHERE d.mandt <> c.mandt "
     "  UNION ALL "
     "  SELECT c.document_key, NULL, NULL, NULL, 'idoctyp_mismatch', "
     "         'IDOCTYP ' || c.idoctyp || ', the structure is for ' || (SELECT string_agg(DISTINCT idoctyp, ',') FROM types) "
     "  FROM ctl c WHERE (SELECT count(*) FROM types) > 0 AND c.idoctyp NOT IN (SELECT idoctyp FROM types) "
     "  UNION ALL "
     "  SELECT c.document_key, NULL, NULL, NULL, 'cimtyp_mismatch', "
     "         'CIMTYP ' || c.cimtyp || ', the structure is for ' || (SELECT string_agg(DISTINCT cimtyp, ',') FROM types) "
     "  FROM ctl c WHERE (SELECT count(*) FROM types) > 0 AND c.cimtyp NOT IN (SELECT cimtyp FROM types) "
     "  UNION ALL "
     "  SELECT document_key, NULL, NULL, NULL, 'no_control_record', 'the document has no control record' "
     "  FROM docs WHERE document_key NOT IN (SELECT document_key FROM ctl) "
     "  UNION ALL "
     "  SELECT document_key, segnum, segnam, field_name, 'numc_invalid', '''' || v || ''' is not a NUMC value' "
     "  FROM vals WHERE datatype = 'NUMC' AND v <> '' AND NOT regexp_full_match(v, '[0-9]+') "
     "  UNION ALL "
     "  SELECT document_key, segnum, segnam, field_name, 'dats_invalid', '''' || v || ''' is not a date (YYYYMMDD)' "
     "  FROM vals WHERE datatype = 'DATS' AND v <> '' AND v <> '00000000' "
     "    AND (NOT regexp_full_match(v, '[0-9]{8}') OR try_strptime(v, '%Y%m%d') IS NULL) "
     "  UNION ALL "
     "  SELECT document_key, segnum, segnam, field_name, 'tims_invalid', '''' || v || ''' is not a time (HHMMSS)' "
     "  FROM vals WHERE datatype = 'TIMS' AND v <> '' "
     "    AND (NOT regexp_full_match(v, '[0-9]{6}') OR try_strptime(v, '%H%M%S') IS NULL) "
     "  UNION ALL "
     "  SELECT document_key, segnum, segnam, field_name, 'dec_invalid', "
     "         '''' || v || ''' is not a number' || coalesce(' with at most ' || decimals || ' decimals', '') "
     "  FROM vals WHERE datatype IN ('DEC', 'CURR', 'QUAN') AND v <> '' "
     "    AND (NOT regexp_full_match(v, '[+-]?([0-9]+(\\.[0-9]*)?|\\.[0-9]+)-?') "
     "         OR (decimals IS NOT NULL AND length(regexp_extract(v, '\\.([0-9]*)', 1)) > decimals)) "
     "  UNION ALL "
     "  SELECT j.document_key, j.segnum, j.segnam, NULL, 'data_outside_fields', "
     "         'non-blank characters at SDATA position ' || min(p.i) || ' outside every field' "
     "  FROM j, range(1, 1001) p(i) "
     "  WHERE j.known AND substr(j.sdata, p.i, 1) NOT IN (' ', '') "
     "    AND NOT EXISTS (SELECT 1 FROM dict d WHERE d.segnam = j.segnam AND p.i > d.off AND p.i <= d.off + d.len) "
     "  GROUP BY j.document_key, j.segnum, j.segnam) "
     "SELECT document_key, segnum, segnam, field_name, rule, 'error' AS severity, message "
     "FROM problems ORDER BY document_key, segnum NULLS FIRST, rule "},
    {nullptr, nullptr, {nullptr}, {{nullptr, nullptr}}, nullptr}};

namespace {

// CreateInternalMacroInfo / CreateTableMacroInfo build the info but leave
// `descriptions` empty, which is why macros normally arrive undocumented even though
// CreateMacroInfo derives from CreateFunctionInfo like everything else. Pushing the
// description on before registering is all that is needed.
//
// parameter_names is deliberately NOT set: a macro already reports its real parameter
// names, and a non-empty parameter_names would replace the whole list.
FunctionDescription MacroDoc(string description, vector<string> examples) {
	FunctionDescription d;
	d.description = std::move(description);
	d.examples = std::move(examples);
	d.categories = {"sap", "idoc"};
	return d;
}

} // namespace

void RegisterIdocMacros(ExtensionLoader &loader) {
	// Descriptions restate the header comment above, which is where the two-macro
	// split is explained.
	const char *scalar_docs[] = {
	    "Build the IDOCTYPE_READ_COMPLETE import-parameter struct that sap_idoc_dictionary passes to "
	    "sap_rfc_invoke. Separate from sap_idoc_dictionary because sap_rfc_invoke executes the RFC at "
	    "BIND time, so its argument must already be constant there; calling this with literals folds to "
	    "one."};
	const char *scalar_examples[] = {"sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01')"};
	for (idx_t i = 0; IDOC_SCALAR_MACROS[i].name != nullptr; i++) {
		auto info = duckdb_compat::ScalarMacroInfo(DEFAULT_SCHEMA, IDOC_SCALAR_MACROS[i].name,
		                                           IDOC_SCALAR_MACROS[i].definition);
		info->descriptions.push_back(MacroDoc(scalar_docs[i], {scalar_examples[i]}));
		loader.RegisterFunction(*info);
	}

	const char *table_docs[] = {
	    "Fetch and normalise a segment dictionary (SPEC B4 schema: segnam, field_pos, field_name, offset, "
	    "length, datatype) from a live SAP system over erpl_rfc. 'params' must be a struct carrying "
	    "PI_IDOCTYP/PI_CIMTYP/PI_VERSION -- build it with sap_idoc_params. Requires erpl_rfc to be loaded; "
	    "on a SAP-less host use a persisted dictionary file instead. 'mandatory' is the segment's flag; "
	    "'decimals' (DEC/CURR/QUAN only) is the field's domain's, so typed := true returns DECIMAL.",
	    "Fetch the segment structure of an IDoc type (basic, or extended with cimtyp) from a live SAP system "
	    "over erpl_rfc: one row per segment -- idoctyp, cimtyp, release, segnam, segdef, nr, parseg, hlevel, "
	    "mandatory, occmin, occmax. The tree sap_idoc_number and sap_idoc_validate work from; persist it to "
	    "Parquet or CSV for offline use. Requires erpl_rfc.",
	    "Validate a segment structure relation (a file or a table, e.g. one persisted from "
	    "sap_idoc_structure): one row per problem -- duplicate segment, unknown parent, parent cycle, "
	    "occmin > occmax, hlevel is not the parent's + 1. An empty result means the structure is sound. "
	    "Offline; no SAP needed.",
	    "Number the segments of IDocs from the segment structure: rel (a table or file) has document_key, "
	    "ord (the order within the document) and segnam; the result adds segnum (1..n), psgnum (the nearest "
	    "earlier segment of the parent's type, 0 for a root) and hlevel (from the structure), and keeps every "
	    "other column. A segment before its parent, or one not in the structure, is an error naming the "
	    "document. Offline.",
	    "Decode every field of every data record in a table or file of IDoc records (the shape of "
	    "sap_idoc_read_raw: document_key, record_type, raw_record -- e.g. records built in SQL, or EDID4 "
	    "rows from sap_idoc_sap_records) into the long rows sap_idoc_read_fields returns: document_key, "
	    "segnum, psgnum, hlevel, segnam, field_pos, field_name, datatype, value. encoding as for the readers.",
	    "Validate IDoc records before sending: rel is an IDoc file or a table with the shape of "
	    "sap_idoc_read_raw, checked against the segment structure (sap_idoc_structure) and the dictionary. "
	    "One row per problem -- document_key, segnum, segnam, field_name, rule, severity, message -- empty "
	    "means sound. Rules: unknown_segment, wrong_parent, wrong_hlevel, too_many, mandatory_missing, "
	    "segnum_not_canonical, docnum_mismatch, mandt_mismatch, idoctyp_mismatch, cimtyp_mismatch, "
	    "no_control_record, numc_invalid, dats_invalid, tims_invalid, dec_invalid, data_outside_fields. "
	    "Business rules are SQL joins of your own. Offline."};
	const char *table_examples[] = {
	    "SELECT * FROM sap_idoc_dictionary(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01'));",
	    "SELECT * FROM sap_idoc_structure(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01', cimtyp := 'ZFLBOOK01X'));",
	    "SELECT * FROM sap_idoc_structure_validate('flight.structure.parquet');",
	    "SELECT * FROM sap_idoc_number('segments', 'flight.structure.parquet');",
	    "SELECT * FROM sap_idoc_decode_fields('stored_records', 'flight.dict.parquet');",
	    "SELECT * FROM sap_idoc_validate('outbound', 'flight.structure.parquet', 'flight.dict.parquet');"};
	for (idx_t i = 0; IDOC_TABLE_MACROS[i].name != nullptr; i++) {
		auto info = DefaultTableFunctionGenerator::CreateTableMacroInfo(IDOC_TABLE_MACROS[i]);
		info->descriptions.push_back(MacroDoc(table_docs[i], {table_examples[i]}));
		loader.RegisterFunction(*info);
	}
}

} // namespace duckdb
