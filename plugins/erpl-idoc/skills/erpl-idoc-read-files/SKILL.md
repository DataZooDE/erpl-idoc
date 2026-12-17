---
name: erpl-idoc-read-files
description: >
  Reading IDoc files into tables with erpl_idoc: sap_idoc_read_control (all 36 EDI_DC40 fields),
  sap_idoc_read (segments, no dictionary), sap_idoc_read_segment(path, segnam, dict, typed := true,
  strict := false), sap_idoc_read_fields(path, dict, include_unknown := false), sap_idoc_read_raw (exact bytes),
  filename := true, globs and LISTs of paths, decoding records already in a table with sap_idoc_decode_fields,
  sap_idoc_decode and sap_idoc_control_fields / sap_idoc_data_fields, archive inventory and search by business
  value or ARCKEY, large files (erpl_idoc_split_size, erpl_idoc_split_threads), and exporting to Parquet, CSV or
  JSON. Use when someone asks "what is in this IDoc file / folder", "which IDoc types did partner X send",
  "find the IDoc with order 4711", wants IDoc segments as columns, or gets "dictionary has no fields for
  segment", "has invalid value … pass strict := false", or duplicated rows when joining files. For damaged
  files and status 51 use erpl-idoc-validate-and-repair; for IDoc-XML and code pages
  erpl-idoc-formats-and-code-pages.
user-invocable: false
---

# erpl-idoc — Reading IDoc Files Cheat Sheet

Every flat-file reader takes a path, a glob or a `LIST` of paths, detects each file's framing (fixed width,
LF or CRLF lines), and reads in parallel in constant memory. Start without a dictionary (control record,
segments), then add the type's segment dictionary for named and typed fields (`erpl-idoc-setup` says where
it comes from).

## Critical gotchas

1. **`document_key` restarts in every file.** Across files, an IDoc is `(filename, document_key)`: pass
   `filename := true` to both readers and join `USING (filename, document_key)`, or rows multiply.
2. **SAP's numbers come back as text.** The readers return `segnum`, `psgnum` and `hlevel` as the file holds
   them, zero- or blank-padded (`'000002'`, `'     2'`, depending on the producer); cast them
   (`segnum::INT`) for arithmetic and comparison, never compare the text. `sap_idoc_validate` and `sap_idoc_number`
   return integers.
3. **`typed := true` stops at the first bad value.** A date like `20300231` or `12.5x` in a decimal stops the
   query, naming field, value, segment, document and file. In an archive, add `strict := false` to read such
   values as NULL. NUMC stays text, so letters in a NUMC field are not a read error (validation finds them).
4. **The dictionary must match the file's type.** `sap_idoc_read_segment` fails on a segment the dictionary
   does not describe. `sap_idoc_read_fields` returns such a segment as one row with `field_name` NULL and its
   text as `value`; `include_unknown := false` drops it. A segment absent from a file gives zero rows, not an
   error.
5. **Column names differ by reader.** `sap_idoc_read_segment` returns lower-case columns (`passname`);
   `sap_idoc_read_fields` returns `field_name` as the dictionary spells it (`'PASSNAME'`). The segment name
   argument is case-insensitive.
6. **A damaged or foreign file stops the query.** A truncated or misaligned fixed-width file raises an error
   naming the file and the byte; text that is not UTF-8 raises one with an `encoding :=` hint; an IDoc-XML
   file is refused by the flat readers. See the table at the end.
7. **`sap_idoc_decode` needs a constant segment name.** It reads the dictionary once per call site: write
   `sap_idoc_decode('E1BPSBONEW', sdata, dict)` and filter `WHERE segnam = 'E1BPSBONEW'` first; a column as
   `segnam` is refused.
8. **Order is kept, until you join.** Readers keep file and record order, so `CREATE TABLE AS` and `COPY` keep
   it. Joins and aggregates need their own `ORDER BY`.
9. **A file-port file names segment definitions.** SAP's file port writes `SEGNAM` as the definition
   (`Z2MARAM000`, `E2EDK01005`), EDID4 and IDoc-XML as the type (`Z1MARAM`, `E1EDK01`). The dictionary readers
   (`sap_idoc_read_fields`, `_read_segment`, `_decode`, `_decode_fields`, `_validate`, `_to_xml`) resolve a
   definition to its type, by the dictionary's `segdef` or SAP's naming rule (another release's version
   too), and report the type; filter on `'Z1MARAM'`, not `'Z2MARAM000'`. `sap_idoc_read` and `_read_raw` show
   `SEGNAM` as written.

## First look at one file

