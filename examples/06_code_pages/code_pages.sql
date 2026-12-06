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
-- Reading single-byte text as UTF-8 (the default) stops the query with a hint.
-- latin-1 and cp1252 accept every byte, though: read a file with the wrong one of
-- those and the names come out garbled, without an error -- check a known name.
--
-- Run from the repository root:
--   duckdb -unsigned -bail -cmd "LOAD erpl_idoc" < examples/06_code_pages/code_pages.sql
-- ============================================================================

SET VARIABLE dict = 'test/fixtures/flight_dict.csv';

-- passengers written by three producers: the same name by a code page 1100 port and a
-- Unicode port, and a name with the bytes 0x80 and 0x9F by a Windows tool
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

-- a UTF-8 file read as latin-1: garbled, not an error -- the reason to check a known name
SELECT CASE WHEN (SELECT passname FROM sap_idoc_read_segment('test/fixtures/w43_utf8.idoc', 'E1BPSBONEW',
                                                             getvariable('dict'), encoding := 'latin-1'))
                 LIKE 'W43 MÃ¼ller%'
            THEN 'PASS UTF-8 read as latin-1 gives MÃ¼ller, with no error'
            ELSE error('FAIL expected mojibake') END AS check_wrong_code_page;

-- cp1252 and latin-1 differ only in 0x80-0x9F: here € and Ÿ
SELECT CASE WHEN (SELECT passname FROM sap_idoc_read_segment('test/fixtures/flight_latin1.idoc', 'E1BPSBONEW',
                                                             getvariable('dict'), encoding := 'cp1252')) = 'MÜ€äŸ'
            THEN 'PASS cp1252 reads 0x80 as € and 0x9F as Ÿ'
            ELSE error('FAIL cp1252') END AS check_cp1252;

-- the same bytes as latin-1: control characters, as a non-Unicode SAP reads them -- no error
SELECT CASE WHEN (SELECT length(passname) FROM sap_idoc_read_segment('test/fixtures/flight_latin1.idoc', 'E1BPSBONEW',
                                                                     getvariable('dict'), encoding := 'latin-1')) = 5
            THEN 'PASS latin-1 reads 0x80 and 0x9F as control characters, as SAP itself would'
            ELSE error('FAIL latin-1') END AS check_latin1;
