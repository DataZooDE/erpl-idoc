-- ============================================================================
-- Outbound formats: the same IDocs as JSON for an API, CSV for a portal, IDoc-XML
-- ============================================================================
-- Not every receiver speaks flat IDoc. A partner portal wants a CSV, a web
-- shop's API JSON with the booking nested under its header, another partner
-- SAP's IDoc-XML. The source is the flat file example 02 wrote; the
-- dictionary names the fields. Converting to XML and back must not lose a byte.
-- (JSON output uses DuckDB's json extension, which a standard DuckDB loads by itself.)
--
-- Run after example 02:
--   duckdb -unsigned -bail -cmd "LOAD erpl_idoc" < examples/05_outbound_formats/idoc_to_json_csv_xml.sql
-- ============================================================================

SET VARIABLE src = 'examples/02_order_intake/out_bookings.idoc';
SET VARIABLE dict = 'test/fixtures/flight_dict.csv';

-- the bookings with their control data, typed
CREATE OR REPLACE TABLE bookings AS
-- (DOCNUM is empty: SAP numbers an inbound IDoc when it arrives)
SELECT c.arckey AS partner_ref, c.credat, b.airlineid, b.connectid, b.flightdate, b.class,
       b.passname, b.passform, b.passbirth
FROM sap_idoc_read_control(getvariable('src')) c
JOIN sap_idoc_read_segment(getvariable('src'), 'E1BPSBONEW', getvariable('dict'), typed := true) b USING (document_key);

-- 1. CSV for the partner portal
COPY bookings TO 'examples/05_outbound_formats/out_bookings.csv' (HEADER, DELIMITER ';');

-- 2. JSON lines for an API: one object per booking, the flight nested
COPY (SELECT partner_ref,
             {airline: airlineid, connection: connectid, date: flightdate, class: class} AS flight,
             {name: passname, title: passform, birth_date: passbirth} AS passenger
      FROM bookings ORDER BY partner_ref)
  TO 'examples/05_outbound_formats/out_bookings.jsonl' (FORMAT json);

-- 3. IDoc-XML, the way SAP's XML ports write it
COPY (SELECT xml FROM sap_idoc_to_xml(getvariable('src'), getvariable('dict')))
  TO 'examples/05_outbound_formats/out_bookings.xml' (FORMAT csv, HEADER false, QUOTE '');

-- --- checks --------------------------------------------------------------------
SELECT CASE WHEN (SELECT count(*) FROM read_csv('examples/05_outbound_formats/out_bookings.csv', delim = ';')) = 3
            THEN 'PASS the portal CSV has the three bookings'
            ELSE error('FAIL csv') END AS check_csv;

SELECT CASE WHEN (SELECT passenger.name FROM read_json('examples/05_outbound_formats/out_bookings.jsonl')
                  WHERE partner_ref = 'AG-1003') = 'Zoë Lefèvre'
            THEN 'PASS the JSON nests the passenger, accents intact'
            ELSE error('FAIL json') END AS check_json;

-- XML back to flat records: the same records, field for field
CREATE OR REPLACE TABLE back AS
SELECT * FROM sap_idoc_xml_to_records('examples/05_outbound_formats/out_bookings.xml', getvariable('dict'));

-- both ways, per IDoc: nothing lost, nothing added
SELECT CASE WHEN (SELECT count(*) FROM (
                    (SELECT document_key, segnam, field_name, value FROM sap_idoc_read_fields(getvariable('src'), getvariable('dict'))
                     EXCEPT ALL
                     SELECT document_key, segnam, field_name, value FROM sap_idoc_decode_fields('back', getvariable('dict')))
                    UNION ALL
                    (SELECT document_key, segnam, field_name, value FROM sap_idoc_decode_fields('back', getvariable('dict'))
                     EXCEPT ALL
                     SELECT document_key, segnam, field_name, value FROM sap_idoc_read_fields(getvariable('src'), getvariable('dict'))))) = 0
                 AND (SELECT count(*) FROM back) > 0
            THEN 'PASS flat -> IDoc-XML -> flat loses nothing'
            ELSE error('FAIL the XML round trip changed a field') END AS check_xml_roundtrip;
