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
	    "Offline; no SAP needed."};
	const char *table_examples[] = {
	    "SELECT * FROM sap_idoc_dictionary(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01'));",
	    "SELECT * FROM sap_idoc_structure(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01', cimtyp := 'ZFLBOOK01X'));",
	    "SELECT * FROM sap_idoc_structure_validate('flight.structure.parquet');"};
	for (idx_t i = 0; IDOC_TABLE_MACROS[i].name != nullptr; i++) {
		auto info = DefaultTableFunctionGenerator::CreateTableMacroInfo(IDOC_TABLE_MACROS[i]);
		info->descriptions.push_back(MacroDoc(table_docs[i], {table_examples[i]}));
		loader.RegisterFunction(*info);
	}
}

} // namespace duckdb
