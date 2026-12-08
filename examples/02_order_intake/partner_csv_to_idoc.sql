-- ============================================================================
-- Order intake: a trading partner's CSV becomes FLIGHTBOOKING IDocs for SAP
-- ============================================================================
-- A travel agency sends its bookings as a semicolon-separated file in its own
-- conventions: German dates, class names instead of SAP's codes, the flight as
-- "LH400", accented passenger names. The integration team must
--   1. map the partner's codes to SAP's (a code list per partner),
--   2. turn away what cannot be mapped -- with a reason the partner understands,
--   3. build one FLIGHTBOOKING_CREATEFROMDAT01 IDoc per good booking,
--   4. check the IDocs against the type's syntax before anything leaves,
--   5. write the file SAP's inbound file port picks up,
--   6. read it back.
--
-- Offline: the dictionary and the segment structure were read from SAP once
-- (sap_idoc_dictionary / sap_idoc_structure) and kept as CSV files.
--
-- Run from the repository root:
--   duckdb -unsigned -bail -cmd "LOAD erpl_idoc" < examples/02_order_intake/partner_csv_to_idoc.sql
-- Every check below prints PASS or stops the script with FAIL.
-- ============================================================================

SET VARIABLE dict = 'test/fixtures/flight_dict.csv';
SET VARIABLE structure = 'test/fixtures/idocs/FLIGHTBOOKING_CREATEFROMDAT01.structure.csv';
SET VARIABLE run_at = TIMESTAMP '2026-12-06 09:30:00';   -- the run's date and time, for CREDAT/CRETIM

-- --- 1. the partner's file, as it arrives -----------------------------------
-- all_varchar: read every column as text, so nothing is guessed -- a customer number or a
-- postal code read as a number would lose its leading zeros.
CREATE OR REPLACE TABLE inbound AS
SELECT * FROM read_csv('examples/data/agency_bookings.csv', delim = ';', header = true, all_varchar = true);

-- --- 2. code lists: the partner's values -> SAP's ----------------------------
CREATE OR REPLACE TABLE class_codes(partner VARCHAR, partner_value VARCHAR, sap_value VARCHAR);
INSERT INTO class_codes VALUES
  ('SUNTRAVEL', 'Economy', 'Y'), ('SUNTRAVEL', 'Business', 'C'), ('SUNTRAVEL', 'First', 'F');

CREATE OR REPLACE TABLE partners(partner VARCHAR, agencynum VARCHAR, logical_system VARCHAR);
INSERT INTO partners VALUES ('SUNTRAVEL', '00000055', 'A4HCLNT001');

CREATE OR REPLACE TABLE airlines(prefix VARCHAR, airlineid VARCHAR);
INSERT INTO airlines VALUES ('LH', 'LH'), ('AA', 'AA'), ('UA', 'UA');

-- each booking with its mapped values, or the reason it cannot be mapped
CREATE OR REPLACE TABLE mapped AS
SELECT b.agency_ref, b.agency,
       a.airlineid,
       TRY_CAST(substr(b.flight, 3) AS INTEGER)                      AS connectid,
       try_strptime(b.flight_date, '%d.%m.%Y')::DATE                  AS flightdate,
       c.sap_value                                                    AS class,
       p.agencynum,
       b.passenger                                                    AS passname,
       b.title                                                        AS passform,
       try_strptime(nullif(b.birth_date, ''), '%d.%m.%Y')::DATE       AS passbirth,
       b.customer_no,
       CASE
         WHEN a.airlineid IS NULL THEN 'unknown airline in flight ' || b.flight
         WHEN try_strptime(b.flight_date, '%d.%m.%Y') IS NULL THEN 'invalid flight date ' || b.flight_date
         WHEN c.sap_value IS NULL THEN 'unknown travel class ' || b.travel_class
         -- anything the segment would refuse (a name longer than its field, ...), in the encoder's words
         ELSE sap_idoc_encode_segment_error('E1BPSBONEW', {passname: b.passenger, passform: b.title},
                                            getvariable('dict'))
       END AS rejection
FROM inbound b
LEFT JOIN airlines a ON a.prefix = substr(b.flight, 1, 2)
LEFT JOIN class_codes c ON c.partner = b.agency AND c.partner_value = b.travel_class
LEFT JOIN partners p ON p.partner = b.agency;

-- the answer to the partner: what was not accepted, and why
SELECT agency_ref, rejection FROM mapped WHERE rejection IS NOT NULL ORDER BY agency_ref;

SELECT CASE WHEN (SELECT string_agg(agency_ref, ',' ORDER BY agency_ref) FROM mapped WHERE rejection IS NOT NULL)
                 = 'AG-1004,AG-1005,AG-1006'
            THEN 'PASS three bookings turned away: an impossible date, an unknown class, an unknown airline'
            ELSE error('FAIL rejections: ' || coalesce((SELECT string_agg(agency_ref || '=' || rejection, '; ') FROM mapped
                                                 WHERE rejection IS NOT NULL), '(none)')) END AS check_rejections;

