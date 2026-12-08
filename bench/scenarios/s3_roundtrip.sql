COPY (SELECT raw_record FROM sap_idoc_read_raw('{D}/export.idoc') ORDER BY record_index)
  TO '{D}/roundtrip.idoc' (FORMAT sap_idoc, framing 'lf', dict 'test/fixtures/flight_dict.csv');
SELECT 'CHECK', 'written';
