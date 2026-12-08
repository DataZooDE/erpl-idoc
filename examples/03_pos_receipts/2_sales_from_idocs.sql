-- ============================================================================
-- POS receipts: the sales report a back office builds from WPUBON01 IDocs
-- ============================================================================
-- The other direction: IDoc files arrive (here the one 1_receipts_to_idoc.sql
-- wrote; in practice a whole archive, read with a glob) and the business wants
-- sales per store and article, returns, and payments by method -- and the
-- receipts' line totals must add up to what was paid.
--
-- The segments form a tree: a line item (E1WPB02) points at its receipt
-- (E1WPB01) through PSGNUM, its price condition (E1WPB03) at the line item.
-- sap_idoc_read gives every segment with its SEGNUM/PSGNUM; sap_idoc_decode
-- turns each one's SDATA into named fields.
--
-- Run after 1_receipts_to_idoc.sql, from the repository root:
--   duckdb -unsigned -bail -cmd "LOAD erpl_idoc" < examples/03_pos_receipts/2_sales_from_idocs.sql
-- ============================================================================

SET VARIABLE dict = 'test/fixtures/idocs/WPUBON01.dict.csv';

-- document_key restarts in every file, so with a glob the key of an IDoc is (filename, document_key):
-- every join below uses both, or receipts of different files would mix.
CREATE OR REPLACE TABLE seg AS
SELECT filename, document_key, segnum::INTEGER AS segnum, psgnum::INTEGER AS psgnum, segnam, sdata
FROM sap_idoc_read('examples/03_pos_receipts/out_pos_*.idoc', filename := true);

-- one decoder per segment type: its fields as a STRUCT
CREATE OR REPLACE TABLE receipts AS
SELECT filename, document_key, segnum, sap_idoc_decode('E1WPB01', sdata, getvariable('dict')) AS r FROM seg WHERE segnam = 'E1WPB01';
CREATE OR REPLACE TABLE items AS
SELECT filename, document_key, segnum, psgnum, sap_idoc_decode('E1WPB02', sdata, getvariable('dict')) AS i FROM seg WHERE segnam = 'E1WPB02';
CREATE OR REPLACE TABLE prices AS
SELECT filename, document_key, psgnum, sap_idoc_decode('E1WPB03', sdata, getvariable('dict')) AS p FROM seg WHERE segnam = 'E1WPB03';
CREATE OR REPLACE TABLE payments AS
SELECT filename, document_key, psgnum, sap_idoc_decode('E1WPB06', sdata, getvariable('dict')) AS z FROM seg WHERE segnam = 'E1WPB06';

-- every line with its receipt and price: the sales fact table
CREATE OR REPLACE TABLE sales AS
SELECT r.r.poskreis AS store, r.r.kassid AS register, r.r.bonnummer AS receipt,
       strptime(r.r.vorgdatum, '%Y%m%d')::DATE AS business_day,
       i.i.artnr AS article,
       -- MENGE is text in WPUBON01; DECIMAL keeps weighed goods (0.875 kg) -- INTEGER would round them
       (CASE i.i.vorzeichen WHEN '-' THEN -1 ELSE 1 END) * CAST(i.i.menge AS DECIMAL(13, 3)) AS quantity,
       -- the line's sales value, signed like its line
       (CASE i.i.vorzeichen WHEN '-' THEN -1 ELSE 1 END) * CAST(p.p.kondvalue AS DECIMAL(12, 2)) AS line_value
FROM items i
JOIN receipts r ON r.filename = i.filename AND r.document_key = i.document_key AND r.segnum = i.psgnum
JOIN prices p ON p.filename = i.filename AND p.document_key = i.document_key AND p.psgnum = i.segnum;

-- sales per store and article
SELECT store, article, sum(quantity) AS units, sum(line_value) AS revenue
FROM sales GROUP BY ALL ORDER BY store, article;

