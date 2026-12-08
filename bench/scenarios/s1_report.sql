-- the sales report, from the files alone (examples/03_pos_receipts/2_sales_from_idocs.sql)
SET VARIABLE dict = 'test/fixtures/idocs/WPUBON01.dict.csv';
CREATE OR REPLACE TABLE seg AS
SELECT filename, document_key, segnum::INTEGER AS segnum, psgnum::INTEGER AS psgnum, segnam, sdata
FROM sap_idoc_read('{D}/out/*.idoc', filename := true);
CREATE OR REPLACE TABLE items AS
SELECT i.filename, i.document_key, i.segnum, (CASE sap_idoc_decode('E1WPB02', i.sdata, getvariable('dict')).vorzeichen
         WHEN '-' THEN -1 ELSE 1 END) AS sign,
       CAST(sap_idoc_decode('E1WPB03', p.sdata, getvariable('dict')).kondvalue AS DECIMAL(12, 2)) AS value
FROM seg i JOIN seg p ON p.filename = i.filename AND p.document_key = i.document_key AND p.psgnum = i.segnum
                      AND p.segnam = 'E1WPB03'
WHERE i.segnam = 'E1WPB02';
CREATE OR REPLACE TABLE paid AS
SELECT sap_idoc_decode('E1WPB06', sdata, getvariable('dict')) AS z FROM seg WHERE segnam = 'E1WPB06';
SELECT 'CHECK', (SELECT sum(sign * value) FROM items)::VARCHAR || ' '
       || (SELECT string_agg(method || '=' || amount, ' ' ORDER BY method) FROM
             (SELECT z.zahlart AS method, sum((CASE z.vorzeichen WHEN '-' THEN -1 ELSE 1 END)
                                              * CAST(z.summe AS DECIMAL(12, 2))) AS amount FROM paid GROUP BY 1));
