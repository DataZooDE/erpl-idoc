-- ============================================================================
-- Archive search: what is in a folder of IDoc files, and where is document X?
-- ============================================================================
-- An interface keeps every IDoc file it ever exchanged. Support asks: which
-- types came in, from whom, how many -- and in which file is the booking for
-- passenger "Jörg Weiß"? Files differ: fixed-width files, a Unicode file
-- port's UTF-8 lines, a POS system's receipts. Every flat-file reader
-- takes a path, a glob or a LIST of globs and detects each file's framing.
--
-- Run after examples 02 and 03 (they write two of the files searched here):
--   duckdb -unsigned -bail -cmd "LOAD erpl_idoc" < examples/04_archive_search/archive_search.sql
-- ============================================================================

SET VARIABLE archive = ['test/fixtures/idocs/*.idoc', 'examples/02_order_intake/out_*.idoc',
                        'examples/03_pos_receipts/out_pos_*.idoc'];

-- 1. the inventory: every IDoc in every file, from its control record
CREATE OR REPLACE TABLE inventory AS
SELECT filename, regexp_extract(filename, '[^/]+$') AS file, document_key, idoctyp, mestyp, sndprn AS sender,
       credat, arckey
FROM sap_idoc_read_control(getvariable('archive'), filename := true);

SELECT idoctyp, count(*) AS idocs, count(DISTINCT file) AS files, string_agg(DISTINCT sender, ', ') AS senders
FROM inventory GROUP BY idoctyp ORDER BY idocs DESC, idoctyp;

-- 2. find a document by a business value: the passenger, across the whole archive
--    (document_key restarts in every file: join on (filename, document_key)).
--    An archive has bad records: typed := true stops at the first date that is not
--    one, naming the file and segment; strict := false reads such a value as NULL.
CREATE OR REPLACE TABLE found AS
SELECT regexp_extract(s.filename, '[^/]+$') AS file, s.document_key, s.passname, s.flightdate, i.arckey
FROM sap_idoc_read_segment(getvariable('archive'), 'E1BPSBONEW', 'test/fixtures/flight_dict.csv',
                           filename := true, typed := true, strict := false) s
JOIN inventory i ON i.filename = s.filename AND i.document_key = s.document_key   -- the full path
WHERE s.passname ILIKE '%weiß%';

SELECT * FROM found;

-- 3. by the sender's reference (ARCKEY), the usual question from a partner
SELECT file, document_key, idoctyp FROM inventory WHERE arckey = 'AG-1003';

-- --- checks --------------------------------------------------------------------
SELECT CASE WHEN (SELECT count(*) FROM inventory) = 14
            THEN 'PASS 14 IDocs in 11 files: 9 types from SAP, 3 bookings, 2 POS days'
            ELSE error('FAIL inventory count: ' || coalesce((SELECT count(*) FROM inventory)::VARCHAR, '(none)')) END AS check_inventory;

SELECT CASE WHEN (SELECT file || '#' || document_key || ' ' || arckey FROM found) = 'out_bookings.idoc#2 AG-1002'
            THEN 'PASS the passenger is found in out_bookings.idoc, IDoc 2, partner reference AG-1002'
            ELSE error('FAIL search') END AS check_search;

SELECT CASE WHEN (SELECT count(*) FROM inventory WHERE idoctyp = 'WPUBON01') = 3
            THEN 'PASS three WPUBON01 IDocs: one from SAP, two store days'
            ELSE error('FAIL WPUBON01 count') END AS check_types;
