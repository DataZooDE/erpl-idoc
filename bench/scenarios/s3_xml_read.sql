-- the export as IDoc-XML (export.xml, ~740 MB): every field of every IDoc
SELECT 'CHECK', count(DISTINCT document_key) || ' '
       || count(*) FILTER (WHERE field_name = 'PASSNAME' AND value = 'Müller, Jörg')
FROM sap_idoc_read_xml('{D}/export.xml');
