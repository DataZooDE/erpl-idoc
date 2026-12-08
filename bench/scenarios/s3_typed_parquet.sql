COPY (SELECT * FROM sap_idoc_read_segment('{D}/export.idoc', 'E1BPSBONEW', 'test/fixtures/flight_dict.csv', typed := true))
  TO '{D}/bookings.parquet';
SELECT 'CHECK', count(*) || ' ' || count(*) FILTER (WHERE passname = 'Müller, Jörg') FROM '{D}/bookings.parquet';
