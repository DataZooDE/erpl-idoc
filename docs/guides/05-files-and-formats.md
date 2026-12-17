# 5 · Files and formats

## Framing

An IDoc file is laid out in one of three ways. The readers detect which:

| Framing | What it is | Written by |
|---|---|---|
| fixed | records back to back: 524 bytes for the control record, 1063 per data record | classic file ports, many middleware tools |
| `lf` / `crlf` | one record per line | SAP's file port (`TRANSFER … LENGTH SEGLEN + 63`), so a data record is only as long as its segment |
| IDoc-XML | `<IDOC BEGIN="1">…` | XML ports, B2B gateways |

```sql
SELECT segnam, length(sdata) AS sdata_chars FROM sap_idoc_read('sap_port_utf8.idoc');
```

A short line from a file port is padded to the full record, which is what the missing tail of
`SDATA` is. `framing := 'fixed' | 'lf' | 'crlf'` overrides the detection.

## Segment type or segment definition

SAP knows a segment under two names: its **type** (`E1EDK01`, `Z1MARAM`), which EDID4 stores and
IDoc-XML uses, and its **definition** (`E2EDK01005`, `Z2MARAM000`). The definition is the type with
its `1` turned into a `2`, plus a three-digit version, one for each release that changed the
segment. SAP's file port writes the definition into `SEGNAM`.

Every function that works from a dictionary reads a definition as its type and reports the type:
`sap_idoc_read_fields`, `sap_idoc_read_segment`, `sap_idoc_decode`, `sap_idoc_decode_fields`,
`sap_idoc_validate` and `sap_idoc_to_xml`. A file from a file port therefore reads like EDID4:

```sql
SELECT DISTINCT segnam FROM sap_idoc_read('sap_port_zmatmas05.idoc');          -- Z2MARAM000, Z2MAKTM000, ...
SELECT segnum, segnam, value
FROM sap_idoc_read_fields('sap_port_zmatmas05.idoc', 'zmatmas05.dict.csv')
WHERE field_name = 'MAKTX';                                                     -- Z1MAKTM
```

A definition maps to its type in one of two ways:
- by the dictionary's `segdef` column, which `sap_idoc_dictionary` and `sap_idoc_structure` fill;
- by the naming rule, for a definition of another release (`E2EDK01004` with a dictionary that has
  `E2EDK01005`), or for a dictionary without `segdef`. A later release only appends fields to a
  segment, so the dictionary's fields slice the older record too; the fields it lacks read empty.

`sap_idoc_read_segment` takes either name. `sap_idoc_read` and `sap_idoc_read_raw` use no
dictionary, so they show `SEGNAM` as the file has it.

## Code pages

`encoding` says how bytes become characters: `'utf-8'` (the default), `'latin-1'`, `'cp1252'` or
`'ascii'`.

```sql
SELECT passname FROM sap_idoc_read_segment('flight_latin1.idoc', 'E1BPSBONEW', 'flight.dict.csv', encoding := 'cp1252');
```

- **A non-Unicode SAP**, or a file port with a single-byte code page, writes one byte per
  character: use `'latin-1'`. That is how SAP itself reads such bytes, so `0x80` is a control
  character, not `€`.
- **Windows tools** write cp1252, where `0x80`–`0x9F` are `€ ‚ „ … ‹ Ÿ` and the like.
- **A Unicode SAP's file port** writes UTF-8, one record per line, with widths counted in
  characters: an umlaut is two bytes but one position. Such lines are sliced by character, so the
  fields after an umlaut stay in place.

Choose the code page for the file's producer. Reading single-byte text as `'utf-8'` (the
default) or `'ascii'` stops the query with a hint. `'latin-1'` and `'cp1252'`, though, accept every
byte, so reading with the wrong one of those gives wrong characters, not an error: `Müller` from a
UTF-8 file read as latin-1 comes out `MÃ¼ller`. Check one known name when you settle on a code page
for a partner's files.

