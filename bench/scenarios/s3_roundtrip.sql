-- no ORDER BY: the readers keep a file's order, even when several threads read it
COPY (SELECT raw_record FROM sap_idoc_read_raw('{D}/export.idoc'))
  TO '{D}/roundtrip.idoc' (FORMAT sap_idoc, framing 'lf', dict 'test/fixtures/flight_dict.csv');
SELECT 'CHECK', 'written';
