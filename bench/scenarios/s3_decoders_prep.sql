CREATE OR REPLACE TABLE s3_recs AS SELECT record_type, raw_record FROM sap_idoc_read_raw('{D}/export.idoc');
SELECT 'CHECK', count(*) FROM s3_recs;
