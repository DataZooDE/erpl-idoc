<a name="top"></a>

[![License: BSL 1.1](https://img.shields.io/badge/License-BSL%201.1-blue.svg)](LICENSE)
[![DuckDB](https://img.shields.io/badge/DuckDB-2.0.1%20%7C%201.5.6-green.svg)](https://duckdb.org)
[![Community Extension](https://img.shields.io/badge/DuckDB-Community%20Extension-informational.svg)](https://duckdb.org/community_extensions/)
[![Build](https://img.shields.io/badge/build-passing-brightgreen.svg)]()

# ERPL IDoc — Read & Write SAP IDoc files in DuckDB

**Turn SAP IDoc files into SQL tables — and SQL back into byte-valid IDoc files.**
`erpl_idoc` is a DuckDB extension for the SAP **IDoc** (Intermediate Document) format:
the fixed-width flat files and the self-describing IDoc-XML that ALE/EDI interfaces
exchange every day. Parse them, decode the opaque `SDATA` into named columns, generate
new IDocs from a query, and convert flat ⇄ XML — all in plain SQL, all offline. It’s the
document/EDI layer of the **erpl** SAP family (`erpl_rfc`, `erpl_odp`, `erpl_bics`), and
composes with `erpl_rfc` when you want live-SAP round trips.

<p align="center">
  <img src="assets/erpl_idoc_demo.gif" alt="erpl_idoc demo: read an IDoc file, decode SDATA into named columns, write a byte-exact IDoc back, and convert flat to IDoc-XML — all in DuckDB SQL" width="820">
</p>

> SEO topics: DuckDB SAP IDoc, read IDoc file SQL, parse EDI_DC40 EDI_DD40, IDoc flat file
> to table, IDoc XML to flat, generate IDoc from SQL, SAP ALE EDI DuckDB, decode SDATA,
> segment dictionary WE60, IDOCTYPE_READ_COMPLETE, IDoc round trip.

## ✨ Highlights

- **Read any IDoc file as a table** — one `SELECT` over a flat IDoc or IDoc-XML file.
- **Dictionary decode** — split the opaque 1000-char `SDATA` into named columns via a
  segment dictionary (text by default, or real `DATE`/`TIME`/`DECIMAL` with `typed := true`).
  The control record (`EDI_DC40`, all 36 fields) reads as named text columns too.
- **Write byte-valid IDocs from SQL** — `COPY (…) TO 'x.idoc' (FORMAT sap_idoc)` writes the
  records you give it and checks their widths. The encoders pad fields to their lengths; you
  supply the hierarchy (`SEGNUM`, `PSGNUM`, `HLEVEL`) — see
  *Generate an IDoc from SQL (from scratch)*.
- **Flat ⇄ IDoc-XML conversion** — modernize a flat interface to XML or vice versa. Exact
  for IDocs whose segments are fully described by the dictionary (see
  *Round-trip guarantees* below).
- **Byte-exact round trips** — `sap_idoc_read_raw → write` reproduces the input file bit-for-bit.
- **Offline & portable** — the core needs no SAP and no network; works on a detached,
  air-gapped host. See *Platforms and DuckDB versions* below.
- **Framing & encoding** — contiguous fixed-width or LF/CRLF ports (auto-detected);
  UTF-8, ASCII, `latin-1` and `cp1252` text; lenient mode for truncated files.
- **Composes with `erpl_rfc`** — fetch the dictionary from a live system in plain SQL.
  `erpl_idoc` itself never speaks RFC (see *Live SAP, cleanly separated* below).

---

## 🚀 Install

```sql
INSTALL erpl_idoc FROM community;
LOAD erpl_idoc;
```

That’s it — no SAP connection required to read, write, or convert IDoc files.

### Platforms and DuckDB versions

CI builds and deploys the extension for **DuckDB v2.0.1** and **DuckDB v1.5.6** on `linux_amd64`,
`linux_arm64`, `osx_arm64` and `windows_amd64`, and for v1.5.6 also on `osx_amd64` (DuckDB 2.0's build
tooling no longer produces `osx_amd64`). The release gate installs the built artifact into
the official DuckDB CLI and calls a function on every one of those platforms. WebAssembly and the `windows_amd64_mingw`/`rtools` builds are not
published. DuckDB 1.4.x is no longer
supported. Workflow: `.github/workflows/MainDistributionPipeline.yml`. To build from source, see the section at the end.

---

## ⚡ Quick Start

### Read an IDoc file

```sql
-- one row per data record: segment name, hierarchy, and the raw SDATA payload
SELECT segnam, hlevel, sdata
FROM sap_idoc_read('orders.idoc');

-- the envelope (control record) as 36 named text columns
SELECT idoctyp, mestyp, sndprn, rcvprn, credat
FROM sap_idoc_read_control('orders.idoc');
```

### Decode SDATA into named columns

`SDATA` is opaque fixed-width until you apply a **segment dictionary**. Point at one
(a CSV/Parquet file, a table, or a view) and get named columns. Column names come out
**lower-case**; values are `VARCHAR` text unless you pass `typed := true` (below):

```sql
SELECT airlineid, flightdate, customerid, class, passname
FROM sap_idoc_read_segment('booking.idoc', 'E1BPSBONEW', 'flightbooking.dict.parquet');
-- LH | 20260715 | 00000042 | Y | MUELLER
```

#### Real SQL types: `typed := true`

By default every column is `VARCHAR` — exactly the SAP text, trailing pad trimmed. Add
`typed := true` to get SQL types for the fields where that is unambiguous:

```sql
SELECT flightdate, passbirth                       -- DATE, DATE
FROM sap_idoc_read_segment('booking.idoc', 'E1BPSBONEW', 'flightbooking.dict.parquet', typed := true);
-- 2026-07-15 | 1980-01-01
```

| Dictionary `datatype` | Column type with `typed := true` |
|---|---|
| `DATS` | `DATE` (blank and `00000000` → `NULL`; year `0000` is invalid) |
| `TIMS` | `TIME` (blank → `NULL`; `000000` is midnight, `240000` is invalid) |
| `DEC`, `CURR`, `QUAN` | `DECIMAL(max(length, decimals+1), decimals)` **only if the dictionary has a `decimals` column** with a value for the field; otherwise `VARCHAR`. Fields wider than 38 digits also stay `VARCHAR` |
| `NUMC`, `CHAR`, `LANG`, `UNIT`, `CUKY`, everything else | `VARCHAR` — `NUMC` stays text because leading zeros are significant for keys |

SAP's own field list (`IDOCTYPE_READ_COMPLETE`, and so `sap_idoc_dictionary(…)`) does **not**
report decimals, so amounts and quantities stay text until you add a `decimals` column to your
dictionary. The column name is case-insensitive and may be text in a CSV; a missing or non-numeric
entry means "not supplied" for that field:

```sql
CREATE TABLE my_dict AS
  SELECT d.*, CASE d.field_name WHEN 'MENGE' THEN 3 WHEN 'NETWR' THEN 2 END AS decimals
  FROM sap_idoc_dictionary(sap_idoc_params('ORDERS05')) d;

SELECT menge, netwr FROM sap_idoc_read_segment('orders.idoc', 'E1EDP01', 'my_dict', typed := true);
```

DECIMAL text is read **as written**: an explicit decimal point (`1234.50`), an optional sign, and SAP's
trailing minus (`5.000-`) are understood; there is no implied decimal point (`5` is `5.00`), and
exponents (`1e3`) and thousands separators (`1,234.50`) are invalid. More fractional digits than
`decimals` is invalid too — values are never rounded.

An invalid value raises an error naming the field, datatype, value, expected shape, segment, document
and file; `strict := false` reads it as `NULL` instead. Strict mode checks **every** field of each scanned
segment, not only the selected columns. `strict` (bad *values*) is unrelated to `lenient` (salvaging a
*truncated file*), and it is an error without `typed := true`.
`sap_idoc_read_fields` is unchanged — its single `value` column mixes all fields, so it stays `VARCHAR`.

Typed values write back by formatting them as SAP text — the writer takes strings:

```sql
-- DATE → 'YYYYMMDD', TIME → 'HHMMSS', DECIMAL → text; SAP puts the minus of a negative number last
strftime(flightdate, '%Y%m%d'),
replace(tim::VARCHAR, ':', ''),
CASE WHEN qty < 0 THEN abs(qty)::VARCHAR || '-' ELSE qty::VARCHAR END
```

### Generate an IDoc from SQL (from scratch)

`COPY (FORMAT sap_idoc)` writes the records you give it — one record per row, in order — and,
with `validate true` (the default), checks each record's width. A NULL record is an error, never
skipped, and so is a line break inside a record written with `framing 'lf'` or `'crlf'`. It does
**not** compute the
hierarchy: `SEGNUM`, `PSGNUM` and `HLEVEL` are inputs to `sap_idoc_encode_data_record`, and
row order is the order of the file, so always `ORDER BY`.

```sql
-- re-emit an existing fixed-width file (byte-exact); for an LF/CRLF file add  framing 'lf' / 'crlf'
COPY (SELECT raw_record FROM sap_idoc_read_raw('template.idoc') ORDER BY record_index)
  TO 'outbound.idoc' (FORMAT sap_idoc);

-- as SAP's file port writes it: one line per record, data records cut to SEGLEN + 63 characters
COPY (SELECT raw_record FROM sap_idoc_read_raw('template.idoc') ORDER BY record_index)
  TO 'outbound.idoc' (FORMAT sap_idoc, framing 'lf', dict 'dict.csv');

-- build a new record: reuse the control record from a template (record_type 'C' = control, 'D' = data),
-- then encode a data record
COPY (
  SELECT raw FROM (
    SELECT 0 AS ord, raw_record AS raw FROM sap_idoc_read_raw('template.idoc') WHERE record_type = 'C'
    UNION ALL
    SELECT 1, sap_idoc_encode_data_record(
                'E1SBO_CRE', '001', 1, 1, 0, 1,                      -- segnam, mandt, docnum, segnum, psgnum, hlevel
                sap_idoc_encode_sdata([0], [3], ['abc']))            -- sdata: offsets, lengths, values
  ) ORDER BY ord
) TO 'outbound.idoc' (FORMAT sap_idoc);
```

Composing from business tables means computing `SEGNUM` (`row_number()`), `PSGNUM` (the nearest
preceding segment one level up) and the `SDATA` per segment from a dictionary.
[`sql/write_idoc_typed.sql`](sql/write_idoc_typed.sql) is a template for exactly that (its final `COPY` is a
commented placeholder); `test/sql/idoc_typed_write.test` exercises its steps. Typed `DATE`/`TIME`/`DECIMAL` values must be formatted back
to SAP text first — see *Real SQL types* above.

### Convert flat ⇄ IDoc-XML

```sql
-- flat  → self-describing XML
SELECT xml FROM sap_idoc_to_xml('orders.idoc', 'orders.dict.parquet');

-- XML → flat (write it out)
COPY (SELECT raw_record FROM sap_idoc_xml_to_records('orders.xml','orders.dict.parquet') ORDER BY record_index)
  TO 'orders.idoc' (FORMAT sap_idoc);
```

Both directions take **one file path** (no glob) and load the whole file into memory, and they work on
**one basic type per XML document**: several IDocs of the same type become one root element named after the
type holding one `<IDOC>` each (SAP's multi-IDoc rendering); a file that mixes basic types is an error
(convert the types separately), as is XML with more than one root element, an element under the root
that is not an `<IDOC>`, or a basic type that isn't a valid XML element name. Namespaced names are written the way
ABAP's XML serialization writes them — `/` becomes `_-` (`/BA1/F4_FX_CREATE01` → `<_-BA1_-F4_FX_CREATE01>`, checked
against real output from an A4H system, kept in `test/fixtures/sap_asxml_namespaced.xml`) — and read back to the `/` form.
SAP names never contain `-`, so a literal `_-` cannot be confused with an escaped `/`. A segment with data that the dictionary doesn't describe
makes them fail with an error naming the segment — see *Round-trip guarantees* below.

---

## 💡 Use cases

### 1. Land inbound IDocs in your warehouse
A partner drops `ORDERS05`/`INVOIC02`/`MATMAS05` files on a landing zone. Query them
straight into DuckDB for staging, validation, and analytics — no middleware:

```sql
CREATE TABLE staged_orders AS
SELECT document_key, hdr.*
FROM sap_idoc_read_segment('inbox/po_4711.idoc', 'E1EDK01', 'orders.dict.parquet') hdr;
```

### 2. Decode & reconcile opaque payloads
SAP/ALE consultants: split `SDATA` into fields and reconcile values against the segment
definition, or diff two IDocs field-by-field:

```sql
SELECT segnam, field_name, value
FROM sap_idoc_read_xml('doc.xml')            -- self-describing, no dictionary needed
WHERE value <> '';
```

### 3. Produce outbound IDocs from transformed data
Build IDoc content in SQL (joins, lookups, mappings) and emit a file a SAP file-port
or inbound processing accepts. The encoders handle fixed-width packing and padding; you
compute the hierarchy fields (`SEGNUM`, `PSGNUM`, `HLEVEL`) with the template in
[`sql/write_idoc_typed.sql`](sql/write_idoc_typed.sql).

### 4. Migrate a flat-file interface to IDoc-XML (or back)
Two systems, two serializations. Convert in one step — `flat → xml → flat` is byte-exact
when the dictionary describes every segment and covers the SDATA bytes in use — so you can
switch a port’s format without touching the payload (one basic type per XML document).

### 5. Typed decode on an air-gapped host
Fetch the segment dictionary **once** from a connected system, persist it to Parquet,
then decode IDocs on a detached host with **no SAP and no `erpl_rfc`**:

```sql
-- on a SAP-less machine — only erpl_idoc + the dictionary file
SELECT * FROM sap_idoc_read_segment('doc.idoc', 'E1BPSBONEW', 'flightbooking.dict.parquet');
```

### 6. Validate before you send
Check your **dictionary** for structural problems — bad offsets, overlaps, duplicate field
positions, fields past the end of `SDATA` — before you rely on it:

```sql
SELECT * FROM sap_idoc_dict_validate('mytype.dict.csv');   -- empty result = sound
```

Then check the **IDocs** themselves against the segment structure and the dictionary — hierarchy, occurrences,
mandatory segments, the envelope and every field's value:

```sql
SELECT * FROM sap_idoc_validate('outbound/*.idoc', 'mytype.structure.parquet', 'mytype.dict.parquet');
```

`COPY (FORMAT sap_idoc)` additionally rejects records of the wrong width.

---

## 📖 Function reference

### Reading

| Function | What you get |
|---|---|
| `sap_idoc_read(path [, framing, lenient, encoding])` | generic long rows: `document_key, docnum, segnum, segnam, psgnum, hlevel, mandt, sdata` |
| `sap_idoc_read_control(path [, …])` | the control record — all 36 `EDI_DC40` fields as named text columns (flat **or** XML) |
| `sap_idoc_read_segment(path, segnam, dict [, typed, strict, …])` | named columns for one segment type, sliced from `SDATA` per the dictionary (`VARCHAR`; `typed := true` for `DATE`/`TIME`/`DECIMAL`) |
| `sap_idoc_read_fields(path, dict [, include_unknown, …])` | **every field of every record** in one call — long rows: `document_key, segnum, psgnum, hlevel, segnam, field_pos, field_name, datatype, value` |
| `sap_idoc_read_raw(path [, …])` | one row per physical record with exact bytes — the byte-exact writer source |
| `sap_idoc_read_xml(path)` | generic long rows from an IDoc-XML file (self-describing; no dictionary) |

Records that are already **in a table** — built in SQL, pulled from SAP, taken from a queue — decode the same
way as a file, with the file readers' own rules:

| Function | What you get |
|---|---|
| `sap_idoc_decode_fields(rel, dict [, encoding])` | the long rows of `sap_idoc_read_fields`, for a table (or file) with the shape of `sap_idoc_read_raw` (`document_key, record_type, raw_record`) |
| `sap_idoc_decode(segnam, sdata, dict [, typed [, strict]])` | one segment's `SDATA` as a `STRUCT` — the columns `sap_idoc_read_segment` returns, typed alike |
| `sap_idoc_control_fields(raw_record [, encoding])` / `sap_idoc_data_fields(…)` | a record BLOB's `EDI_DC40` / `EDI_DD40` fields as a `STRUCT` |

Every **flat-file** reader (`sap_idoc_read`, `_read_control`, `_read_segment`, `_read_fields`,
`_read_raw`) accepts a **single path, a glob, or a `LIST` of paths**, resolved through
DuckDB's virtual filesystem — so a whole directory works, including remote stores
(`s3://…`, `http(s)://…`, `gs://…`) once the matching extension is loaded
(`INSTALL httpfs; LOAD httpfs;`) and a `CREATE SECRET` is set for credentials:

```sql
SELECT * FROM sap_idoc_read(['a.idoc', 'b.idoc']);          -- explicit list
```


```sql
SELECT filename, idoctyp FROM sap_idoc_read_control('s3://bucket/idocs/*.idoc', filename=true);
```

The XML functions (`sap_idoc_read_xml`, `sap_idoc_to_xml`, `sap_idoc_xml_to_records`) take **one path**,
no glob or `LIST`, and read the whole file into memory — for a folder of XML files, query them one by one.

Parameters (the flat-file readers; the XML readers take only a path): `framing` = `'fixed'` (default) \| `'lf'` \| `'crlf'`
(auto-detected when omitted) · `lenient := true` salvages complete records from a
truncated file · `encoding` (see below) · `filename := true`
adds a source-file column (handy across a glob). `sap_idoc_read_fields` also takes
`include_unknown := false` to drop segments absent from the dictionary (default keeps
them as one row with the raw trimmed `SDATA`).

**Encodings.** A flat IDoc is a byte stream with fixed record widths (524 / 1063 bytes), so
`encoding` only says how the bytes of each text field become characters. Names are
case-insensitive; anything else is rejected with `unsupported encoding 'X'`.
`sap_idoc_read_raw` returns the exact bytes, so `encoding` cannot change its output (a typo is
still rejected). IDoc-XML input is already text and is never re-decoded.

> **Upgrading:** before this validation, an unknown name was silently ignored and a single-byte
> (latin-1/cp1252) file read under the default `'utf-8'` failed deep inside DuckDB or returned
> garbage. If a file was written in a single-byte code page, pass `encoding := 'latin-1'` (what
> SAP itself assumes) or `'cp1252'`.

| `encoding` | Meaning |
|---|---|
| `'utf-8'` (default; also `utf8`) | Bytes must be valid UTF-8, otherwise the query fails with a hint instead of returning garbage. A record of exactly 1063 bytes is sliced by byte; a line-framed record holding multi-byte characters (a Unicode SAP's file port) is sliced by character (#45). |
| `'ascii'` (`us-ascii`) | Every byte must be below `0x80`; anything else fails the query. Use it to detect unexpected high bytes. |
| `'latin-1'` (`latin1`, `iso-8859-1`) | Byte *N* becomes U+00*N*. This is exactly what SAP does when it reads such a file (`OPEN DATASET … IN LEGACY BINARY MODE`), verified against an A4H system (`test/e2e/m8_encoding.sh`): `0x80` is the control character U+0080, not `€`. |
| `'cp1252'` (`windows-1252`) | As `latin-1`, except `0x80`–`0x9F` map to `€ ‚ ƒ „ … † ‡ ˆ ‰ Š ‹ Œ Ž ‘ ’ “ ” • – — ˜ ™ š › œ ž Ÿ`. Use it for files produced by Windows tools. SAP itself would read those bytes as latin-1. |

`sap_idoc_read_segment` additionally takes `typed := false` (default; `true` maps `DATS`/`TIMS`/`DEC`
to `DATE`/`TIME`/`DECIMAL`) and `strict := true` (default; only with `typed := true`) — see
*Real SQL types* above.

The flat-file readers are **streaming and parallel**: each file is parsed record-by-record in
constant memory (never fully buffered), and a glob/`LIST` is read with one thread per
file. Rows are therefore **unordered across files** (order within a file is preserved) —
add `ORDER BY` if you need a stable order, exactly as with `read_csv`/`read_parquet`.

**Joining across files.** `document_key` numbers the IDocs *within each file* (it restarts at 1 per file),
so over a glob join on `(filename, document_key)`, never on `document_key` alone:

```sql
SELECT c.filename, c.document_key, c.docnum, s.passname
FROM sap_idoc_read_control('inbox/*.idoc', filename=true) c
JOIN sap_idoc_read_segment('inbox/*.idoc', 'E1BPSBONEW', 'flightbooking.dict.parquet', filename=true) s
  USING (filename, document_key);
```

`sap_idoc_read_fields` also returns rows for segments missing from the dictionary (`field_name` NULL)
unless you pass `include_unknown := false` — add `WHERE field_name IS NOT NULL` when aggregating.

```sql
-- Decode a whole IDoc — all segments, all fields — in one call:
SELECT segnam, field_name, value
FROM sap_idoc_read_fields('order.idoc', 'order_dict.csv');
```

### Writing

```sql
COPY (<single BLOB/VARCHAR column of raw records>)
  TO 'file.idoc' (FORMAT sap_idoc [, framing 'fixed'|'lf'|'crlf', validate true]);
```

Build the records with the pure encoders when composing from scratch:

| Encoder | Produces |
|---|---|
| `sap_idoc_encode_sdata(offsets, lengths, values)` | a 1000-byte `SDATA` payload |
| `sap_idoc_encode_data_record(segnam, mandt, docnum, segnum, psgnum, hlevel, sdata)` | a 1063-byte `EDI_DD40` record; a value that does not fit its field is an error |
| `sap_idoc_encode_control(values)` | a 524-byte `EDI_DC40` control record from a STRUCT of the fields to set by name (`{idoctyp: …, mestyp: …, sndprn: …, arckey: …}`; `credat` takes a DATE, `cretim` a TIME) or a LIST of all 36 fields in order. A value too long for its field, a list of another length or an unknown field is an error |
| `sap_idoc_encode_segment(segnam, values STRUCT, dict)` | `SDATA` from **typed values**, matched to the dictionary by field name: `DATE`→`YYYYMMDD`, `TIME`→`HHMMSS`, `NUMC` zero-padded, `DEC`/`CURR`/`QUAN` as SAP writes them (left-justified, every decimal, trailing minus). Too long, too many decimals, an unknown field or a control character (a line break, TAB) is an error, never a silent cut |
| `sap_idoc_number(rel, structure)` | `segnum`, `psgnum` and `hlevel` for every segment, from the **segment structure** — `rel` needs only `document_key`, `ord` and `segnam` |

```sql
CREATE TABLE segments AS
  SELECT booking_id AS document_key, 1 AS ord, 'E1SBO_CRE' AS segnam, '' AS sdata FROM bookings
  UNION ALL
  SELECT booking_id, 2, 'E1BPSBONEW',
         sap_idoc_encode_segment('E1BPSBONEW', {airlineid: airline, connectid: connid, flightdate: fldate,
                                 customerid: customer, class: class, agencynum: agency, passname: passname},
                                 'fb.dict.parquet')
  FROM bookings;
SELECT * FROM sap_idoc_number('segments', 'fb.structure.parquet');   -- adds segnum, psgnum, hlevel
```

### Validating

```sql
SELECT * FROM sap_idoc_validate('outbound', 'fb.structure.parquet', 'fb.dict.parquet');
-- document_key, segnum, segnam, field_name, rule, severity, message   (empty = sound)
```

`rel` is an IDoc file or a table of records. Rules: `unknown_segment`, `wrong_parent`, `wrong_hlevel`, `too_many`,
`mandatory_missing` (per parent instance), `segnum_not_canonical`, `docnum_mismatch`, `mandt_mismatch`,
`idoctyp_mismatch`, `cimtyp_mismatch`, `no_control_record`, and from the dictionary `numc_invalid`, `dats_invalid`,
`tims_invalid`, `dec_invalid` (shape and scale) and `data_outside_fields`. Business rules (does the flight exist?)
are SQL joins of your own.

### SAP, with `erpl_rfc`

| Function | What it does |
|---|---|
| `sap_idoc_send_records(rel [, unit, queue, confirm])` | sends each IDoc of a table of records to `IDOC_INBOUND_ASYNCHRONOUS` as **one transactional unit** (`unit := 'trfc' \| 'qrfc' \| 'bgrfc'`); returns `document_key, tid, unit_type, queue, status`. A `tid` column resends: SAP does not process a unit twice until it is confirmed (`sap_rfc_unit_confirm`) |
| `sap_idoc_send(path [, …])` | the same for an IDoc file |
| `sap_idoc_sap_filter(mestyp, since, exclusive, docnum_from, docnum_to)` | the one constant filter the readers take |
| `sap_idoc_sap_control(filter)` | `EDIDC`: one row per IDoc, `upddat`/`updtim` typed — `since` + `exclusive` give an incremental pull from a watermark |
| `sap_idoc_sap_status(filter)` | `EDIDS`: the status history, `message` with SAP's variables filled in |
| `sap_idoc_sap_records(filter)` | `EDID4` in the shape of `sap_idoc_read_raw`, so `sap_idoc_decode_fields` and `sap_idoc_validate` read SAP's records like a file (needs `/SAPDS/RFC_READ_TABLE2`) |

### Converting (flat ⇄ XML)

| Function | Direction |
|---|---|
| `sap_idoc_to_xml(flat_path, dict [, encoding])` | flat → IDoc-XML text (always UTF-8; `encoding` says how the flat bytes are decoded) |
| `sap_idoc_xml_to_records(xml_path, dict)` | IDoc-XML → flat records (for `COPY … (FORMAT sap_idoc)`) |

### Dictionary tooling

| Function | Purpose |
|---|---|
| `sap_idoc_dict_offsets(src)` | compute field offsets from lengths (author a dict from field order + width) |
| `sap_idoc_dict_validate(src)` | list structural problems; empty = sound |
| `sap_idoc_dict_from_fields(fields, idoctyp, cimtyp, release)` | normalize a raw `IDOCTYPE_READ_COMPLETE` field list to the dictionary schema |
| `sap_idoc_params(idoctyp [, cimtyp, version])` | macro: the parameter struct for `sap_idoc_dictionary` (needs `erpl_rfc`) |
| `sap_idoc_dictionary(params)` | table macro: fetch + normalize a basic or extended type's dictionary from a live system, with `mandatory` (the segment's flag) and `decimals` (the field's domain, so `typed := true` gives `DECIMAL`) (needs `erpl_rfc`) |
| `sap_idoc_structure(params)` | table macro: the **segment tree** — `segnam, segdef, nr, parseg, hlevel, mandatory, occmin, occmax` — persist it next to the dictionary (needs `erpl_rfc`) |
| `sap_idoc_structure_validate(src)` | unknown parent, cycle, `occmin > occmax`, level not parent + 1, duplicates; empty = sound |
| `sap_idoc_version(name)` | smoke function: returns `erpl_idoc <name>`; confirms the extension loaded |

Every function is self-documenting — `SELECT * FROM duckdb_functions() WHERE function_name LIKE 'sap_idoc_%'`
shows a description and an example for each.

---

## 🔤 The segment dictionary

Typed mode needs to know each segment’s field layout (name, offset, length, type). That
“segment dictionary” is just a **relation** with these columns:

```
idoctyp, cimtyp, release, segnam, segdef, field_pos, field_name, offset, length, datatype,
data_element, description, mandatory      -- the last three are informational; optional: decimals
```

Column names are case-insensitive. The segment lookup key is `segnam`, not `segdef`. `offset` is the
0-based position inside `SDATA`; `length` the external width in bytes.

Its origin is irrelevant to the parser — a file, a table, a view, or a query all work:

- **Offline / hand-authored** — write the fields (order + width) and let
  `sap_idoc_dict_offsets` compute the offsets; check it with `sap_idoc_dict_validate`.
- **Online, from a live system** (requires `erpl_rfc` loaded) — the extension ships two
  SQL macros so it’s a one-liner:

  ```sql
  LOAD erpl_rfc; LOAD erpl_idoc;
  CREATE SECRET sap (TYPE sap_rfc, ASHOST '…', SYSNR '00', CLIENT '100', USER '…', PASSWD '…');

  -- fetch + normalize the dictionary for a basic type
  SELECT * FROM sap_idoc_dictionary(sap_idoc_params('ORDERS05'));

  -- persist once → reuse forever offline (the connected → detached bridge)
  COPY (SELECT * FROM sap_idoc_dictionary(sap_idoc_params('ORDERS05')))
       TO 'orders.dict.parquet' (FORMAT parquet);
  ```

---

## 🔁 Round-trip guarantees

- **Generic:** `sap_idoc_read_raw → COPY (FORMAT sap_idoc)` reproduces the input file
  **byte-for-byte**, for any IDoc with fixed-width framing — it never interprets the payload. For an
  LF/CRLF file pass the matching `framing` to `COPY`; a last line without a terminator cannot be reproduced.
- **Flat ⇄ XML:** `flat → xml → flat` (and `xml → flat`) is byte-exact for **canonically numbered
  IDocs of one basic type** — sequential `SEGNUM`, hierarchy-consistent `PSGNUM`, data-record `MANDT`/`DOCNUM` equal to the
  control record's, fixed-width framing — **whose segments the dictionary fully describes and whose fields
  cover the SDATA bytes in use.** The XML form carries only the dictionary's fields, trims trailing blanks, and
  the flat side is rebuilt with recomputed `SEGNUM`/`PSGNUM`. Consequences: SDATA bytes no dictionary field
  covers, and XML elements the dictionary doesn't know for a known segment, are dropped without error; a
  whole segment missing from the dictionary raises an error (naming the document and segment) when it has
  data, and is never silently emptied. Segments with no data convert regardless.
- **System-true:** IDocs written by `erpl_idoc` — including ones converted from XML — were
  accepted by SAP inbound processing on an A4H trial system (`IDOC_INBOUND_WRITE_TO_DB`, through a small ABAP
  helper; see `test/e2e/`), not mocks. The helper first normalizes some control fields (document number,
  `MANDT`, `DIRECT`, `STATUS`) before SAP persists the IDoc. That is one SAP release and a handful of IDoc types,
  not a certification.

---

## 🔌 Live SAP, cleanly separated

`erpl_idoc` is a **pure, offline file engine** — it links no SAP libraries and makes no
network calls. When you want a live round trip, you *compose* it with
[`erpl_rfc`](https://github.com/DataZooDE/erpl) in SQL:

- **Get a dictionary** — `sap_idoc_dictionary(sap_idoc_params('ORDERS05'))` (above).
- **Build a file from an IDoc stored in SAP** — read `EDIDC`/`EDID4` and encode them; see
  *Build an IDoc file from EDIDC/EDID4* below.
- **Send IDocs into SAP, exactly once** — `sap_idoc_send_records('outbound', unit := 'bgrfc', confirm := false)`
  puts each IDoc into one transactional unit for `IDOC_INBOUND_ASYNCHRONOUS` and returns its TID; keep the TIDs,
  resend with them after a crash, then `sap_rfc_unit_confirm`. What SAP needs, and what is not automated:
  - a **partner profile** (WE20) for the sender and message type, with an inbound process code (e.g. `BAPI`) — the
    control record names the sender: port (`SNDPOR`), partner type `LS` and the logical system (`SNDPRN`);
  - for `unit := 'bgrfc'` type Q (a queue), a bgRFC inbound destination for the queue prefix (SBGRFCCONF);
    `IDOC_INBOUND_ASYNCHRONOUS` commits on its own, so bgRFC units are sent with `no_commit_check`.
  [`test/e2e/setup_a4h_idoc.sh`](test/e2e/setup_a4h_idoc.sh) sets this up on the A4H trial for FLIGHTBOOKING.
- **See what SAP made of them** — `sap_idoc_sap_control`, `_status` and `_records` (above).

This keeps the file format portable and dependency-free.

### Build an IDoc file from EDIDC/EDID4

[`sql/idoc_from_edidc_edid4.sql`](sql/idoc_from_edidc_edid4.sql) turns one IDoc that SAP holds in its tables into a
flat IDoc file: put the 16-digit `DOCNUM` and a target path into the two placeholders, then run it with `erpl_rfc`
and `erpl_idoc` loaded and a `sap_rfc` secret created.

```sql
-- the control record, one row
SELECT * FROM sap_read_table('EDIDC', FILTER='DOCNUM EQ ''0000000000000013''');
-- the segments: SDATA needs the Data Services reader (see below), not sap_read_table
SELECT … FROM sap_rfc_invoke('/SAPDS/RFC_READ_TABLE2', {'QUERY_TABLE': 'EDID4', …}) …;
-- … then sap_idoc_encode_control / sap_idoc_encode_data_record / COPY (FORMAT sap_idoc), as in the file
```

What was verified on an A4H trial (`test/e2e/m11_edidc_edid4.sh`): all 36 control fields of the file equal `EDIDC`,
the segment structure (`SEGNUM`, `SEGNAM`, `PSGNUM`, `HLEVEL`) equals `EDID4`, and the full `SDATA` of every segment
equals a fresh read of `EDID4` (compared by hash). SAP inbound then accepted the file, stored every segment, and
its re-read of one segment's `SDATA` (the first 40 characters of `E1BPSBONEW`) matched the source IDoc. The pure-SQL
parts are also tested offline on `EDIDC`/`EDID4`-shaped tables against the real fixture
(`test/sql/idoc_from_edidc_edid4.test`): byte-exact output, the fixed-width parsing (including a `|` in the
payload), text- as well as `DATE`/`TIME`-shaped `CREDAT`/`CRETIM`, and the guards below.

The recipe stops with an error instead of writing a wrong file when the `DOCNUM` is not in `EDIDC`, when `EDID4`
returns no segments, or when a `SEGNUM` appears twice.

Limits to know:
- **`EDID4-SDATA` cannot be read with `sap_read_table`.** It is a DDIC `LCHR` field, and `RFC_READ_TABLE` fails
  on any select list that contains it (the other `EDID4` columns read fine). The recipe uses
  `/SAPDS/RFC_READ_TABLE2` instead, a Data Services function module that ships with the ST-PI add-on — check that
  your system has it with `sap_rfc_describe_function('/SAPDS/RFC_READ_TABLE2')`.
- **Filter form.** On the trial, a `FILTER` of `DOCNUM EQ '…'` worked for `EDID4` while `DOCNUM = '…'` was rejected,
  and DuckDB's own `WHERE` is not pushed down — use `FILTER`/`OPTIONS` as in the recipe, with literal values.
- **The control record is copied as stored**, so `STATUS` and `DIRECT` are the database status and direction (here
  `56`/`2`), not what a file port usually expects. Override them in the recipe if your consumer needs e.g. `30`/`1`.
  `EDIDC` columns that `EDI_DC40` has no field for (`DOCTYP`, `RCVSMN`…, `UPDDAT`, `UPDTIM`, `MAXSEGNUM`) are dropped;
  `TABNAM` is the constant `EDI_DC40`; `IDOCTP` becomes `IDOCTYP`.
- **Placeholders are pasted into SQL string literals**: `<<<DOCNUM>>>` must be exactly 16 digits (it also ends up in
  the ABAP `WHERE`) and the target path must not contain a single quote.
- **Not claimed:** that the file is byte-identical to one SAP's own outbound processing would write; large IDocs
  (only a 2-segment IDoc of one basic type was exercised, so the one-row-per-segment, ≤1044-byte rows landing in
  `TBLOUT2048` is untested at scale); non-ASCII payloads; status records (`EDIDS`).

---

## 🧭 Scope and limits

**In scope:** flat `EDI_DC40`/`EDI_DD40`, generic + dictionary-driven read/write (text by default,
opt-in `DATE`/`TIME`/`DECIMAL`), the full control record, the segment dictionary (online/offline),
both framings, multi-IDoc files and globs, lenient/error handling, `utf-8`/`ascii`/`latin-1`/`cp1252`
decode, and IDoc-XML read/write + flat↔XML conversion.

**Not (yet):**
- X12/EDIFACT conversion;
- business-semantic validation (`sap_idoc_validate` checks structure, envelope and field values, not business rules);
- glob/`LIST`, streaming and parallelism for the **XML** functions (one file at a time, in memory; one basic type per XML document);
- dictionary → `CREATE TABLE` DDL export;

**Good to know:**
- **What SAP's file port writes** (measured on A4H, #43): one record per line, the control record 524
  characters, each data record only as long as its segment (`SEGLEN + 63`, not 1063) — `erpl_idoc` pads those
  short lines. Widths are in **characters**: a port with a single-byte code page (e.g. 1100) gives one byte per
  character (`encoding := 'latin1'`); a port in Unicode format writes UTF-8, where an umlaut is two bytes in one
  character. Such a record is read by character (#45), as is `SDATA` that SAP hands over by RFC, and
  `sap_idoc_encode_segment` places values by character, as a Unicode SAP does. A record exactly 524 or 1063
  *bytes* wide stays byte-sliced, so fixed-width UTF-8 files written byte for byte read as before.
  To write a file the way the port does, cut data records to their segment with a dictionary:
  `COPY (…) TO 'out.idoc' (FORMAT sap_idoc, framing 'lf', dict 'dict.csv')` (`test/fixtures/w43_utf8.idoc`
  comes back byte for byte). A record with multi-byte characters needs line framing.
- `document_key` restarts per file — join on `(filename, document_key)`.
- `COPY` writes rows in the order given; always `ORDER BY record_index` (or your own ordering column).
- `sap_idoc_read_segment` column names are lower-case; `sap_idoc_read_fields` and `sap_idoc_read_xml` return
  `field_name` exactly as the dictionary / XML tag spells it (SAP's upper-case names for SAP-sourced dictionaries).

---

## 🛠️ Build from source

```sh
git clone --recurse-submodules https://github.com/DataZooDE/erpl-idoc.git
cd erpl-idoc
make debug          # or: make release
make test           # SQL test suite
```

The `duckdb` submodule tracks **DuckDB v2.0.1** (with `extension-ci-tools` on
`v2.0-cyanoptera`); v1.5.6 is covered by CI. On 2.0 the `build/release/duckdb` shell does
not link the extension statically: use `build/release/test/unittest`, or
`LOAD 'build/release/extension/erpl_idoc/erpl_idoc.duckdb_extension'` in a shell started with `-unsigned`.

`tinyxml2` (IDoc-XML) is pulled via vcpkg; set `VCPKG_ROOT` before building.

## 🤝 Contributing

Issues and PRs welcome. The engineering norm here is **TDD with no mocks** — “done”
means it works end-to-end against a real SAP system, verified by a byte-exact round trip.

## 💬 Feedback

If `erpl_idoc` misreads a file, writes something SAP rejects, or does anything
surprising, please [open an issue](https://github.com/DataZooDE/erpl-idoc/issues).
IDoc layouts vary by release, segment version and customer extension in ways we cannot
reproduce here, so a report with a (redacted) sample is the fastest path to a fix.
Every error the extension raises ends with that link.

If it saved you time, a star on the repo helps other people find it.

The first time you load the extension in an interactive terminal each day, a small
banner says the same thing. It never prints when output is piped, in notebooks, or in
CI. Silence it with `SET datazoo_banner = false;` or `DATAZOO_NO_BANNER=1`.

## 🔐 Telemetry

`erpl_idoc` collects **anonymous, opt-out** usage telemetry (extension/DuckDB version,
OS/arch, and which functions are invoked) so we know what to keep working. **No IDoc
content, file paths, connection details, or personal data are ever collected.** Disable
it at any time:

```sql
SET erpl_telemetry_enabled = FALSE;   -- turn telemetry off
SET erpl_telemetry_key = 'your-key';  -- or point it at your own PostHog project
```

Same mechanism as the rest of the [erpl](https://github.com/DataZooDE/erpl) family —
see [erpl.io/telemetry](https://erpl.io/telemetry) for details.

## 📄 License

[Business Source License 1.1](LICENSE) (Licensor: DataZoo GmbH; Change License MPL 2.0
after 5 years) — the same license as the rest of the [erpl](https://github.com/DataZooDE/erpl)
family. Non-production use is free; production use is granted except offering it to third
parties on a hosted or embedded basis. Part of the erpl family by DataZoo.

<sub>[⬆ back to top](#top)</sub>