-- --- 3. segments from typed values, numbered from the structure ---------------
-- One row per segment, in document order. sap_idoc_encode_segment places every
-- value as the dictionary says: dates as YYYYMMDD, NUMC zero-padded, text by
-- character (an umlaut is one position, as in a Unicode SAP).
CREATE OR REPLACE TABLE accepted AS
SELECT row_number() OVER (ORDER BY agency_ref) AS document_key, * FROM mapped WHERE rejection IS NULL;

CREATE OR REPLACE TABLE segments AS
SELECT document_key, 1 AS ord, 'E1SBO_CRE' AS segnam,
       sap_idoc_encode_segment('E1SBO_CRE', {reserve_only: '', test_run: ''}, getvariable('dict')) AS sdata
FROM accepted
UNION ALL
SELECT document_key, 2, 'E1BPSBONEW',
       sap_idoc_encode_segment('E1BPSBONEW',
         {airlineid: airlineid, connectid: connectid, flightdate: flightdate, customerid: customer_no,
          class: class, agencynum: agencynum, passname: passname, passform: passform, passbirth: passbirth},
         getvariable('dict'))
FROM accepted;

-- SEGNUM, PSGNUM and HLEVEL follow from the segment tree; the table is passed by name
CREATE OR REPLACE TABLE numbered AS SELECT * FROM sap_idoc_number('segments', getvariable('structure'));

-- --- 3b. control records, then the IDoc records -------------------------------
-- The 36 EDI_DC40 fields in their order; only a handful matter for inbound processing.
CREATE OR REPLACE MACRO control_record(idoctyp, mestyp, partner_system, arckey) AS
  sap_idoc_encode_control(['EDI_DC40', '001', '', '', '', '2', '', '', '', idoctyp, '', mestyp, '', '', '', '', '',
                           'SAPA4H', 'LS', '', partner_system, '', '',          -- sender port / type / partner
                           'SAPA4H', 'LS', '', 'A4HCLNT001', '', '',            -- receiver
                           strftime(getvariable('run_at'), '%Y%m%d'), strftime(getvariable('run_at'), '%H%M%S'), '', '', '',
                           arckey, '']);

CREATE OR REPLACE TABLE outbound AS
SELECT a.document_key, 0 AS record_index, 'C' AS record_type,
       control_record('FLIGHTBOOKING_CREATEFROMDAT01', 'FLIGHTBOOKING_CREATEFROMDAT', p.logical_system,
                      a.agency_ref) AS raw_record
FROM accepted a JOIN partners p ON p.partner = a.agency
UNION ALL
SELECT document_key, segnum, 'D', sap_idoc_encode_data_record(segnam, '001', 0, segnum, psgnum, hlevel, sdata)
FROM numbered;

-- --- 4. the type's syntax, checked before anything leaves -----------------------
SELECT CASE WHEN (SELECT count(*) FROM sap_idoc_validate('outbound', getvariable('structure'), getvariable('dict'))) = 0
            THEN 'PASS the three accepted bookings are valid FLIGHTBOOKING_CREATEFROMDAT01 IDocs'
            ELSE error('FAIL validation: ' || coalesce((SELECT string_agg(document_key || ' ' || segnam || ' ' || rule, '; ')
                                                 FROM sap_idoc_validate('outbound', getvariable('structure'),
                                                                        getvariable('dict'))), '(none)')) END AS check_syntax;

-- --- 5. the file for SAP's inbound file port -------------------------------------
-- A Unicode SAP's file port reads one record per line, each data record as long as its
-- segment (SEGLEN + 63 characters), in UTF-8. 'dict' tells COPY each segment's length.
-- (A fixed-width file cannot hold the umlauts: a record would be longer in bytes than
-- in characters, and COPY says so.)
COPY (SELECT raw_record FROM outbound ORDER BY document_key, record_index)
  TO 'examples/02_order_intake/out_bookings.idoc' (FORMAT sap_idoc, framing 'lf', dict 'test/fixtures/flight_dict.csv');

-- --- 6. read the file back: every passenger arrived, accents and dates intact -----
SELECT CASE WHEN (SELECT string_agg(passname || '|' || strftime(flightdate, '%Y-%m-%d') || '|' || class, ',' ORDER BY passname)
                  FROM sap_idoc_read_segment('examples/02_order_intake/out_bookings.idoc', 'E1BPSBONEW',
                                             getvariable('dict'), typed := true))
                 = 'Anna Müller|2030-12-15|Y,Jörg Weiß|2030-12-15|C,Zoë Lefèvre|2030-12-15|F'
            THEN 'PASS the file reads back to the bookings that were accepted'
            ELSE error('FAIL read-back') END AS check_roundtrip;

SELECT CASE WHEN (SELECT string_agg(arckey, ',' ORDER BY arckey)
                  FROM sap_idoc_read_control('examples/02_order_intake/out_bookings.idoc'))
                 = 'AG-1001,AG-1002,AG-1003'
            THEN 'PASS each IDoc carries the partner''s reference (ARCKEY), to trace it back'
            ELSE error('FAIL ARCKEY') END AS check_reference;
