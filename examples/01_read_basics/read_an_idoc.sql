-- ============================================================================
-- Reading an IDoc file: the control record, the segments, named and typed fields
-- ============================================================================
-- test/fixtures/flight.idoc is one FLIGHTBOOKING_CREATEFROMDAT01 IDoc in the
-- classic fixed-width layout: a 524-byte control record (EDI_DC40), then one
-- 1063-byte data record (EDI_DD40) per segment. The segment's payload (SDATA) is 1000
-- characters of fixed-width fields; which fields, where, is the IDoc type's
-- segment dictionary -- here test/fixtures/flight_dict.csv, read from SAP once.
--
-- Run from the repository root:
--   duckdb -unsigned -bail -cmd "LOAD erpl_idoc" < examples/01_read_basics/read_an_idoc.sql
-- ============================================================================

SET VARIABLE file = 'test/fixtures/flight.idoc';
SET VARIABLE dict = 'test/fixtures/flight_dict.csv';

-- 1. who sent what: the control record, all 36 fields by name
SELECT docnum, idoctyp, mestyp, sndprn, rcvprn, credat
FROM sap_idoc_read_control(getvariable('file'));

-- 2. the segments, generically: no dictionary needed
SELECT segnum, segnam, psgnum, hlevel, left(sdata, 40) AS sdata_start
FROM sap_idoc_read(getvariable('file'));

-- 3. one segment type as a table with a column per field
SELECT airlineid, connectid, flightdate, customerid, class, passname
FROM sap_idoc_read_segment(getvariable('file'), 'E1BPSBONEW', getvariable('dict'));

-- 4. ... with real SQL types: DATS -> DATE, TIMS -> TIME, DEC -> DECIMAL
SELECT typeof(flightdate) AS flightdate_type, flightdate
FROM sap_idoc_read_segment(getvariable('file'), 'E1BPSBONEW', getvariable('dict'), typed := true);

-- 5. every field of every segment, one row each: for search, diffing, auditing
SELECT segnam, field_name, value
FROM sap_idoc_read_fields(getvariable('file'), getvariable('dict'))
WHERE value <> '' ORDER BY segnum, field_pos;

-- --- checks --------------------------------------------------------------------
SELECT CASE WHEN (SELECT idoctyp FROM sap_idoc_read_control(getvariable('file'))) = 'FLIGHTBOOKING_CREATEFROMDAT01'
            THEN 'PASS the control record names the IDoc type'
            ELSE error('FAIL idoctyp') END AS check_control;

SELECT CASE WHEN (SELECT string_agg(segnam, ',' ORDER BY segnum) FROM sap_idoc_read(getvariable('file')))
                 = 'E1SBO_CRE,E1BPSBONEW'
            THEN 'PASS two segments: the booking header and the booking'
            ELSE error('FAIL segments') END AS check_segments;

SELECT CASE WHEN (SELECT typeof(flightdate) FROM sap_idoc_read_segment(getvariable('file'), 'E1BPSBONEW',
                                                                       getvariable('dict'), typed := true)) = 'DATE'
            THEN 'PASS typed := true turns DATS into DATE'
            ELSE error('FAIL typing') END AS check_typed;

-- the generic and the named views agree: the PASSNAME field is SDATA characters 41..65
SELECT CASE WHEN (SELECT trim(substr(sdata, 41, 25)) FROM sap_idoc_read(getvariable('file')) WHERE segnam = 'E1BPSBONEW')
                 = (SELECT passname FROM sap_idoc_read_segment(getvariable('file'), 'E1BPSBONEW', getvariable('dict')))
            THEN 'PASS a field is a fixed slice of SDATA, as the dictionary says'
            ELSE error('FAIL slice') END AS check_slice;