-- payments per method, signed as the receipt total
CREATE OR REPLACE TABLE paid AS
SELECT r.r.poskreis AS store, r.r.bonnummer AS receipt, z.z.zahlart AS method,
       (CASE z.z.vorzeichen WHEN '-' THEN -1 ELSE 1 END) * CAST(z.z.summe AS DECIMAL(12, 2)) AS amount
FROM payments z JOIN receipts r ON r.filename = z.filename AND r.document_key = z.document_key AND r.segnum = z.psgnum;

-- --- checks --------------------------------------------------------------------
SELECT CASE WHEN (SELECT sum(line_value) FROM sales) = 38.20
            THEN 'PASS revenue across both stores is 38.20 EUR, the return deducted'
            ELSE error('FAIL revenue: ' || coalesce((SELECT sum(line_value) FROM sales)::VARCHAR, '(none)')) END AS check_revenue;

SELECT CASE WHEN (SELECT quantity FROM sales WHERE article = '2000000001234') = 0.875
            THEN 'PASS the weighed article keeps its quantity: 0.875'
            ELSE error('FAIL weighed quantity') END AS check_weighed;

SELECT CASE WHEN (SELECT quantity FROM sales WHERE receipt = '200872') = -1
            THEN 'PASS the return (receipt 200872) is a negative quantity'
            ELSE error('FAIL return sign') END AS check_return;

-- reconciliation: each receipt's lines add up to its payment, and no receipt lacks either side
SELECT CASE WHEN NOT EXISTS (
         SELECT 1 FROM (SELECT store, receipt, sum(line_value) AS lines FROM sales GROUP BY ALL) s
         FULL OUTER JOIN (SELECT store, receipt, sum(amount) AS amount FROM paid GROUP BY ALL) p
           USING (store, receipt)
         WHERE s.lines IS DISTINCT FROM p.amount)
            THEN 'PASS every receipt''s lines add up to its payment'
            ELSE error('FAIL a receipt does not reconcile') END AS check_reconciliation;

SELECT CASE WHEN (SELECT string_agg(method || '=' || amount, ' ' ORDER BY method)
                  FROM (SELECT method, sum(amount) AS amount FROM paid GROUP BY method)) = 'PTCC=29.96 PTCS=8.24'
            THEN 'PASS payments by method: 29.96 by card, 8.24 in cash'
            ELSE error('FAIL payments by method') END AS check_methods;

-- several files: a second copy of the day's file, read in the same glob, doubles the revenue
-- exactly -- the joins on (filename, document_key) keep the files apart
COPY (SELECT raw_record FROM sap_idoc_read_raw('examples/03_pos_receipts/out_pos_20261205.idoc') ORDER BY record_index)
  TO 'examples/03_pos_receipts/out_copy_pos_20261205.idoc' (FORMAT sap_idoc);
CREATE OR REPLACE TABLE seg2 AS
SELECT filename, document_key, segnum::INTEGER AS segnum, psgnum::INTEGER AS psgnum, segnam, sdata
FROM sap_idoc_read(['examples/03_pos_receipts/out_pos_*.idoc', 'examples/03_pos_receipts/out_copy_*.idoc'],
                   filename := true);
SELECT CASE WHEN (
         SELECT sum((CASE sap_idoc_decode('E1WPB02', i.sdata, getvariable('dict')).vorzeichen WHEN '-' THEN -1 ELSE 1 END)
                    * CAST(sap_idoc_decode('E1WPB03', p.sdata, getvariable('dict')).kondvalue AS DECIMAL(12, 2)))
         FROM seg2 i JOIN seg2 p ON p.filename = i.filename AND p.document_key = i.document_key
                                AND p.psgnum = i.segnum AND p.segnam = 'E1WPB03'
         WHERE i.segnam = 'E1WPB02') = 76.40
            THEN 'PASS two files, revenue exactly doubled: the joins keep the files apart'
            ELSE error('FAIL the joins mix files') END AS check_two_files;
