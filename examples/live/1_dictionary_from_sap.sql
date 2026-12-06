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
-- what SAP says today equals the files the offline examples use
SELECT CASE WHEN (SELECT count(*) FROM (
                    SELECT segnam, field_name, "offset", length, datatype FROM 'examples/live/out_flight.dict.parquet'
                    EXCEPT
                    SELECT segnam, field_name, "offset", length, datatype FROM 'test/fixtures/flight_dict.csv')) = 0
            THEN 'PASS the dictionary from SAP equals test/fixtures/flight_dict.csv'
            ELSE error('FAIL dictionary drift') END AS check_dictionary;

SELECT CASE WHEN (SELECT count(*) FROM (
                    SELECT segnam, coalesce(parseg, '') AS parseg, hlevel, occmin, occmax, mandatory
                    FROM 'examples/live/out_flight.structure.parquet'
                    EXCEPT
                    SELECT segnam, coalesce(parseg, ''), hlevel, occmin, occmax, mandatory   -- CSV reads '' as NULL
                    FROM 'test/fixtures/idocs/FLIGHTBOOKING_CREATEFROMDAT01.structure.csv')) = 0
            THEN 'PASS the segment tree from SAP equals the persisted one'
            ELSE error('FAIL structure drift') END AS check_structure;

SELECT CASE WHEN (SELECT count(*) FROM sap_idoc_dict_validate('examples/live/out_flight.dict.parquet')) = 0
             AND (SELECT count(*) FROM sap_idoc_structure_validate('examples/live/out_flight.structure.parquet')) = 0
            THEN 'PASS both are sound'
            ELSE error('FAIL validation of the persisted files') END AS check_sound;