```sql
-- who sent what: the control record (all 36 EDI_DC40 fields; flat or XML)
SELECT docnum, idoctyp, cimtyp, mestyp, sndprn, rcvprn, credat, arckey
FROM sap_idoc_read_control('flight.idoc');

-- the segments and their tree, no dictionary needed
SELECT segnum, repeat('  ', hlevel::INT - 1) || segnam AS segment, psgnum, left(sdata, 30) AS sdata_start
FROM sap_idoc_read('flight.idoc');
```

## Named and typed fields

```sql
-- one segment type as a table, VARCHAR columns
SELECT airlineid, connectid, flightdate, class, passname
FROM sap_idoc_read_segment('flight.idoc', 'E1BPSBONEW', 'flight.dict.csv');

-- DATS -> DATE, TIMS -> TIME, DEC/CURR/QUAN -> DECIMAL (when the dictionary has decimals)
SELECT flightdate, typeof(flightdate) AS type, passbirth
FROM sap_idoc_read_segment('flight.idoc', 'E1BPSBONEW', 'flight.dict.csv', typed := true);

-- every field of every segment, one row each: for search, diffs, audits
SELECT segnam, field_name, datatype, value
FROM sap_idoc_read_fields('flight.idoc', 'flight.dict.csv')
WHERE value <> '' ORDER BY segnum, field_pos;
```

```sql
-- a file SAP's file port wrote: Z2MAKTM000 in the file, Z1MAKTM in the result
SELECT segnum, segnam, value
FROM sap_idoc_read_fields('sap_port_zmatmas05.idoc', 'zmatmas05.dict.csv')
WHERE field_name = 'MAKTX';
```

A header with its items: read both segment types and join on `document_key` (plus `filename` across files)
and the item's `psgnum` = the header's `segnum` when a type has several headers per IDoc.

## A folder or archive: inventory and search

```sql
-- which types came in, from whom, how many
SELECT idoctyp, mestyp, sndprn AS sender, count(*) AS idocs, count(DISTINCT filename) AS files
FROM sap_idoc_read_control('inbox/*.idoc', filename := true)
GROUP BY ALL ORDER BY idocs DESC, idoctyp;

-- IDocs and segments per file
SELECT regexp_extract(filename, '[^/]+$') AS file, count(DISTINCT document_key) AS idocs, count(*) AS segments
FROM sap_idoc_read('inbox/*.idoc', filename := true)
GROUP BY ALL ORDER BY file;

-- control data next to segment data across files: join on (filename, document_key)
SELECT regexp_extract(c.filename, '[^/]+$') AS file, c.document_key, c.arckey, s.passname, s.flightdate
FROM sap_idoc_read_control(['flight.idoc', 'flight_utf8.idoc', 'inbox/*.idoc'], filename := true) c
JOIN sap_idoc_read_segment(['flight.idoc', 'flight_utf8.idoc', 'inbox/*.idoc'], 'E1BPSBONEW', 'flight.dict.csv',
                           filename := true, typed := true, strict := false) s
  USING (filename, document_key)
ORDER BY file;

-- find a document by any field value, without knowing the segment
SELECT regexp_extract(filename, '[^/]+$') AS file, document_key, segnam, field_name, value
FROM sap_idoc_read_fields(['flight.idoc', 'flight_utf8.idoc', 'inbox/*.idoc'], 'flight.dict.csv',
                          filename := true, include_unknown := false)
WHERE value ILIKE '%müller%';
```

The partner's own reference is usually the control record's `arckey`:
`… FROM sap_idoc_read_control('<archive glob>', filename := true) WHERE arckey = 'AG-1003'`. For a recurring
archive, land the inventory in a table once (`CREATE TABLE inventory AS …`) and search that. Remote stores
work once `httpfs` (or the Azure/GCS extension) is loaded and a secret exists:

```text
SELECT filename, idoctyp FROM sap_idoc_read_control('s3://bucket/idocs/*.idoc', filename := true);
```

## Records already in a table

Records from a queue, from SAP (`sap_idoc_sap_records`) or built in SQL decode like a file. A relation
shaped like `sap_idoc_read_raw` (`document_key, record_type, raw_record`) goes to `sap_idoc_decode_fields`;
single records go to the scalar decoders. `sap_idoc_decode_fields` keeps the relation's other columns
after its nine (`record_index`, `filename`, a DOCNUM): every file numbers its IDocs from `document_key` 1,
so group or join records of several files by `(filename, document_key, segnum)`. On a name clash the
decoded column wins.

