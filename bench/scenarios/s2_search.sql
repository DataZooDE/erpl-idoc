SELECT 'CHECK', count(*) FROM sap_idoc_read_segment('{D}/archive/FLIGHTBOOKING_CREATEFROMDAT01/*/*/*.idoc',
       'E1BPSBONEW', 'test/fixtures/flight_dict.csv') WHERE passname = 'WEISSMANN, JOERG';
