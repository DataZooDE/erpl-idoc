#include "duckdb.hpp"
#include "duckdb/catalog/default/default_functions.hpp"
#include "duckdb/catalog/default/default_table_functions.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include "idoc_functions.hpp"
#include "idoc_doc.hpp"
#include "idoc_source_sql.hpp"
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
    // #41: one constant filter for the SAP-side readers. It carries the WHERE clauses
    // already built, because sap_read_table / sap_rfc_invoke need them as constants at
    // bind time; built from literals here, they fold to one.
    {"sap_idoc_sap_filter",
     "(mestyp := '', since := NULL, exclusive := false, docnum_from := '', docnum_to := '') AS "
     "struct_pack( "
     "  mestyp := mestyp, since := CAST(since AS TIMESTAMP), exclusive := coalesce(exclusive, false), "
     "  docnum_from := CASE WHEN coalesce(docnum_from, '') = '' THEN '' ELSE lpad(docnum_from, 16, '0') END, "
     "  docnum_to := CASE WHEN coalesce(docnum_to, '') = '' THEN '' ELSE lpad(docnum_to, 16, '0') END, "
     "  edidc_where := CASE WHEN coalesce(mestyp, '') = '' AND since IS NULL AND coalesce(docnum_from, '') = '' AND coalesce(docnum_to, '') = '' "
     "    THEN error('sap_idoc_sap_filter: give mestyp, since or a docnum range') "
     "    ELSE concat_ws(' AND ', "
     "      CASE WHEN coalesce(mestyp, '') <> '' THEN 'MESTYP EQ ''' || replace(mestyp, '''', '') || '''' END, "
     "      CASE WHEN since IS NOT NULL THEN "
     "        '( UPDDAT GT ''' || strftime(CAST(since AS TIMESTAMP), '%Y%m%d') || ''' OR ( UPDDAT EQ ''' || "
     "        strftime(CAST(since AS TIMESTAMP), '%Y%m%d') || ''' AND UPDTIM ' || CASE WHEN exclusive THEN 'GT' ELSE 'GE' END || "
     "        ' ''' || strftime(CAST(since AS TIMESTAMP), '%H%M%S') || ''' ) )' END, "
     "      CASE WHEN coalesce(docnum_from, '') <> '' THEN 'DOCNUM GE ''' || lpad(replace(docnum_from, '''', ''), 16, '0') || '''' END, "
     "      CASE WHEN coalesce(docnum_to, '') <> '' THEN 'DOCNUM LE ''' || lpad(replace(docnum_to, '''', ''), 16, '0') || '''' END) END, "
     "  edids_where := concat_ws(' AND ', "
     "      CASE WHEN coalesce(docnum_from, '') <> '' THEN 'DOCNUM GE ''' || lpad(replace(docnum_from, '''', ''), 16, '0') || '''' END, "
     "      CASE WHEN coalesce(docnum_to, '') <> '' THEN 'DOCNUM LE ''' || lpad(replace(docnum_to, '''', ''), 16, '0') || '''' END, "
     "      CASE WHEN since IS NOT NULL THEN 'LOGDAT GE ''' || strftime(CAST(since AS TIMESTAMP), '%Y%m%d') || '''' END), "
     "  edid4_where := concat_ws(' AND ', "
     "      CASE WHEN coalesce(docnum_from, '') <> '' THEN 'DOCNUM GE ''' || lpad(replace(docnum_from, '''', ''), 16, '0') || '''' END, "
     "      CASE WHEN coalesce(docnum_to, '') <> '' THEN 'DOCNUM LE ''' || lpad(replace(docnum_to, '''', ''), 16, '0') || '''' END)) "},
    // The SQL for a relation argument: a file path goes to its reader by extension (a record
    // source with an unknown extension, or a glob, is an IDoc file), anything else is a table or
    // view name. query_table() cannot be used: it parses a path with a dot in a directory name
    // as catalog.schema.table.
    {nullptr, nullptr}};

