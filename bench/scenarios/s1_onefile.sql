-- S1 one file: every IDoc of the build into a single file with a grouped COPY -- one group holding
-- all 3.6M records, the case where the spool's finalize used to hold the whole input in memory
COPY (SELECT 'all.idoc' AS file, document_key, record_index, raw_record FROM outbound)
  TO '{D}/one' (FORMAT sap_idoc, file_column 'file', record_order (document_key, record_index), OVERWRITE);
SELECT 'CHECK', count(*) FROM sap_idoc_read_control('{D}/one/all.idoc');
