-- S1 build: the tills' export -> one WPUBON01 IDoc per store and day -> one file each
-- (the pipeline of examples/03_pos_receipts/1_receipts_to_idoc.sql)
SET VARIABLE dict = 'test/fixtures/idocs/WPUBON01.dict.csv';
SET VARIABLE structure = 'test/fixtures/idocs/WPUBON01.structure.csv';
CREATE OR REPLACE TABLE pos_lines AS
SELECT * FROM read_csv('{D}/till_export.csv', header = true,
       types = {'store': 'VARCHAR', 'register': 'VARCHAR', 'receipt': 'VARCHAR', 'article': 'VARCHAR',
                'quantity': 'DECIMAL(13,3)', 'unit_price': 'DECIMAL(11,2)'});
CREATE OR REPLACE TABLE idocs AS
SELECT row_number() OVER (ORDER BY store, business_day) AS document_key, store, business_day
FROM (SELECT DISTINCT store, sold_at::DATE AS business_day FROM pos_lines);
CREATE OR REPLACE TABLE lines AS
SELECT i.document_key, l.*, round(l.quantity * l.unit_price, 2) AS line_value,
       dense_rank() OVER (PARTITION BY i.document_key ORDER BY l.register, l.receipt) AS receipt_no,
       row_number() OVER (PARTITION BY i.document_key, l.register, l.receipt ORDER BY l.article, l.quantity) AS line_no
FROM pos_lines l JOIN idocs i ON i.store = l.store AND i.business_day = l.sold_at::DATE;
CREATE OR REPLACE TABLE segments AS
WITH receipts AS (
  SELECT document_key, receipt_no, any_value(store) AS store, any_value(register) AS register,
         any_value(receipt) AS receipt, any_value(sold_at) AS sold_at, any_value(payment) AS payment,
         any_value(currency) AS currency, sum(line_value) AS total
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
       sap_idoc_encode_segment('E1WPB03', {vorzeichen: CASE WHEN line_value < 0 THEN '-' ELSE '+' END,
                               kondition: 'PN10', kondvalue: printf('%.2f', abs(line_value))}, getvariable('dict'))
FROM lines
UNION ALL
SELECT document_key, receipt_no * 10000 + 9999, 'E1WPB06',
       sap_idoc_encode_segment('E1WPB06', {vorzeichen: CASE WHEN total < 0 THEN '-' ELSE '+' END,
                               zahlart: CASE payment WHEN 'CASH' THEN 'PTCS' ELSE 'PTCC' END,
                               summe: printf('%.2f', abs(total)), waehrung: currency}, getvariable('dict'))
FROM receipts;
CREATE OR REPLACE TABLE numbered AS SELECT * FROM sap_idoc_number('segments', getvariable('structure'));
CREATE OR REPLACE TABLE outbound AS
-- no ORDER BY: each file's COPY below picks its document and orders it
SELECT * FROM (
  SELECT document_key, 0 AS record_index, 'C' AS record_type,
         sap_idoc_encode_control({mandt: '001', direct: '2', idoctyp: 'WPUBON01', mestyp: 'WPUBON',
                                  sndpor: 'POSDM', sndprt: 'LS', sndprn: 'STORE_' || store, rcvpor: 'SAPA4H',
                                  rcvprt: 'LS', rcvprn: 'A4HCLNT001', credat: business_day,
                                  arckey: store || '-' || strftime(business_day, '%Y%m%d')}) AS raw_record
  FROM idocs
  UNION ALL
  SELECT document_key, segnum, 'D', sap_idoc_encode_data_record(segnam, '001', 0, segnum, psgnum, hlevel, sdata)
  FROM numbered);
-- one file per store and day, in one COPY: file_column names each record's file, record_order
-- orders the records within it -- no sort of the whole input, one spool bucket in memory at a time
COPY (SELECT i.store || '_' || strftime(i.business_day, '%Y%m%d') || '.idoc' AS file, o.record_index AS ord,
             o.raw_record
      FROM outbound o JOIN idocs i USING (document_key))
  TO '{D}/out' (FORMAT sap_idoc, file_column 'file', record_order ord, OVERWRITE);
SELECT 'CHECK', count(*) FROM glob('{D}/out/*.idoc');