static const DefaultTableMacro IDOC_TABLE_MACROS[] = {
    // Fetch + normalize a segment dictionary (SPEC B4 schema) from a live system.
    // `params` must be a struct with PI_IDOCTYP/PI_CIMTYP/PI_VERSION (use
    // sap_idoc_params). Struct fields are read with bracket access so they are not
    // mis-parsed as table.column references.
    {DEFAULT_SCHEMA,
     "sap_idoc_dictionary",
     {"params", nullptr},
     {{"secret", "''"}, {nullptr, nullptr}},
     "WITH raw AS (SELECT PE_HEADER, PT_FIELDS, PT_SEGMENTS "
     "             FROM sap_rfc_invoke('IDOCTYPE_READ_COMPLETE', params, secret := coalesce(secret, ''))), "
     "     segs AS (SELECT s.SEGMENTTYP AS seg, s.SEGMENTDEF AS segdef, "
     // the same rule as sap_idoc_structure: a group's head is mandatory when its group is
     "                     CASE WHEN s.PARFLG = 'X' THEN s.GRP_MUSTFL ELSE s.MUSTFL END = 'X' AS mustfl "
     "              FROM raw, UNNEST(PT_SEGMENTS) AS t(s)), "
     // #36: the segment structures store every field as CHAR, so the decimals of a
     // DEC/CURR/QUAN field live on its domain (DD01L). One constant read of all
     // decimal domains (~1500 rows on A4H) -- a per-field filter cannot be built
     // here, since sap_read_table's arguments must be constant at bind time.
     "     dom AS (SELECT DOMNAME AS domname, CAST(DECIMALS AS INTEGER) AS decimals "
     "             FROM sap_read_table('DD01L', FILTER='AS4LOCAL = ''A'' AND DATATYPE IN (''DEC'',''CURR'',''QUAN'')', "
     "                                 COLUMNS=['DOMNAME', 'DECIMALS'], SECRET := coalesce(secret, ''))) "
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
     {{"secret", "''"}, {nullptr, nullptr}},
     "WITH raw AS (SELECT PE_HEADER, PT_SEGMENTS "
     "             FROM sap_rfc_invoke('IDOCTYPE_READ_COMPLETE', params, secret := coalesce(secret, ''))) "
     "SELECT params['PI_IDOCTYP'] AS idoctyp, params['PI_CIMTYP'] AS cimtyp, "
     "       (SELECT PE_HEADER.RELEASED FROM raw) AS release, "
     "       s.SEGMENTTYP AS segnam, s.SEGMENTDEF AS segdef, CAST(s.NR AS INTEGER) AS nr, "
     "       s.PARSEG AS parseg, CAST(s.HLEVEL AS INTEGER) AS hlevel, "
     // A segment that heads a group (PARFLG) is once per group; how often the group repeats and
     // whether it is mandatory are GRP_*, which is what IDOCSYN and the IDoc syntax check use.
     "       CASE WHEN s.PARFLG = 'X' THEN s.GRP_MUSTFL ELSE s.MUSTFL END = 'X' AS mandatory, "
     "       CAST(CASE WHEN s.PARFLG = 'X' THEN s.GRP_OCCMIN ELSE s.OCCMIN END AS BIGINT) AS occmin, "
     "       CAST(CASE WHEN s.PARFLG = 'X' THEN s.GRP_OCCMAX ELSE s.OCCMAX END AS BIGINT) AS occmax "
     "FROM raw, UNNEST(PT_SEGMENTS) AS t(s) ORDER BY nr"},
    // #36: structural problems of a segment structure relation (file or table), one row
    // each; empty = sound. Offline, no RFC.
    {DEFAULT_SCHEMA,
     "sap_idoc_structure_validate",
     {"src", nullptr},
     {{nullptr, nullptr}},
     "WITH RECURSIVE s AS (SELECT segnam, coalesce(parseg, '') AS parseg, CAST(hlevel AS INTEGER) AS hlevel, "
     "                            CAST(occmin AS BIGINT) AS occmin, CAST(occmax AS BIGINT) AS occmax "
     "                     FROM query(__erpl_idoc_source_sql(src, false))), "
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
     // The numbers are computed on the keys alone (document_key, ord, segnam) and joined back to the
     // user's rows: carrying every column -- a segment's 1000-character SDATA -- through the window,
     // the joins and a final sort held ~14 GB for 3.6M segments (perf plan phase 4). Rows come in
     // no particular order; ORDER BY document_key, segnum where it matters.
     // #65: the keys are checked here, in the row number every later step needs, so a bad key is
     // reported as such -- never numbered by physical row order or mistaken for an orphan.
     // The source is read twice -- its keys for the numbers, then its rows to attach them to: one
     // CTE used twice would be materialized, every column of every row in memory.
     "WITH k AS (SELECT document_key AS __dk, ord AS __ord, segnam AS __segnam, "
     "                  CASE WHEN document_key IS NULL "
     "                       THEN error('sap_idoc_number: segment ' || segnam || ' has no document_key (NULL)') "
     "                       WHEN ord IS NULL "
     "                       THEN error('sap_idoc_number: document ' || document_key || ': segment ' || segnam "
     "                                  || ' has no ord (NULL)') "
     "                       WHEN count(*) OVER (PARTITION BY document_key, ord) > 1 "
     "                       THEN error('sap_idoc_number: document ' || document_key || ': ord ' || ord "
     "                                  || ' is given to ' || count(*) OVER (PARTITION BY document_key, ord) "
     "                                  || ' segments; ord must be unique within a document') "
     "                       ELSE row_number() OVER (PARTITION BY document_key ORDER BY ord) END AS __segnum "
     "           FROM query(__erpl_idoc_source_sql(rel, false))), "
     "     st AS (SELECT DISTINCT segnam AS __seg, coalesce(parseg, '') AS __parseg, "
     "                   CAST(hlevel AS INTEGER) AS __hlevel FROM query(__erpl_idoc_source_sql(structure, false))), "
     "     j AS (SELECT k.*, st.__parseg, st.__hlevel FROM k LEFT JOIN st ON st.__seg = k.__segnam), "
     // the nearest earlier segment of the parent's type: one ASOF LEFT JOIN over all segments,
     // O(n log n) -- pairing every child with every earlier parent was quadratic in a large document,
     // and a separate join back to the parents misled DuckDB's estimates (perf plan phase 4)
     "     nums AS ( "
     "       SELECT j.__dk, j.__ord, CAST(j.__segnum AS INTEGER) AS __n_segnum, "
     "              CAST(CASE WHEN j.__hlevel IS NULL "
     "                        THEN error('sap_idoc_number: document ' || j.__dk || ': segment ' || j.__segnam || "
     "                                   ' is not in the structure') "
     "                        WHEN j.__parseg = '' THEN 0 "
     "                        ELSE coalesce(p.__psg, error('sap_idoc_number: document ' || j.__dk || "
     "                             ': segment ' || j.__segnam || ' (position ' || j.__segnum || ') comes before its parent ' "
     "                             || j.__parseg)) END AS INTEGER) AS __n_psgnum, "
     "              j.__hlevel AS __n_hlevel "
     "       FROM j ASOF LEFT JOIN (SELECT __dk AS __pdk, __segnam AS __pseg, __segnum AS __psg FROM j) p "
     "         ON p.__pdk = j.__dk AND p.__pseg = j.__parseg AND p.__psg < j.__segnum) "
"SELECT s0.*, nums.__n_segnum AS segnum, nums.__n_psgnum AS psgnum, nums.__n_hlevel AS hlevel "
     "FROM (SELECT * EXCLUDE (segnum, psgnum, hlevel) "
     "      FROM (SELECT * FROM query(__erpl_idoc_source_sql(rel, false)) UNION ALL BY NAME "
     "            SELECT NULL AS segnum, NULL AS psgnum, NULL AS hlevel WHERE false)) s0 "
     "JOIN nums ON nums.__dk = s0.document_key AND nums.__ord = s0.ord"},
    // #39: decode a table of records (sap_idoc_read_raw shape) by name. R1: the relation's other
    // columns follow the nine decoded ones; a file, glob or LIST is read with its filename.
    {DEFAULT_SCHEMA,
     "sap_idoc_decode_fields",
     {"rel", "dict", nullptr},
     {{"encoding", "'utf-8'"}, {nullptr, nullptr}},
     "SELECT * FROM __erpl_idoc_decode_records((SELECT * FROM query(__erpl_idoc_source_sql(rel, true, true))), dict, encoding := encoding)"},
    // #40: check IDoc records (a file, or a table with the shape of sap_idoc_read_raw)
    // against the segment structure and the dictionary. One row per problem; empty = sound.
    // A mandatory child is checked under every instance of its parent (or once per document
    // for a top-level segment); data_outside_fields scans SDATA for characters no field covers.
    // #41: EDIDC, one row per IDoc.
    {DEFAULT_SCHEMA,
     "sap_idoc_sap_control",
     {"idoc_filter", nullptr},
     {{"secret", "''"}, {nullptr, nullptr}},
     "SELECT DOCNUM AS docnum, STATUS AS status, MESTYP AS mestyp, IDOCTP AS idoctyp, CIMTYP AS cimtyp, "
     "       DIRECT AS direct, MANDT AS mandt, SNDPOR AS sndpor, SNDPRT AS sndprt, SNDPRN AS sndprn, "
     "       RCVPOR AS rcvpor, RCVPRT AS rcvprt, RCVPRN AS rcvprn, "
     "       TRY_CAST(CREDAT AS DATE) AS credat, TRY_CAST(CRETIM AS TIME) AS cretim, "
     "       TRY_CAST(UPDDAT AS DATE) AS upddat, TRY_CAST(UPDTIM AS TIME) AS updtim, ARCKEY AS arckey "
     "FROM sap_read_table('EDIDC', FILTER=idoc_filter['edidc_where'], SECRET := coalesce(secret, '')) "
     "WHERE idoc_filter['since'] IS NULL "
     "   OR CASE WHEN idoc_filter['exclusive'] THEN TRY_CAST(UPDDAT AS DATE) + TRY_CAST(UPDTIM AS TIME) > idoc_filter['since'] "
     "           ELSE TRY_CAST(UPDDAT AS DATE) + TRY_CAST(UPDTIM AS TIME) >= idoc_filter['since'] END "
     "ORDER BY docnum "},
    // #41: EDIDS, the status history, message variables filled in.
    {DEFAULT_SCHEMA,
     "sap_idoc_sap_status",
     {"idoc_filter", nullptr},
     {{"secret", "''"}, {nullptr, nullptr}},
     "WITH s AS (SELECT * FROM sap_read_table('EDIDS', FILTER=idoc_filter['edids_where'], SECRET := coalesce(secret, ''))), "
     "     c AS (SELECT docnum FROM sap_idoc_sap_control(idoc_filter, secret := secret)) "
     "SELECT s.DOCNUM AS docnum, s.COUNTR AS countr, s.STATUS AS status, "
     "       TRY_CAST(s.LOGDAT AS DATE) AS logdat, TRY_CAST(s.LOGTIM AS TIME) AS logtim, "
     "       TRY_CAST(s.CREDAT AS DATE) AS credat, TRY_CAST(s.CRETIM AS TIME) AS cretim, "
     "       s.STATYP AS statyp, s.STAMID AS stamid, s.STAMNO AS stamno, s.SEGNUM AS segnum, s.SEGFLD AS segfld, "
     "       s.STAPA1 AS stapa1, s.STAPA2 AS stapa2, s.STAPA3 AS stapa3, s.STAPA4 AS stapa4, s.STATXT AS statxt, "
     "       trim(regexp_replace(regexp_replace(regexp_replace(regexp_replace( "
     "         replace(replace(replace(replace(s.STATXT, '&1', trim(s.STAPA1)), '&2', trim(s.STAPA2)), "
     "                 '&3', trim(s.STAPA3)), '&4', trim(s.STAPA4)), "
     "         '&', replace(trim(s.STAPA1), '\\', '\\\\')), '&', replace(trim(s.STAPA2), '\\', '\\\\')), "
     "         '&', replace(trim(s.STAPA3), '\\', '\\\\')), '&', replace(trim(s.STAPA4), '\\', '\\\\'))) AS message "
     "FROM s WHERE s.DOCNUM IN (SELECT docnum FROM c) "
     "ORDER BY docnum, countr "},
    // #41: EDID4 via /SAPDS/RFC_READ_TABLE2, in the sap_idoc_read_raw shape. The IDocs are the ones
    // the filter selects in EDIDC; their segments are read batch_size IDocs per call (perf plan
    // phase 6, __erpl_idoc_sap_edid4), so a large selection never goes through SAP in one piece.
    {DEFAULT_SCHEMA,
     "sap_idoc_sap_records",
     {"idoc_filter", nullptr},
     {{"batch_size", "100"}, {"secret", "''"}, {nullptr, nullptr}},
     "WITH c AS (SELECT * FROM sap_idoc_sap_control(idoc_filter, secret := secret)), "
     "     r AS (SELECT wa FROM __erpl_idoc_sap_edid4((SELECT docnum FROM c ORDER BY docnum), batch_size, secret := coalesce(secret, ''))), "
     "     seg AS ( "
     "  SELECT substr(wa, 1, 16) AS docnum, substr(wa, 17, 6) AS segnum, trim(substr(wa, 23, 30)) AS segnam, "
     "         substr(wa, 53, 6) AS psgnum, substr(wa, 59, 2) AS hlevel, substr(wa, 61) AS sdata "
     "  FROM r) "
     // the control record, from EDIDC: the IDoc is then whole, as sap_idoc_validate and a resend
     // with sap_idoc_send_records need it
     "SELECT CAST(c.docnum AS BIGINT) AS document_key, 0 AS record_index, 'C' AS record_type, "
     "       sap_idoc_encode_control({tabnam: 'EDI_DC40', mandt: c.mandt, docnum: c.docnum, status: c.status, "
     "         direct: c.direct, idoctyp: c.idoctyp, cimtyp: c.cimtyp, mestyp: c.mestyp, sndpor: c.sndpor, "
     "         sndprt: c.sndprt, sndprn: c.sndprn, rcvpor: c.rcvpor, rcvprt: c.rcvprt, rcvprn: c.rcvprn, "
     "         credat: c.credat, cretim: c.cretim, arckey: c.arckey}) AS raw_record, "
     "       c.docnum, NULL::VARCHAR AS segnam, NULL::VARCHAR AS segnum, NULL::VARCHAR AS psgnum, "
     "       NULL::VARCHAR AS hlevel, NULL::VARCHAR AS sdata "
     "FROM c "
     "UNION ALL "
     "SELECT CAST(seg.docnum AS BIGINT) AS document_key, CAST(seg.segnum AS INTEGER) AS record_index, "
     "       'D' AS record_type, "
     "       sap_idoc_encode_data_record(seg.segnam, c.mandt, CAST(seg.docnum AS BIGINT), CAST(seg.segnum AS BIGINT), "
     "                                   CAST(seg.psgnum AS BIGINT), CAST(seg.hlevel AS BIGINT), seg.sdata) AS raw_record, "
     "       seg.docnum, seg.segnam, seg.segnum, seg.psgnum, seg.hlevel, seg.sdata "
     "FROM seg JOIN c USING (docnum) "
     "ORDER BY document_key, record_index "},
    // #42: send IDocs into SAP exactly once -- one transactional unit per IDoc through
    // IDOC_INBOUND_ASYNCHRONOUS (erpl_rfc's sap_rfc_invoke_units, erpl#259). rel is a table of
    // records (the sap_idoc_read_raw shape) or an IDoc file; a 'tid' column resends a unit.
    // A bgRFC unit is sent with no_commit_check: IDOC_INBOUND_ASYNCHRONOUS commits on its own.
    {DEFAULT_SCHEMA,
     "sap_idoc_send_records",
     {"rel", nullptr},
     {{"unit", "'trfc'"}, {"queue", "NULL"}, {"confirm", "true"}, {"encoding", "'utf-8'"}, {"secret", "''"}, {nullptr, nullptr}},
     "WITH recs AS ( "
     "  SELECT *, "
     "         CASE WHEN record_type IN ('C', 'control') THEN sap_idoc_control_fields(raw_record, encoding) END AS __c, "
     "         CASE WHEN record_type IN ('D', 'data') THEN sap_idoc_data_fields(raw_record, encoding) END AS __d "
     "  FROM (SELECT * FROM query(__erpl_idoc_source_sql(rel, true)) UNION ALL BY NAME SELECT NULL::VARCHAR AS tid WHERE false)), "
     "cdoc AS (SELECT document_key AS __k, any_value(__c.docnum) AS __docnum FROM recs "
     "         WHERE __c IS NOT NULL GROUP BY document_key), "
     "docs AS ( "
     "  SELECT document_key, any_value(tid) AS tid, "
     "         list(struct_pack(\"TABNAM\" := __c.tabnam, \"MANDT\" := __c.mandt, \"DOCNUM\" := __c.docnum, \"DOCREL\" := __c.docrel, \"STATUS\" := __c.status, \"DIRECT\" := __c.direct, \"OUTMOD\" := __c.outmod, \"EXPRSS\" := __c.exprss, \"TEST\" := __c.test, \"IDOCTYP\" := __c.idoctyp, \"CIMTYP\" := __c.cimtyp, \"MESTYP\" := __c.mestyp, \"MESCOD\" := __c.mescod, \"MESFCT\" := __c.mesfct, \"STD\" := __c.std, \"STDVRS\" := __c.stdvrs, \"STDMES\" := __c.stdmes, \"SNDPOR\" := __c.sndpor, \"SNDPRT\" := __c.sndprt, \"SNDPFC\" := __c.sndpfc, \"SNDPRN\" := __c.sndprn, \"SNDSAD\" := __c.sndsad, \"SNDLAD\" := __c.sndlad, \"RCVPOR\" := __c.rcvpor, \"RCVPRT\" := __c.rcvprt, \"RCVPFC\" := __c.rcvpfc, \"RCVPRN\" := __c.rcvprn, \"RCVSAD\" := __c.rcvsad, \"RCVLAD\" := __c.rcvlad, \"CREDAT\" := CAST(try_strptime(nullif(nullif(__c.credat, ''), '00000000'), '%Y%m%d') AS DATE), \"CRETIM\" := CAST(try_strptime(nullif(__c.cretim, ''), '%H%M%S') AS TIME), \"REFINT\" := __c.refint, \"REFGRP\" := __c.refgrp, \"REFMES\" := __c.refmes, \"ARCKEY\" := __c.arckey, \"SERIAL\" := __c.serial)) FILTER (WHERE __c IS NOT NULL) AS IDOC_CONTROL_REC_40, "
     "         list(struct_pack(\"SEGNAM\" := __d.segnam, \"MANDT\" := __d.mandt, \"DOCNUM\" := coalesce(__docnum, __d.docnum), "
     "                          \"SEGNUM\" := __d.segnum, \"PSGNUM\" := __d.psgnum, \"HLEVEL\" := __d.hlevel, "
     "                          \"SDATA\" := __d.sdata) ORDER BY record_index) FILTER (WHERE __d IS NOT NULL) AS IDOC_DATA_REC_40 "
     "  FROM recs LEFT JOIN cdoc ON cdoc.__k = recs.document_key GROUP BY document_key) "
     "SELECT * FROM sap_rfc_invoke_units( "
     "  (SELECT CASE WHEN len(IDOC_CONTROL_REC_40) = 1 THEN document_key "
     "               ELSE error('sap_idoc_send_records: document ' || document_key || ' has ' "
     "                          || len(IDOC_CONTROL_REC_40) || ' control records, it needs exactly one') END AS document_key, "
     "          * EXCLUDE (document_key) FROM docs ORDER BY document_key), "
     "  'IDOC_INBOUND_ASYNCHRONOUS', unit := unit, queue := queue, confirm := confirm, "
     "  no_commit_check := CASE WHEN lower(unit) = 'bgrfc' THEN true END, secret := coalesce(secret, '')) "},
    {DEFAULT_SCHEMA,
     "sap_idoc_send",
     {"path", nullptr},
     {{"unit", "'trfc'"}, {"queue", "NULL"}, {"confirm", "true"}, {"encoding", "'utf-8'"}, {"secret", "''"}, {nullptr, nullptr}},
     "SELECT * FROM sap_idoc_send_records(path, unit := unit, queue := queue, confirm := confirm, "
     "encoding := encoding, secret := secret)"},
    // qRFC units wait in SAP's inbound queue (SMQ2, TRFCQIN) until the queue scheduler runs them -- which
    // it does only for queues registered in SMQR (QIWKTAB). A unit sent to a queue nobody registered stays
    // READY for ever and no IDoc is created; this says so. `queue` is a name or a pattern with '*'.
    // Registration patterns are matched with GLOB ('FFDWMS*'); SAP's own entries start with '%'.
    {DEFAULT_SCHEMA,
     "sap_idoc_sap_queues",
     {"queue", nullptr},
     {{"secret", "''"}, {nullptr, nullptr}},
     "WITH reg AS (SELECT trim(QNAME) AS __pattern "
     "             FROM sap_read_table('QIWKTAB', FILTER='TYPE EQ ''R''', COLUMNS=['TYPE', 'QNAME'], SECRET := coalesce(secret, '')) "
     "             WHERE NOT starts_with(trim(QNAME), '%')), "
     "     units AS (SELECT trim(QNAME) AS __q, QCOUNT AS __n, trim(QSTATE) AS __state, trim(ERRMESS) AS __err, "
     "                      TRY_CAST(TRY_STRPTIME(QRFCDATUM || QRFCUZEIT, '%Y%m%d%H%M%S') AS TIMESTAMP) AS __at "
     "               FROM sap_read_table('TRFCQIN', "
     "                      FILTER='QNAME LIKE ''' || replace(replace(queue, '''', ''), '*', '%') || '''', "
     "                      COLUMNS=['QNAME', 'QCOUNT', 'QSTATE', 'ERRMESS', 'QRFCDATUM', 'QRFCUZEIT'], SECRET := coalesce(secret, '')) "
     "               WHERE trim(QNAME) GLOB queue), "
     "     queues AS (SELECT __q, count(*) AS __units, arg_min(__state, __n) AS __state, "
     "                       arg_min(__err, __n) AS __err, min(__at) AS __first FROM units GROUP BY __q "
     "                UNION ALL "
     // a queue named exactly is reported also when nothing waits in it: is it registered?
     "                SELECT queue, 0, NULL, NULL, NULL WHERE NOT contains(queue, '*') "
     "                  AND queue NOT IN (SELECT __q FROM units)), "
     "     matched AS (SELECT q.*, (SELECT min(__pattern) FROM reg WHERE q.__q GLOB reg.__pattern) AS __reg "
     "                 FROM queues q) "
     "SELECT __q AS queue, __reg IS NOT NULL AS registered, __reg AS registration, __units AS units, "
     "       __state AS state, __first AS first_unit, nullif(__err, '') AS error, "
     "       CASE WHEN __reg IS NULL AND __units > 0 "
     "            THEN 'queue ' || __q || ' is not registered for inbound processing (SMQR): its ' || __units || "
     "                 ' unit(s) wait in SMQ2 and SAP creates no IDoc until the queue is registered in SMQR or "
     "activated in SMQ2' "
     "            WHEN __reg IS NULL "
     "            THEN 'queue ' || __q || ' is not registered for inbound processing (SMQR): units sent to it "
     "wait in SMQ2 and SAP creates no IDoc' "
     "            WHEN __state IN ('SYSFAIL', 'CPICERR', 'ARETRY', 'ANORETRY') "
     "            THEN 'queue ' || __q || ' stopped with ' || __state || coalesce(': ' || nullif(__err, ''), '') "
     "                 || ' -- correct the cause, then activate the queue in SMQ2' "
     "            WHEN __state = 'STOP' THEN 'queue ' || __q || ' was stopped by hand (SMQ2)' "
     "            WHEN __state = 'RETRY' "
     "            THEN 'queue ' || __q || ' waits for a retry' || coalesce(': ' || nullif(__err, ''), '') "
     "       END AS hint "
     "FROM matched ORDER BY __q "},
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

// __erpl_idoc_source_sql(src [, records [, filename]]): the SQL that reads a relation argument of
// the erpl_idoc macros. A file goes to its reader by extension; with records an IDoc file, a glob
// or a LIST of them goes to sap_idoc_read_raw (with filename, its filename column too, #58);
// anything else is a table or view name. C++ rather than a macro: a macro binds every CASE branch,
// so a LIST argument failed in lower(VARCHAR[]).
namespace {

void SourceSqlFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	for (idx_t row = 0; row < args.size(); row++) {
		auto src = args.data[0].GetValue(row);
		if (src.IsNull()) {
			result.SetValue(row, Value());
			continue;
		}
		bool records = args.ColumnCount() > 1 && !args.data[1].GetValue(row).IsNull() &&
		               BooleanValue::Get(args.data[1].GetValue(row));
		bool filename = args.ColumnCount() > 2 && !args.data[2].GetValue(row).IsNull() &&
		                BooleanValue::Get(args.data[2].GetValue(row));
		result.SetValue(row, Value(SourceSql(context, src, records, filename)));
	}
	if (args.size() == 1) {
		result.SetVectorType(VectorType::CONSTANT_VECTOR);
	}
}

} // namespace

