-- every type against its own structure; the findings must equal the planted damage exactly
CREATE OR REPLACE TABLE found AS
SELECT filename, document_key::VARCHAR AS document_key, rule, coalesce(segnam, '') AS segnam,
       coalesce(field_name, '') AS field_name
FROM sap_idoc_validate('{D}/archive/FLIGHTBOOKING_CREATEFROMDAT01/*/*/*.idoc',
                       'test/fixtures/idocs/FLIGHTBOOKING_CREATEFROMDAT01.structure.csv', 'test/fixtures/flight_dict.csv')
UNION ALL BY NAME SELECT filename, document_key::VARCHAR AS document_key, rule, coalesce(segnam, '') AS segnam, coalesce(field_name, '') AS field_name
FROM sap_idoc_validate('{D}/archive/WPUBON01/*/*/*.idoc', 'test/fixtures/idocs/WPUBON01.structure.csv', 'test/fixtures/idocs/WPUBON01.dict.csv')
UNION ALL BY NAME SELECT filename, document_key::VARCHAR AS document_key, rule, coalesce(segnam, '') AS segnam, coalesce(field_name, '') AS field_name
FROM sap_idoc_validate('{D}/archive/WPUWBW01/*/*/*.idoc', 'test/fixtures/idocs/WPUWBW01.structure.csv', 'test/fixtures/idocs/WPUWBW01.dict.csv')
UNION ALL BY NAME SELECT filename, document_key::VARCHAR AS document_key, rule, coalesce(segnam, '') AS segnam, coalesce(field_name, '') AS field_name
FROM sap_idoc_validate('{D}/archive/BANK_CREATE01/*/*/*.idoc', 'test/fixtures/idocs/BANK_CREATE01.structure.csv', 'test/fixtures/idocs/BANK_CREATE01.dict.csv')
UNION ALL BY NAME SELECT filename, document_key::VARCHAR AS document_key, rule, coalesce(segnam, '') AS segnam, coalesce(field_name, '') AS field_name
FROM sap_idoc_validate('{D}/archive/ALEREQ01/*/*/*.idoc', 'test/fixtures/idocs/ALEREQ01.structure.csv', 'test/fixtures/idocs/ALEREQ01.dict.csv')
UNION ALL BY NAME SELECT filename, document_key::VARCHAR AS document_key, rule, coalesce(segnam, '') AS segnam, coalesce(field_name, '') AS field_name
FROM sap_idoc_validate('{D}/archive/TXTRAW01/*/*/*.idoc', 'test/fixtures/idocs/TXTRAW01.structure.csv', 'test/fixtures/idocs/TXTRAW01.dict.csv');
CREATE OR REPLACE TABLE truth AS
SELECT filename, document_key, rule, coalesce(segnam, '') AS segnam, coalesce(field_name, '') AS field_name
FROM read_csv('{D}/truth.csv', all_varchar = true);
SELECT 'CHECK', (SELECT count(*) FROM (FROM found EXCEPT ALL FROM truth)) || ' '
             || (SELECT count(*) FROM (FROM truth EXCEPT ALL FROM found)) || ' ' || (SELECT count(*) FROM found);