```sql
CREATE TABLE queue AS SELECT * FROM sap_idoc_read_raw('flight.idoc', filename := true);

-- the long rows of sap_idoc_read_fields, from a table, with the table's filename
SELECT filename, segnam, field_name, value FROM sap_idoc_decode_fields('queue', 'flight.dict.csv') WHERE value <> '';

-- one record's envelope fields as a STRUCT
SELECT sap_idoc_control_fields(raw_record).idoctyp AS idoctyp FROM queue WHERE record_type = 'C';
SELECT d.segnam, d.segnum, d.psgnum FROM (SELECT sap_idoc_data_fields(raw_record) AS d FROM queue WHERE record_type = 'D');

-- one segment's SDATA as a typed STRUCT (constant segment name, gotcha 7)
CREATE TABLE segs AS SELECT * FROM sap_idoc_read('flight.idoc');
SELECT b.passname, b.flightdate
FROM (SELECT sap_idoc_decode('E1BPSBONEW', sdata, 'flight.dict.csv', true) AS b FROM segs WHERE segnam = 'E1BPSBONEW');
```

`sap_idoc_read_raw` returns each record's exact bytes (`record_index` 0 is the control record); it is the
source for byte-exact copies (`erpl-idoc-formats-and-code-pages`).

## Export

```sql
COPY (SELECT * FROM sap_idoc_read_segment('flight.idoc', 'E1BPSBONEW', 'flight.dict.csv', typed := true))
  TO 'bookings.parquet';
COPY (SELECT c.arckey, c.credat, b.* FROM sap_idoc_read_control('flight.idoc') c
      JOIN sap_idoc_read_segment('flight.idoc', 'E1BPSBONEW', 'flight.dict.csv', typed := true) b USING (document_key))
  TO 'bookings.csv' (HEADER, DELIMITER ';');
SELECT count(*) AS rows FROM 'bookings.parquet';
```

JSON uses DuckDB's `json` extension (auto-loaded in a standard DuckDB), nesting with struct literals:

```text
COPY (SELECT arckey, {airline: airlineid, date: flightdate} AS flight, {name: passname} AS passenger FROM bookings)
  TO 'bookings.jsonl' (FORMAT json);
```

## Large files

A file from twice `erpl_idoc_split_size` (`'32MiB'`) on is read by up to `erpl_idoc_split_threads` (8; `0` = all
of DuckDB's) threads in ranges cut where an IDoc starts, when the scan has fewer files than threads. Every
thread of an order-keeping `COPY` or `CREATE TABLE AS` buffers its rows, so fewer threads use less memory;
`SET preserve_insertion_order = false` drops the ordering where it does not matter.

```sql
SET erpl_idoc_split_threads = 4;     -- less memory per order-keeping scan
SET erpl_idoc_split_size = '64MiB';  -- '0' = one thread per file
RESET erpl_idoc_split_threads;
RESET erpl_idoc_split_size;
```

## When it fails

| Error / symptom | Cause | Fix |
|---|---|---|
| `the file ends inside record #N (byte …)` | truncated, a byte missing/extra (BOM, CR, trimmed blanks), or other framing | `lenient := true` to read what is complete; see `erpl-idoc-validate-and-repair` |
| `malformed terminated IDoc record: got N bytes, expected 524` | `framing :=` forced to the wrong value | drop `framing`, it is detected |
| `IDoc text is not valid UTF-8; … pass encoding := 'latin-1' or 'cp1252'` | single-byte file | `encoding :=` for the producer (`erpl-idoc-formats-and-code-pages`) |
| `'x.xml' is IDoc-XML: use sap_idoc_read_xml(...)` | XML file to a flat reader | `sap_idoc_read_xml` / `sap_idoc_xml_to_records` |
| `dictionary has no fields for segment 'X'` | wrong type's dictionary, or extension segment | the dictionary of the file's `idoctyp`/`cimtyp` (`erpl-idoc-setup`) |
| `field 'F' (DATS) has invalid value … pass strict := false` | bad value with `typed := true` | `strict := false`, then find it with `sap_idoc_validate` |
| `sap_idoc_decode: segnam must be constant` | segment name from a column | literal segment name, filter rows first |
| Rows multiply after a join | joined on `document_key` alone across files | `filename := true` and `USING (filename, document_key)` |
| `Cannot open file "…"` | path relative to DuckDB's working directory, or a glob passed to an XML function | absolute path; XML functions take one file |
| Names come out `MÃ¼ller` | UTF-8 file read as latin-1/cp1252 (no error) | default `'utf-8'`; check a known name |

## Related

- `erpl-idoc-setup`: dictionaries, segment trees, the file-vs-table rule.
- `erpl-idoc-validate-and-repair`: damaged files, `lenient`, findings.
- `erpl-idoc-formats-and-code-pages`: IDoc-XML, encodings, byte-exact round trips.
- `erpl-idoc-pipelines`: a scheduled inbound folder job.
- `/erpl-idoc:inspect` for a quick look at one file.
