-- ============================================================================
-- POS receipts: a store system's daily export becomes WPUBON01 IDocs
-- ============================================================================
-- Stores export their sales once a day: one line per receipt line, with the
-- article (EAN), quantity, unit price and how the customer paid. SAP Retail
-- takes POS sales as WPUBON01 ("POS receipts") IDocs: one IDoc per store and
-- day, holding every receipt (E1WPB01) with its line items (E1WPB02), each
-- with its price condition (E1WPB03), and the payment (E1WPB06).
--
-- The segment tree allows up to 500 line items per receipt and any number of
-- receipts per IDoc; a receipt without a payment is not a valid WPUBON01.
--
-- Run from the repository root:
--   duckdb -unsigned -bail -cmd "LOAD erpl_idoc" < examples/03_pos_receipts/1_receipts_to_idoc.sql
-- ============================================================================

SET VARIABLE dict = 'test/fixtures/idocs/WPUBON01.dict.csv';
SET VARIABLE structure = 'test/fixtures/idocs/WPUBON01.structure.csv';

CREATE OR REPLACE TABLE pos_lines AS
SELECT * FROM read_csv('examples/data/pos_export.csv', header = true,
                       types = {'register': 'VARCHAR', 'receipt': 'VARCHAR', 'article': 'VARCHAR'});

-- one IDoc per store and business day
CREATE OR REPLACE TABLE idocs AS
SELECT row_number() OVER (ORDER BY store, business_day) AS document_key, store, business_day
FROM (SELECT DISTINCT store, sold_at::DATE AS business_day FROM pos_lines);

-- receipts and their lines, with the IDoc they go into
CREATE OR REPLACE TABLE lines AS
SELECT i.document_key, l.*,
       dense_rank() OVER (PARTITION BY i.document_key ORDER BY l.register, l.receipt) AS receipt_no,
       row_number() OVER (PARTITION BY i.document_key, l.register, l.receipt ORDER BY l.article) AS line_no
FROM pos_lines l JOIN idocs i ON i.store = l.store AND i.business_day = l.sold_at::DATE;

-- --- the segments, in document order -----------------------------------------
-- ord: receipt by receipt -- the header, each line and its price, then the payment.
CREATE OR REPLACE TABLE segments AS
WITH receipts AS (
  SELECT document_key, receipt_no, any_value(store) AS store, any_value(register) AS register,
         any_value(receipt) AS receipt, any_value(sold_at) AS sold_at, any_value(payment) AS payment,
         any_value(currency) AS currency, sum(quantity * unit_price) AS total
  FROM lines GROUP BY document_key, receipt_no)
SELECT document_key, receipt_no * 10000 AS ord, 'E1WPB01' AS segnam,
       sap_idoc_encode_segment('E1WPB01', {poskreis: store, kassid: register, vorgdatum: sold_at::DATE,
                               vorgzeit: sold_at::TIME, bonnummer: receipt, belegwaers: currency},
                               getvariable('dict')) AS sdata
FROM receipts
UNION ALL
SELECT document_key, receipt_no * 10000 + line_no * 10, 'E1WPB02',
       sap_idoc_encode_segment('E1WPB02', {vorgangart: 'FP01', qualartnr: 'EANG', artnr: article,
                               vorzeichen: CASE WHEN quantity < 0 THEN '-' ELSE '+' END,
                               menge: abs(quantity)::VARCHAR}, getvariable('dict'))
FROM lines
UNION ALL
SELECT document_key, receipt_no * 10000 + line_no * 10 + 1, 'E1WPB03',
       sap_idoc_encode_segment('E1WPB03', {vorzeichen: '+', kondition: 'PN10',
                               kondvalue: printf('%.2f', unit_price)}, getvariable('dict'))
FROM lines
UNION ALL
SELECT document_key, receipt_no * 10000 + 9999, 'E1WPB06',
       sap_idoc_encode_segment('E1WPB06', {vorzeichen: CASE WHEN total < 0 THEN '-' ELSE '+' END,
                               zahlart: CASE payment WHEN 'CASH' THEN 'PTCS' ELSE 'PTCC' END,
                               summe: printf('%.2f', abs(total)), waehrung: currency}, getvariable('dict'))
FROM receipts;

CREATE OR REPLACE TABLE numbered AS SELECT * FROM sap_idoc_number('segments', getvariable('structure'));

CREATE OR REPLACE TABLE outbound AS
SELECT document_key, 0 AS record_index, 'C' AS record_type,
       sap_idoc_encode_control(['EDI_DC40', '001', '', '', '', '2', '', '', '', 'WPUBON01', '', 'WPUBON', '', '', '',
                                '', '', 'POSDM', 'LS', '', 'STORE_' || store, '', '', 'SAPA4H', 'LS', '', 'A4HCLNT001',
                                '', '', strftime(business_day, '%Y%m%d'), '235900', '', '', '',
                                store || '-' || strftime(business_day, '%Y%m%d'), '']) AS raw_record
FROM idocs
UNION ALL
SELECT document_key, segnum, 'D', sap_idoc_encode_data_record(segnam, '001', 0, segnum, psgnum, hlevel, sdata)
FROM numbered;

-- --- checks --------------------------------------------------------------------
SELECT CASE WHEN (SELECT count(*) FROM idocs) = 2
            THEN 'PASS one IDoc per store and day: R110 and R220'
            ELSE error('FAIL IDoc count') END AS check_idocs;

-- R220's receipt 300015 has three line items: a valid WPUBON01 allows up to 500
SELECT CASE WHEN (SELECT count(*) FROM sap_idoc_validate('outbound', getvariable('structure'), getvariable('dict'))) = 0
            THEN 'PASS every receipt, with several items and a return, is a valid WPUBON01'
            ELSE error('FAIL validation: ' || (SELECT string_agg(DISTINCT segnam || ' ' || rule, '; ')
                                                 FROM sap_idoc_validate('outbound', getvariable('structure'),
                                                                        getvariable('dict')))) END AS check_syntax;

-- a receipt that lost its payment is not
CREATE OR REPLACE TABLE broken AS
SELECT * FROM outbound
WHERE (document_key, record_index) NOT IN (SELECT (document_key, segnum) FROM numbered WHERE segnam = 'E1WPB06'
                                           ORDER BY document_key, segnum LIMIT 1);
-- (the segments after the gap are also reported, as segnum_not_canonical)
SELECT CASE WHEN EXISTS (SELECT 1 FROM sap_idoc_validate('broken', getvariable('structure'), getvariable('dict'))
                         WHERE segnam = 'E1WPB06' AND rule = 'mandatory_missing')
            THEN 'PASS a receipt without its payment is caught as mandatory_missing'
            ELSE error('FAIL the missing payment was not caught') END AS check_missing_payment;

COPY (SELECT raw_record FROM outbound ORDER BY document_key, record_index)
  TO 'examples/03_pos_receipts/out_pos_20261205.idoc' (FORMAT sap_idoc);

SELECT CASE WHEN (SELECT count(*) FROM sap_idoc_read('examples/03_pos_receipts/out_pos_20261205.idoc')
                  WHERE segnam = 'E1WPB02') = 9
            THEN 'PASS the file holds the nine receipt lines of the export'
            ELSE error('FAIL line count in the file') END AS check_file;
