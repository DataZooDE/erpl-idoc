SELECT 'CHECK', count(*) FROM sap_idoc_validate('{D}/out/*.idoc', 'test/fixtures/idocs/WPUBON01.structure.csv',
                                                 'test/fixtures/idocs/WPUBON01.dict.csv');
