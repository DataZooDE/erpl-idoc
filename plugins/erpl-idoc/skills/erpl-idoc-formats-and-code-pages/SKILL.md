---
name: erpl-idoc-formats-and-code-pages
description: >
  Converting IDocs between flat files and IDoc-XML and reading them in the right code page with erpl_idoc:
  sap_idoc_to_xml(flat_path, dict, encoding), sap_idoc_xml_to_records(xml_path, dict) into COPY … (FORMAT
  sap_idoc), sap_idoc_read_xml, byte-exact round trips with sap_idoc_read_raw, framing ('fixed', 'lf', 'crlf')
  and SAP file-port files (segment-length UTF-8 lines, COPY framing 'lf' with dict), and encoding := 'utf-8' |
  'latin-1' | 'cp1252' | 'ascii' for non-Unicode SAP systems, Windows tools and Unicode file ports. Use when a
  partner wants IDoc-XML, an XML IDoc must become a flat file, names come out garbled (MÃ¼ller), or the error
  is "IDoc text is not valid UTF-8", "is IDoc-XML: use sap_idoc_read_xml", "has data but is not in the
  dictionary", "a record holds multi-byte UTF-8 characters … pass framing 'lf'", or a copied file is not
  identical. For reading flat files in general use erpl-idoc-read-files; for status 51 and damaged files
  erpl-idoc-validate-and-repair.
user-invocable: false
---

# erpl-idoc — Formats and Code Pages Cheat Sheet