void RegisterIdocMacros(ExtensionLoader &loader) {
	RegisterDocScalarFunctionSet(
	    loader, "__erpl_idoc_source_sql",
	    {ScalarFunction("__erpl_idoc_source_sql", {LogicalType::ANY}, LogicalType::VARCHAR, SourceSqlFun),
	     ScalarFunction("__erpl_idoc_source_sql", {LogicalType::ANY, LogicalType::BOOLEAN}, LogicalType::VARCHAR,
	                    SourceSqlFun),
	     ScalarFunction("__erpl_idoc_source_sql", {LogicalType::ANY, LogicalType::BOOLEAN, LogicalType::BOOLEAN},
	                    LogicalType::VARCHAR, SourceSqlFun)},
	    "Internal to the erpl_idoc macros; may change without notice. The SQL that reads a relation "
	    "argument: a file goes to its reader by "
	    "extension (with records an IDoc file, a glob or a LIST of them goes to sap_idoc_read_raw, with "
	    "filename its filename column too), anything else is taken as a table or view name.",
	    {"SELECT __erpl_idoc_source_sql('dir.v2/flight.structure.parquet')"}, {"src", "records", "filename"});

	// Descriptions restate the header comment above, which is where the two-macro
	// split is explained.
	const char *scalar_docs[] = {
	    "Build the IDOCTYPE_READ_COMPLETE import-parameter struct that sap_idoc_dictionary passes to "
	    "sap_rfc_invoke. Separate from sap_idoc_dictionary because sap_rfc_invoke executes the RFC at "
	    "BIND time, so its argument must already be constant there; calling this with literals folds to "
	    "one.",
	    "Build the one constant filter the SAP-side readers (sap_idoc_sap_control / _status / _records) take: "
	    "mestyp, since (a TIMESTAMP watermark on EDIDC's upddat + updtim; inclusive unless exclusive := true), "
	    "docnum_from / docnum_to. Give literals: the readers pass the WHERE clauses it builds to SAP at bind "
	    "time."};
	const char *scalar_examples[] = {"sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01')",
	                                 "sap_idoc_sap_filter(mestyp := 'ORDERS', since := TIMESTAMP '2026-12-01 00:00:00')"};
	for (idx_t i = 0; IDOC_SCALAR_MACROS[i].name != nullptr; i++) {
		auto info = duckdb_compat::ScalarMacroInfo(DEFAULT_SCHEMA, IDOC_SCALAR_MACROS[i].name,
		                                           IDOC_SCALAR_MACROS[i].definition);
		info->descriptions.push_back(MacroDoc(scalar_docs[i], {scalar_examples[i]}));
		loader.RegisterFunction(*info);
	}

	const char *table_docs[] = {
	    "Fetch and normalise a segment dictionary (SPEC B4 schema: segnam, field_pos, field_name, offset, "
	    "length, datatype) from a live SAP system over erpl_rfc. 'params' must be a struct carrying "
	    "PI_IDOCTYP/PI_CIMTYP/PI_VERSION -- build it with sap_idoc_params. " "secret := 'name' picks the sap_rfc secret for every call to SAP (default: erpl_rfc's default). Requires erpl_rfc to be loaded; "
	    "on a SAP-less host use a persisted dictionary file instead. 'mandatory' is the segment's flag; "
	    "'decimals' (DEC/CURR/QUAN only) is the field's domain's, so typed := true returns DECIMAL.",
	    "Fetch the segment structure of an IDoc type (basic, or extended with cimtyp) from a live SAP system "
	    "over erpl_rfc: one row per segment -- idoctyp, cimtyp, release, segnam, segdef, nr, parseg, hlevel, "
	    "mandatory, occmin, occmax. The tree sap_idoc_number and sap_idoc_validate work from; persist it to "
	    "Parquet or CSV for offline use. " "secret := 'name' picks the sap_rfc secret for every call to SAP (default: erpl_rfc's default). Requires erpl_rfc.",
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
	    "Read IDoc control records from SAP (EDIDC) over erpl_rfc: docnum, status, mestyp, idoctyp, cimtyp, "
	    "direct, mandt, partners and ports, credat/cretim, upddat/updtim (DATE/TIME) and arckey, for one "
	    "sap_idoc_sap_filter. Use since/exclusive with the high-water mark of upddat + updtim (SAP stamps it in "
	    "the system's time zone, UTC on A4H) for incremental pulls. " "secret := 'name' picks the sap_rfc secret for every call to SAP (default: erpl_rfc's default). Requires erpl_rfc.",
	    "Read the status history of IDocs from SAP (EDIDS) over erpl_rfc, for one sap_idoc_sap_filter: one row "
	    "per status record with statxt and stapa1..4 as stored, and 'message' with the variables filled in "
	    "(&1..&4 and positional &). " "secret := 'name' picks the sap_rfc secret for every call to SAP (default: erpl_rfc's default). Requires erpl_rfc.",
	    "Read IDocs from SAP over erpl_rfc, for the IDocs a sap_idoc_sap_filter selects: per IDoc its control "
	    "record (record_index 0, from EDIDC) and its data records (EDID4), read "
	    "batch_size IDocs per call (default 100), in the shape of sap_idoc_read_raw (document_key, record_index, record_type, raw_record) plus docnum, "
	    "segnam, segnum, psgnum, hlevel and sdata -- so sap_idoc_decode_fields and sap_idoc_validate read them "
	    "like a file. EDID4-SDATA is an LCHR field RFC_READ_TABLE cannot return; this uses "
	    "/SAPDS/RFC_READ_TABLE2 (ST-PI), which must exist on the system. " "secret := 'name' picks the sap_rfc secret for every call to SAP (default: erpl_rfc's default). Requires erpl_rfc.",
	    "Send IDocs into SAP exactly once: rel is a table of records (the shape of sap_idoc_read_raw) or an "
	    "IDoc file; each document goes to IDOC_INBOUND_ASYNCHRONOUS as one transactional unit (unit := "
	    "'trfc' | 'qrfc' | 'bgrfc', queue, confirm). Returns document_key, tid, unit_type, queue, status: keep "
	    "the TIDs -- a 'tid' column in rel resends with them, and SAP does not process a unit twice until it "
	    "is confirmed (sap_rfc_unit_confirm). Run sap_idoc_validate first to stop invalid IDocs. Needs a "
	    "partner profile (WE20) for the sender and message type, and erpl_rfc. " "secret := 'name' picks the sap_rfc secret for every call to SAP (default: erpl_rfc's default).",
	    "Send an IDoc file into SAP exactly once, one transactional unit per IDoc -- sap_idoc_send_records "
	    "for a path. " "secret := 'name' picks the sap_rfc secret for every call to SAP (default: erpl_rfc's default). Requires erpl_rfc.",
	    "Check SAP's qRFC inbound queues (SMQ2, table TRFCQIN) for a queue name or a pattern with '*': one row "
	    "per queue -- queue, registered (for inbound processing in SMQR, table QIWKTAB), registration (the SMQR "
	    "entry it matches), units waiting, state and error of the first unit, first_unit, and a hint when "
	    "something keeps the units from being processed. SAP keeps the units of a queue that is not registered "
	    "READY for ever and creates no IDoc: check the queue before sending with unit := 'qrfc', and after. A "
	    "queue named exactly is reported also when it is empty. " "secret := 'name' picks the sap_rfc secret for every call to SAP (default: erpl_rfc's default). Requires erpl_rfc."};
	const char *table_examples[] = {
	    "SELECT * FROM sap_idoc_dictionary(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01'));",
	    "SELECT * FROM sap_idoc_structure(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01', cimtyp := 'ZFLBOOK01X'));",
	    "SELECT * FROM sap_idoc_structure_validate('flight.structure.parquet');",
	    "SELECT * FROM sap_idoc_number('segments', 'flight.structure.parquet');",
	    "SELECT * FROM sap_idoc_decode_fields('stored_records', 'flight.dict.parquet');",
	    "SELECT * FROM sap_idoc_sap_control(sap_idoc_sap_filter(mestyp := 'ORDERS', since := TIMESTAMP "
	    "'2026-12-01 00:00:00'));",
	    "SELECT docnum, status, message FROM sap_idoc_sap_status(sap_idoc_sap_filter(docnum_from := '42', "
	    "docnum_to := '42'));",
	    "SELECT * FROM sap_idoc_sap_records(sap_idoc_sap_filter(docnum_from := '42', docnum_to := '50'), "
	    "batch_size := 100);",
	    "CREATE TABLE sent AS SELECT * FROM sap_idoc_send_records('outbound', unit := 'bgrfc', confirm := false);",
	    "SELECT * FROM sap_idoc_send('orders.idoc', unit := 'trfc');",
	    "SELECT queue, registered, units, state, hint FROM sap_idoc_sap_queues('WMS_1000');"};
	for (idx_t i = 0; IDOC_TABLE_MACROS[i].name != nullptr; i++) {
		auto info = DefaultTableFunctionGenerator::CreateTableMacroInfo(IDOC_TABLE_MACROS[i]);
		info->descriptions.push_back(MacroDoc(table_docs[i], {table_examples[i]}));
		loader.RegisterFunction(*info);
	}
}

} // namespace duckdb
