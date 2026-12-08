-- the record decoders over 3M records: control fields, data fields, and one segment's SDATA decoded
SELECT 'CHECK', count(c.idoctyp) || ' ' || count(d.segnam) || ' ' || count(s.passname)
FROM (SELECT sap_idoc_control_fields(raw_record) AS c, sap_idoc_data_fields(raw_record) AS d,
             CASE WHEN record_type = 'D' AND sap_idoc_data_fields(raw_record).segnam = 'E1BPSBONEW'
                  THEN sap_idoc_decode('E1BPSBONEW', sap_idoc_data_fields(raw_record).sdata, 'test/fixtures/flight_dict.csv')
             END AS s
      FROM s3_recs);
