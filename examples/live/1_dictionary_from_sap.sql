-- ============================================================================
-- Live 1: read an IDoc type's dictionary and segment tree from SAP, keep them
-- ============================================================================
-- Every offline example uses a segment dictionary and a segment tree that were
-- read from SAP once. This is that step: sap_idoc_dictionary and
-- sap_idoc_structure call IDOCTYPE_READ_COMPLETE through erpl_rfc; the result
-- is persisted as Parquet so that everything after it works without SAP.
--
-- Needs erpl_rfc and a secret for the system (CREATE SECRET ... TYPE sap_rfc).
-- Run with scripts/run_examples.sh --live, or:
--   duckdb -bail -cmd "LOAD erpl_rfc; LOAD erpl_idoc; CREATE SECRET ..." < examples/live/1_dictionary_from_sap.sql
-- ============================================================================

COPY (SELECT * FROM sap_idoc_dictionary(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01')))
  TO 'examples/live/out_flight.dict.parquet';
COPY (SELECT * FROM sap_idoc_structure(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01')))
  TO 'examples/live/out_flight.structure.parquet';

-- the segment tree, as WE30 shows it
SELECT repeat('  ', hlevel - 1) || segnam AS segment, mandatory, occmin, occmax
FROM 'examples/live/out_flight.structure.parquet' ORDER BY nr;

-- --- checks --------------------------------------------------------------------
-- what SAP says today equals the files the offline examples use -- in both directions, so a
-- field or segment missing on either side fails the check
CREATE OR REPLACE MACRO sym_diff(a, b) AS TABLE
  (FROM query_table(a) EXCEPT ALL FROM query_table(b)) UNION ALL (FROM query_table(b) EXCEPT ALL FROM query_table(a));

CREATE OR REPLACE TABLE dict_sap AS
SELECT segnam, field_name, "offset", length, datatype, decimals, mandatory FROM 'examples/live/out_flight.dict.parquet';
CREATE OR REPLACE TABLE dict_file AS
SELECT segnam, field_name, "offset", length, datatype, decimals, mandatory FROM 'test/fixtures/flight_dict.csv';
CREATE OR REPLACE TABLE tree_sap AS
SELECT segnam, coalesce(parseg, '') AS parseg, hlevel, occmin, occmax, mandatory
FROM 'examples/live/out_flight.structure.parquet';
CREATE OR REPLACE TABLE tree_file AS
SELECT segnam, coalesce(parseg, '') AS parseg, hlevel, occmin, occmax, mandatory   -- CSV reads '' as NULL
FROM 'test/fixtures/idocs/FLIGHTBOOKING_CREATEFROMDAT01.structure.csv';

SELECT CASE WHEN (SELECT count(*) FROM sym_diff('dict_sap', 'dict_file')) = 0
            THEN 'PASS the dictionary from SAP equals test/fixtures/flight_dict.csv, decimals and mandatory included'
            ELSE error('FAIL dictionary drift') END AS check_dictionary;

SELECT CASE WHEN (SELECT count(*) FROM sym_diff('tree_sap', 'tree_file')) = 0
            THEN 'PASS the segment tree from SAP equals the persisted one'
            ELSE error('FAIL structure drift') END AS check_structure;

SELECT CASE WHEN (SELECT count(*) FROM sap_idoc_dict_validate('examples/live/out_flight.dict.parquet')) = 0
             AND (SELECT count(*) FROM sap_idoc_structure_validate('examples/live/out_flight.structure.parquet')) = 0
            THEN 'PASS both are sound'
            ELSE error('FAIL validation of the persisted files') END AS check_sound;
