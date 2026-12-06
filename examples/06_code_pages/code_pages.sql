-- ============================================================================
-- Code pages: what each kind of SAP port writes, and how to read it right
-- ============================================================================
-- An IDoc file is bytes; which characters they are depends on who wrote it:
--   * a non-Unicode SAP, or a file port with a single-byte code page (1100):
--     one byte per character, latin-1          -> encoding := 'latin-1'
--   * Windows tools (cp1252): latin-1 except 0x80-0x9F, where € ‚ „ … ‹ Ÿ live
--                                              -> encoding := 'cp1252'
--   * a Unicode SAP's file port in Unicode format: UTF-8, one record per line,
--     an umlaut two bytes but one character    -> the default, 'utf-8'
-- Read with the wrong one and the query stops with a hint, rather than
-- returning garbled names.
--
-- Run from the repository root:
--   duckdb -unsigned -bail -cmd "LOAD erpl_idoc" < examples/06_code_pages/code_pages.sql
-- ============================================================================

SET VARIABLE dict = 'test/fixtures/flight_dict.csv';

-- the same passenger, written by three different producers
SELECT 'file port, code page 1100' AS producer, passname
FROM sap_idoc_read_segment('test/fixtures/w43_1100.idoc', 'E1BPSBONEW', getvariable('dict'), encoding := 'latin-1')
UNION ALL
SELECT 'file port, Unicode (UTF-8 lines)', passname
FROM sap_idoc_read_segment('test/fixtures/w43_utf8.idoc', 'E1BPSBONEW', getvariable('dict'))
UNION ALL
SELECT 'a Windows tool (cp1252)', passname
FROM sap_idoc_read_segment('test/fixtures/flight_latin1.idoc', 'E1BPSBONEW', getvariable('dict'), encoding := 'cp1252');

-- --- checks --------------------------------------------------------------------
-- a single-byte port and a Unicode port: the same name, field for field
SELECT CASE WHEN (SELECT list(value ORDER BY field_pos) FROM sap_idoc_read_fields('test/fixtures/w43_1100.idoc',
                                                         getvariable('dict'), encoding := 'latin-1'))
                 = (SELECT list(value ORDER BY field_pos) FROM sap_idoc_read_fields('test/fixtures/w43_utf8.idoc',
                                                         getvariable('dict')))
            THEN 'PASS a code page 1100 port and a Unicode port read to the same fields'
            ELSE error('FAIL 1100 vs UTF-8') END AS check_ports;

SELECT CASE WHEN (SELECT passname FROM sap_idoc_read_segment('test/fixtures/w43_utf8.idoc', 'E1BPSBONEW',
                                                             getvariable('dict'))) = 'W43 Müller Äöüß'
            THEN 'PASS UTF-8 lines are sliced by character: fields after an umlaut are not shifted'
            ELSE error('FAIL UTF-8 slicing') END AS check_utf8;

-- cp1252 and latin-1 differ only in 0x80-0x9F: here € and Ÿ
SELECT CASE WHEN (SELECT passname FROM sap_idoc_read_segment('test/fixtures/flight_latin1.idoc', 'E1BPSBONEW',
                                                             getvariable('dict'), encoding := 'cp1252')) = 'MÜ€äŸ'
            THEN 'PASS cp1252 reads 0x80 as € and 0x9F as Ÿ'
            ELSE error('FAIL cp1252') END AS check_cp1252;

SELECT CASE WHEN (SELECT length(passname) FROM sap_idoc_read_segment('test/fixtures/flight_latin1.idoc', 'E1BPSBONEW',
                                                                     getvariable('dict'), encoding := 'latin-1')) = 5
            THEN 'PASS latin-1 reads the same bytes as control characters, as SAP itself would'
            ELSE error('FAIL latin-1') END AS check_latin1;
