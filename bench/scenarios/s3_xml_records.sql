-- IDoc-XML to a flat file: the XML's records, packed with the dictionary, written as SAP's file port does
COPY (SELECT raw_record FROM sap_idoc_xml_to_records('{D}/export.xml', 'test/fixtures/flight_dict.csv'))
  TO '{D}/from_xml.idoc' (FORMAT sap_idoc, framing 'lf', dict 'test/fixtures/flight_dict.csv');
SELECT 'CHECK', count(*) || ' ' || count(*) FILTER (WHERE passname = 'Müller, Jörg')
FROM sap_idoc_read_segment('{D}/from_xml.idoc', 'E1BPSBONEW', 'test/fixtures/flight_dict.csv');