One case cannot be told apart: a line of exactly 1063 bytes with multi-byte characters in it is
read as a line in byte widths, so the fields after the first umlaut shift. That happens only when
the characters missing from a short segment are made up exactly by multi-byte ones; check a known
field when a partner's file port writes UTF-8.

A UTF-8 byte-order mark (BOM) at the start of a file, as some Windows tools write, is skipped.
So are blank lines in a file with one record per line.

## IDoc-XML

```sql
SELECT left(xml, 60) AS xml_start FROM sap_idoc_to_xml('flight.idoc', 'flight.dict.csv');
```

`sap_idoc_xml_to_records(xml_path, dict)` goes the other way, to records that `COPY … (FORMAT
sap_idoc)` writes as a flat file. `sap_idoc_read_xml(path)` reads an XML IDoc generically, without
a dictionary.

## Many files, archives, remote stores

Every flat-file reader takes a path, a glob, or a list of globs, and reads in parallel in constant
memory: one thread per file, and several for a large file (see [`erpl_idoc_split_size`](../reference/settings.md#erpl_idoc_split_size) and the
[function reference](../reference/functions.md#arguments-shared-by-many-functions)). `filename := true` adds the source. `document_key` numbers the IDocs
within each file, so join on `(filename, document_key)`:

```sql
SELECT regexp_extract(c.filename, '[^/]+$') AS file, c.document_key, c.idoctyp, count(*) AS segments
FROM sap_idoc_read_control('inbox/*.idoc', filename := true) c
JOIN sap_idoc_read('inbox/*.idoc', filename := true) s USING (filename, document_key)
GROUP BY ALL ORDER BY file;
```

The readers keep the order of the files and of their records, so a `COPY` or `CREATE TABLE AS`
keeps it too (unless `SET preserve_insertion_order = false`). A query with joins or aggregates
needs its own `ORDER BY`.

Remote stores work through DuckDB's filesystems. Load `httpfs` (or the Azure or GCS extension)
and create a secret:

```sql
SELECT count(*) FROM sap_idoc_read_control('s3://my-bucket/idocs/2026/*.idoc');
```

## Damaged files

A damaged **fixed-width** file stops the query with an error naming the file and the byte where
the damage is: the file ends inside a record (truncated), or a record is neither a control record
nor a data record (a byte missing or extra before it, so everything after would be read shifted).
`lenient := true` instead reads the records up to the damage:

```sql
SELECT count(*) AS complete_records FROM sap_idoc_read_raw('truncated.idoc', lenient := true);
```

What `lenient` cannot do:
- **Tell you that the last IDoc lost segments.** An IDoc cut after a complete record comes back
  looking whole. Compare the record count with what the sender reported.
- **Recover the records after a byte missing or added mid-file.** Everything after the damage is
  shifted; `lenient` stops there, so the IDocs after it are not read at all.
- **Recognise a cut final line in a line-framed file.** The file port's short lines are padded to
  a full record, so a final line cut in the middle, with no line break after it, reads like a short
  record: its missing fields come back blank. A file the sender wrote completely ends in a line
  break.

With `typed := true`, a date, time or decimal that isn't what the dictionary says (`20300231`,
`12.5x`) stops the query, naming the file, the segment and the field. `strict := false` reads such
values as NULL instead. NUMC fields are read as text, so letters in a NUMC field are not an error
when reading: `sap_idoc_validate` reports them (`numc_invalid`).

## Byte for byte

`sap_idoc_read_raw` returns each record's exact bytes, and `COPY (SELECT raw_record …) TO …
(FORMAT sap_idoc)` writes them back. A fixed-width file read and written again is identical, byte
for byte. A line-framed file needs the same `framing` on the way out, and a file port's
segment-length lines also the `dict`, to come back identical.

Between flat and IDoc-XML (`flat → xml → flat`, and `xml → flat`) the result is identical byte for
byte for IDocs that are:
- of one basic type and canonically numbered: sequential `SEGNUM`, `PSGNUM` consistent with the
  hierarchy, the data records' `MANDT`/`DOCNUM` equal to the control record's, fixed-width framing;
- fully described by the dictionary, whose fields cover the `SDATA` bytes in use.

The XML form carries only the dictionary's fields and trims trailing blanks; the flat side is
rebuilt with recomputed `SEGNUM`/`PSGNUM`. So `SDATA` bytes no field covers, and XML elements the
dictionary doesn't know for a known segment, are dropped without error. A segment missing from the
dictionary altogether raises an error naming the document and segment when it has data; it is never
silently emptied. Segments without data convert regardless.

IDocs written by `erpl_idoc`, including ones converted from XML, were accepted by SAP inbound
processing on an A4H trial system (`IDOC_INBOUND_WRITE_TO_DB`, through a small ABAP helper in
`test/e2e/` that first normalizes the document number, `MANDT`, `DIRECT` and `STATUS`), not mocks.
That is one SAP release and a handful of IDoc types, not a certification.

## Embedding erpl_idoc in a service

A service that runs erpl_idoc for its users (an API, a gateway, a multi-tenant notebook host)
sets two settings once, before it hands out connections, and then locks the configuration:

```sql
CREATE TABLE my_dict AS SELECT * FROM read_csv('flight.dict.csv');
SET erpl_idoc_query_arguments = false;               -- refuse '(SELECT …)' dictionary and structure arguments
SET erpl_idoc_inherit_states = 'my_guard, my_audit'; -- the ClientContextState keys your host registers
SET lock_configuration = true;                       -- from here on, no SET or RESET changes them

SELECT count(*) FROM sap_idoc_read_fields('flight.idoc', 'flight.dict.csv'); -- a file still works
SELECT count(*) FROM sap_idoc_read_fields('flight.idoc', 'my_dict');         -- a table or view too
```

**`erpl_idoc_query_arguments`** (BOOLEAN, default `true`). A dictionary or structure argument may
be a query in parentheses, `'(SELECT * FROM my_dict WHERE …)'`. Even when it is allowed, it must
parse as exactly one `SELECT`: a `;`, an unbalanced `)` or another statement is refused before
anything runs ("is not one query"). A host that passes arguments its users typed sets it to
`false`; a query argument is then refused at bind, and files, tables and views work as before:

```sql
SELECT count(*) FROM sap_idoc_read_fields('flight.idoc', '(SELECT * FROM my_dict)');
```

**`erpl_idoc_inherit_states`** (VARCHAR, comma-separated, default empty). erpl_idoc reads
dictionaries, segment trees and the EDID4 batches of `sap_idoc_sap_records` on a connection it opens
for itself, because DuckDB cannot run a second query on the caller's connection while the caller's
query runs. That connection carries the caller's session settings. A host that tells callers apart
by `ClientContextState` entries on their connection (a guard that checks what a caller may read,
an audit log) lists the entries' keys here; the caller's entries under those keys are then shared
with that connection, so the host sees these reads as the caller's.
- Only entries the caller has are carried over. A key the caller has no entry under (a typo too)
  is skipped without an error, and that connection has no entry under it.
- The entries are shared, not copied, so their callbacks run for that connection's queries too,
  all inside the caller's statement: after the caller's `QueryBegin`, per query of that connection
  `TransactionBegin`, `QueryBegin`, `TransactionCommit` (or `TransactionRollback`), `QueryEnd` (in
  this order on DuckDB 1.x; 2.0 arranges them differently), and on every DuckDB line all of them
  before the caller's `QueryEnd`.
- A dictionary read makes one to three such queries; `sap_idoc_sap_records` one per batch of IDocs.
  They come from worker threads, possibly at the same time, so the callbacks must be thread-safe.

**Both settings hold for the whole database.** `SET` and `SET GLOBAL` work; `SET SESSION` is
refused, so one caller cannot loosen them for its own connection. DuckDB checks `lock_configuration`
before any `SET` or `RESET`, so after `SET lock_configuration = true` neither setting changes any
more.
