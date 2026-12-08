-- the generic long rows: every data record with its header fields and SDATA
SELECT 'CHECK', count(*) || ' ' || count(*) FILTER (WHERE segnam = 'E1BPSBONEW')
FROM sap_idoc_read('{D}/export.idoc');