An IDoc travels as one of three layouts: **fixed width** (524 bytes per control record, 1063 per data record,
back to back), **one record per line** (SAP's file port: each data record only as long as its segment), or
**IDoc-XML**. The flat readers detect the first two; XML has its own functions. Which characters the bytes
are depends on who wrote the file, and only you know that: `encoding :=` says it.

## Critical gotchas

1. **Pick the code page for the producer, then check a known name.** Reading single-byte text as `'utf-8'`
   (the default) or `'ascii'` stops with a hint. `'latin-1'` and `'cp1252'` accept every byte, so the wrong one
   of those gives wrong characters without an error: a UTF-8 `Müller` read as latin-1 is `MÃ¼ller`.
   With the default `'utf-8'` erpl_idoc never mis-decodes silently, so garbage a user already saw comes from
   a wrong single-byte pick or another tool. latin-1 turns `0x80`–`0x9F` into invisible control characters:
   look at the code points with `encode(passname)` (a cast to BLOB fails on such strings).
2. **A non-Unicode SAP means `'latin-1'`, a Windows tool `'cp1252'`.** They differ only in `0x80`–`0x9F`:
   cp1252 has `€ ‚ „ … ‹ Ÿ` there, latin-1 control characters, which is how SAP itself reads such bytes.
3. **A Unicode SAP's file port writes UTF-8 lines with widths in characters.** An umlaut is two bytes in one
   position; such lines are sliced by character, so later fields do not shift. One case cannot be told apart:
   a line of exactly 1063 (or 524) *bytes* containing multi-byte characters is sliced by bytes. Check a known
   field for a partner whose file port writes UTF-8.
4. **Fixed width holds single-byte text only.** `COPY … (FORMAT sap_idoc)` without `framing` refuses a record
   with an umlaut (it would be 1068 bytes for 1063 characters). Write `framing 'lf', dict '<dictionary>'`, the
   file-port shape, which is also what a Unicode SAP reads.
5. **Output text is UTF-8.** `sap_idoc_to_xml` always writes UTF-8 XML, and `sap_idoc_xml_to_records` and the
   encoders produce UTF-8 records; COPY has no code-page option. Only `sap_idoc_read_raw` keeps a file's
   original bytes, so read_raw → COPY reproduces a latin-1 file unchanged.
6. **XML: one basic type per document, one file per call.** The XML functions take one path (no glob, no
   list) and read it one IDoc at a time, so size does not matter; `sap_idoc_to_xml` returns the whole document
   as one value. Namespaced types are written as ABAP does, `/` → `_-` (`<_-BA1_-F4_FX_CREATE01>`).
7. **XML carries only the dictionary's fields.** A segment with data that the dictionary does not know is an
   error naming it. SDATA bytes outside every field, XML elements the dictionary does not know for a known
   segment, and trailing blanks are dropped without error.
8. **Flat → XML → flat is byte-exact only for canonical IDocs**: one basic type, sequential `SEGNUM`,
   consistent `PSGNUM`, data records' `MANDT`/`DOCNUM` equal to the control record's, fixed width, and every
   used SDATA byte inside a dictionary field. The flat side is rebuilt with recomputed numbers.

## Which code page

```sql
-- the same name read three ways: the right one is the one that reads true
SELECT 'cp1252' AS encoding, passname
FROM sap_idoc_read_segment('flight_latin1.idoc', 'E1BPSBONEW', 'flight.dict.csv', encoding := 'cp1252')
UNION ALL
SELECT 'latin-1', passname
FROM sap_idoc_read_segment('flight_latin1.idoc', 'E1BPSBONEW', 'flight.dict.csv', encoding := 'latin-1');

-- a Unicode file port's UTF-8 lines: the default, sliced by character
SELECT passname FROM sap_idoc_read_segment('sap_port_utf8.idoc', 'E1BPSBONEW', 'flight.dict.csv');
```

| Producer | `encoding` |
|---|---|
| non-Unicode SAP, or a file port with a single-byte code page (1100) | `'latin-1'` |
| Windows tools, many middleware exports | `'cp1252'` |
| Unicode SAP's file port, modern middleware | `'utf-8'` (default) |
| strictly 7-bit partner, as a check | `'ascii'` |

A UTF-8 byte-order mark at the start of a file is skipped, and so are blank lines in a line-framed file.
Every flat reader, `sap_idoc_decode_fields`, `sap_idoc_control_fields`/`sap_idoc_data_fields`,
`sap_idoc_to_xml` and the senders take `encoding`.

## Framing

```sql
-- a file-port file: short lines padded to the full record when read
SELECT segnam, length(sdata) AS sdata_chars FROM sap_idoc_read('sap_port_utf8.idoc');
SELECT record_type, octet_length(raw_record) AS bytes FROM sap_idoc_read_raw('sap_port_utf8.idoc');
```

`framing := 'fixed' | 'lf' | 'crlf'` overrides detection; forcing the wrong one fails with "malformed
terminated IDoc record". Damaged files (truncated, misaligned) belong to `erpl-idoc-validate-and-repair`.

## Flat → IDoc-XML

```sql
SELECT left(xml, 60) AS xml_start FROM sap_idoc_to_xml('flight.idoc', 'flight.dict.csv');

-- write it to a file: one value, no header, no quoting, so nothing is escaped;
-- rtrim: the value already ends in a newline and CSV would add a second one
COPY (SELECT rtrim(xml, chr(10)) FROM sap_idoc_to_xml('flight.idoc', 'flight.dict.csv'))
  TO 'out_flight.xml' (FORMAT csv, HEADER false, QUOTE '');
```

## IDoc-XML → flat, and reading XML

```sql
-- generic long rows, no dictionary: segnam, hlevel, field_name, value
SELECT segnam, field_name, value FROM sap_idoc_read_xml('flight.xml') WHERE segnam <> 'EDI_DC40';

-- the control record of an XML IDoc reads like a flat one
SELECT idoctyp, mestyp, sndprn FROM sap_idoc_read_control('flight.xml');

-- records for COPY: a fixed-width file, here identical to flight.idoc
COPY (SELECT raw_record FROM sap_idoc_xml_to_records('flight.xml', 'flight.dict.csv'))
  TO 'from_xml.idoc' (FORMAT sap_idoc);
SELECT count(DISTINCT md5(content)) = 1 AS identical FROM read_blob(['flight.idoc', 'from_xml.idoc']);
```

To validate or decode XML, land its records first: `CREATE TABLE recs AS SELECT * FROM
sap_idoc_xml_to_records(…)`, then `sap_idoc_validate('recs', …)` or `sap_idoc_decode_fields('recs', …)`.

## Byte-exact copies

```sql
-- fixed width: read_raw -> COPY reproduces the file byte for byte, whatever its code page
COPY (SELECT raw_record FROM sap_idoc_read_raw('flight_latin1.idoc')) TO 'copy_latin1.idoc' (FORMAT sap_idoc);

-- a file-port file needs the same framing and the dictionary on the way out
COPY (SELECT raw_record FROM sap_idoc_read_raw('sap_port_utf8.idoc'))
  TO 'copy_port.idoc' (FORMAT sap_idoc, framing 'lf', dict 'flight.dict.csv');

SELECT md5(content) AS md5, filename FROM read_blob(['flight_latin1.idoc', 'copy_latin1.idoc',
                                                     'sap_port_utf8.idoc', 'copy_port.idoc']);
```

A line-framed file whose last line has no line break cannot be reproduced exactly.

## Re-encode a single-byte file for a Unicode SAP

A cp1252 or latin-1 file becomes a UTF-8 file-port file through XML, which decodes with `encoding` and
writes UTF-8:

```sql
COPY (SELECT rtrim(xml, chr(10)) FROM sap_idoc_to_xml('flight_latin1.idoc', 'flight.dict.csv', encoding := 'cp1252'))
  TO 'flight_cp1252.xml' (FORMAT csv, HEADER false, QUOTE '');
COPY (SELECT raw_record FROM sap_idoc_xml_to_records('flight_cp1252.xml', 'flight.dict.csv'))
  TO 'flight_utf8_port.idoc' (FORMAT sap_idoc, framing 'lf', dict 'flight.dict.csv');
SELECT passname FROM sap_idoc_read_segment('flight_utf8_port.idoc', 'E1BPSBONEW', 'flight.dict.csv');
```

The same gotcha 8 limits apply: the file must be canonically numbered and fully described by the dictionary.

## Lossless check, field by field

```sql
CREATE OR REPLACE TABLE back AS SELECT * FROM sap_idoc_xml_to_records('out_flight.xml', 'flight.dict.csv');
SELECT count(*) AS differences FROM (
  (SELECT document_key, segnam, field_name, value FROM sap_idoc_read_fields('flight.idoc', 'flight.dict.csv')
   EXCEPT ALL
   SELECT document_key, segnam, field_name, value FROM sap_idoc_decode_fields('back', 'flight.dict.csv'))
  UNION ALL
  (SELECT document_key, segnam, field_name, value FROM sap_idoc_decode_fields('back', 'flight.dict.csv')
   EXCEPT ALL
   SELECT document_key, segnam, field_name, value FROM sap_idoc_read_fields('flight.idoc', 'flight.dict.csv')));
```

CSV and JSON for partners who take neither flat nor XML: `erpl-idoc-read-files` ("Export").

## When it fails

| Error / symptom | Cause | Fix |
|---|---|---|
| `IDoc text is not valid UTF-8; … pass encoding := 'latin-1' or 'cp1252'` | single-byte file read as UTF-8 | `encoding :=` for the producer (gotcha 2) |
| `IDoc text is not ASCII` | `encoding := 'ascii'` on 8-bit text | the producer's real code page |
| `MÃ¼ller`, or `€` where a control character belongs | wrong one of latin-1/cp1252/utf-8, no error | gotcha 1: check a known name |
| Fields after an umlaut shifted | a 1063-byte UTF-8 line sliced by bytes (gotcha 3) | ask the partner for segment-length lines; check a known field |
| `a record holds multi-byte UTF-8 characters … pass framing 'lf' or 'crlf'` | fixed-width COPY of UTF-8 text | `framing 'lf', dict '<dictionary>'` |
| `'x.xml' is IDoc-XML: use sap_idoc_read_xml(...)` | XML passed to a flat reader | XML functions |
| `segment 'X' … has data but is not in the dictionary` (to_xml) / `has fields but is not in the dictionary` (xml_to_records) | dictionary of another type or without the extension | the file's own dictionary (`erpl-idoc-setup`) |
| `Cannot open file "*.xml"` | glob passed to an XML function | one call per file |
| Copied file differs | LF/CRLF file copied without `framing`/`dict`, or a last line without a break | the matching `framing` and `dict` |
| XML round trip loses a value | bytes outside dictionary fields, or a non-canonical IDoc (gotchas 7, 8) | fix numbering (`erpl-idoc-build-outbound`), complete the dictionary |

## Related

- `erpl-idoc-read-files`: reading, searching, exporting to Parquet/CSV/JSON.
- `erpl-idoc-build-outbound`: writing files SAP accepts (framing, `dict`, `file_column`).
- `erpl-idoc-validate-and-repair`: damaged files and SAP's syntax check.
- `erpl-idoc-setup`: the dictionary these conversions need.
