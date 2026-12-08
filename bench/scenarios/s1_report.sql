-- the sales report, from the files alone, as examples/03_pos_receipts/2_sales_from_idocs.sql does it:
-- decode each segment type into small columns first, then join -- never join the 1000-character SDATA
SET VARIABLE dict = 'test/fixtures/idocs/WPUBON01.dict.csv';
CREATE OR REPLACE TABLE seg AS
SELECT filename, document_key, segnum::INTEGER AS segnum, psgnum::INTEGER AS psgnum, segnam, sdata
FROM sap_idoc_read('{D}/out/*.idoc', filename := true);
CREATE OR REPLACE TABLE lines AS
SELECT filename, document_key, segnum,
       CASE sap_idoc_decode('E1WPB02', sdata, getvariable('dict')).vorzeichen WHEN '-' THEN -1 ELSE 1 END AS sign
FROM seg WHERE segnam = 'E1WPB02';
CREATE OR REPLACE TABLE prices AS
SELECT filename, document_key, psgnum,
       CAST(sap_idoc_decode('E1WPB03', sdata, getvariable('dict')).kondvalue AS DECIMAL(12, 2)) AS value
FROM seg WHERE segnam = 'E1WPB03';
CREATE OR REPLACE TABLE paid AS
SELECT sap_idoc_decode('E1WPB06', sdata, getvariable('dict')) AS z FROM seg WHERE segnam = 'E1WPB06';
SELECT 'CHECK', (SELECT sum(l.sign * p.value) FROM lines l
                 JOIN prices p ON p.filename = l.filename AND p.document_key = l.document_key AND p.psgnum = l.segnum)::VARCHAR
       || ' ' || (SELECT string_agg(method || '=' || amount, ' ' ORDER BY method) FROM
             (SELECT z.zahlart AS method, sum((CASE z.vorzeichen WHEN '-' THEN -1 ELSE 1 END)
                                              * CAST(z.summe AS DECIMAL(12, 2))) AS amount FROM paid GROUP BY 1));
