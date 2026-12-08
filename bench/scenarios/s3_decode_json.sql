COPY (SELECT * FROM sap_idoc_decode_fields('{D}/export.idoc', 'test/fixtures/flight_dict.csv')) TO '{D}/fields.json';
SELECT 'CHECK', count(*) FROM read_json('{D}/fields.json');
