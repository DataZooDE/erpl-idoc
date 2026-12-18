# Function reference

Every function and macro `erpl_idoc` registers, one section each: signature, parameters, output,
errors, an example. The examples run against the sample files of the
[first query](../../README.md#your-first-query) (`make check_docs` runs them). The guides explain the
tasks these functions serve; [settings.md](settings.md) lists the settings.

`SELECT function_name, description, examples FROM duckdb_functions() WHERE function_name LIKE
'sap_idoc_%'` shows the same descriptions in DuckDB.

**Contents:**
[Arguments shared by many functions](#arguments-shared-by-many-functions) ·
[Reading files](#reading-files) ·
[Typed fields](#typed-fields) ·
[Decoding records in a table](#decoding-records-in-a-table) ·
[Building IDocs](#building-idocs) ·
[Writing files](#writing-files) ·
[Validating](#validating) ·
[Converting flat and XML](#converting-flat-and-xml) ·
[Dictionary tooling](#dictionary-tooling) ·
[With SAP, through erpl_rfc](#with-sap-through-erpl_rfc)

## Arguments shared by many functions

**Paths.** The flat-file readers (`sap_idoc_read`, `_read_control`, `_read_raw`, `_read_segment`,
`_read_fields`) take a path, a glob (`'inbox/*.idoc'`), or a `LIST` of paths and globs, on any
filesystem DuckDB can read (local, `s3://`, …). They read in parallel and in constant memory, and
keep the order of the files and of their records. The XML functions take one path.

**Dictionary, structure and records arguments** (`dict`, `structure`, `rel`, `src`) are a **file**
when the text ends in `.csv`, `.csv.gz`, `.tsv`, `.parquet` or `.json` (any case) -- or, for
records, `.idoc`, `.txt`, `.dat`, a glob, or any path with a directory (`./po.edi`) -- and otherwise
the name of a **table or view**. A name that is neither is refused, never run as SQL. Any of them
may also be a **query**: `'(SELECT * FROM my_dict WHERE …)'`, or a relation call such as
`'sap_idoc_read_raw(''inbox/po.idoc'')'`. For a records argument the text is a query when it starts
with `(` or ends with `)` (blanks around it ignored), and that is decided first, so a `/` inside the
query (a path, a division, a string) does not make it a file. A query must parse as exactly one
`SELECT` (anything after a `;` is refused, never run), and it runs as written, so pass only SQL you
wrote yourself. A host that passes arguments its users typed sets
[`erpl_idoc_query_arguments`](settings.md#erpl_idoc_query_arguments) `= false`, which refuses every
query argument. These arguments must be constants.

**Named parameters of the flat-file readers:**

| Parameter | Type | Default | Meaning |
|---|---|---|---|
| `filename` | BOOLEAN | `false` | add a `filename` column (the source file) |
| `encoding` | VARCHAR | `'utf-8'` | the code page of the file: `'utf-8'`, `'latin-1'`, `'cp1252'` or `'ascii'`; invalid UTF-8 is an error |
| `lenient` | BOOLEAN | `false` | read the complete records of a damaged fixed-width file instead of stopping |
| `framing` | VARCHAR | detected | `'fixed'`, `'lf'` or `'crlf'` |

**Order and parallelism.** A glob or list is read one thread per file; when a scan has fewer files
than threads, a large file (from twice [`erpl_idoc_split_size`](settings.md#erpl_idoc_split_size) on)
is read by several threads at once, in ranges cut where an IDoc starts. The readers keep the order
of the files and their records, so a `COPY` or `CREATE TABLE AS` keeps it too (unless `SET
preserve_insertion_order = false`). `document_key` numbers the IDocs **within each file**: across
files, join on `(filename, document_key)`. The readers return SAP's `segnum`, `psgnum` and `hlevel`
as the text the file holds (`'000002'`); `sap_idoc_validate` and `sap_idoc_number` return them as
integers.

```sql
SELECT regexp_extract(c.filename, '[^/]+$') AS file, c.document_key, c.idoctyp, s.passname
FROM sap_idoc_read_control('inbox/*.idoc', filename := true) c
JOIN sap_idoc_read_segment('inbox/*.idoc', 'E1BPSBONEW', 'flight.dict.csv', filename := true) s
  USING (filename, document_key);
```

Remote stores work through DuckDB's filesystems, once `httpfs` (or the Azure or GCS extension) is
loaded and a secret is set:

```sql
SELECT filename, idoctyp FROM sap_idoc_read_control('s3://bucket/idocs/*.idoc', filename := true);
```

**Errors every reader raises:** a file that ends inside a record or holds a record that is neither
a control nor a data record stops the query with an error naming the file and the byte (unless
`lenient := true`; [guide 5](../guides/05-files-and-formats.md#damaged-files)); text that is not
valid in the given `encoding`; a NULL in a LIST of paths.

## Reading files

### `sap_idoc_read`

```text
sap_idoc_read(path VARCHAR | VARCHAR[] [, filename, encoding, lenient, framing])
```

One row per data record (`EDI_DD40`), generic long form. SAP's `segnum`, `psgnum` and `hlevel` are
the text the file holds (`'000002'`). `segnam` is written as in the file: a file port's segment
definition (`E2EDK01005`) stays a definition here.

| Column | Type |
|---|---|
| `document_key` | BIGINT, the IDoc's number within its file (from 1) |
| `docnum`, `segnum`, `segnam`, `psgnum`, `hlevel`, `mandt` | VARCHAR |
| `sdata` | VARCHAR, the 1000-character payload |
| `filename` | VARCHAR, with `filename := true` |

```sql
SELECT document_key, segnum, segnam, hlevel FROM sap_idoc_read('flight.idoc');
```

Guides: [1 · Getting started](../guides/01-getting-started.md#read-the-segments),
[5 · Files and formats](../guides/05-files-and-formats.md).

### `sap_idoc_read_control`

```text
sap_idoc_read_control(path VARCHAR | VARCHAR[] [, filename, encoding, lenient, framing])
```

One row per IDoc: its control record (`EDI_DC40`), all 36 fields as right-trimmed text. Reads flat
files and IDoc-XML.

| Column | Type |
|---|---|
| `document_key` | BIGINT |
| `tabnam`, `mandt`, `docnum`, `docrel`, `status`, `direct`, `outmod`, `exprss`, `test`, `idoctyp`, `cimtyp`, `mestyp`, `mescod`, `mesfct`, `std`, `stdvrs`, `stdmes`, `sndpor`, `sndprt`, `sndpfc`, `sndprn`, `sndsad`, `sndlad`, `rcvpor`, `rcvprt`, `rcvpfc`, `rcvprn`, `rcvsad`, `rcvlad`, `credat`, `cretim`, `refint`, `refgrp`, `refmes`, `arckey`, `serial` | VARCHAR |
| `filename` | VARCHAR, with `filename := true` |

```sql
SELECT idoctyp, mestyp, sndprn, rcvprn, credat FROM sap_idoc_read_control('flight.idoc');
```

Guides: [1 · Getting started](../guides/01-getting-started.md#read-the-control-record).

### `sap_idoc_read_raw`

```text
sap_idoc_read_raw(path VARCHAR | VARCHAR[] [, filename, encoding, lenient, framing])
```

One row per physical record, control and data, with its exact bytes: the source for a byte-exact
`COPY … (FORMAT sap_idoc)` and the shape every function that takes a records table expects.

| Column | Type |
|---|---|
| `document_key` | BIGINT |
| `record_index` | BIGINT, the record's position in its IDoc (0 = the control record) |
| `record_type` | VARCHAR, `'C'` (control) or `'D'` (data) |
| `raw_record` | BLOB, the record's bytes (padded to the full width for a short line) |
| `filename` | VARCHAR, with `filename := true` |

```sql
SELECT record_type, count(*) AS records FROM sap_idoc_read_raw('flight.idoc') GROUP BY ALL ORDER BY 1;
```

Guides: [5 · Byte for byte](../guides/05-files-and-formats.md#byte-for-byte).

### `sap_idoc_read_segment`

```text
sap_idoc_read_segment(path VARCHAR | VARCHAR[], segnam VARCHAR, dict VARCHAR
                      [, typed, strict, filename, encoding, lenient, framing])
```

One row per occurrence of one segment type, its `SDATA` split into named columns by the
dictionary. `segnam` may be the segment's type (`E1EDK01`) or its definition (`E2EDK01005`); records
written under the definition are read as the type.

| Parameter | Type | Default | Meaning |
|---|---|---|---|
| `typed` | BOOLEAN | `false` | DATS → `DATE`, TIMS → `TIME`, DEC/CURR/QUAN → `DECIMAL` where the dictionary has `decimals`; NUMC and CHAR stay text ([typed fields](#typed-fields)) |
| `strict` | BOOLEAN | `true` | with `typed`: an invalid value is an error; `false` reads it as NULL. Needs `typed := true` |

| Column | Type |
|---|---|
| `document_key` | BIGINT |
| `segnum` | VARCHAR |
| one column per dictionary field, lower case | VARCHAR, or the typed type |
| `filename` | VARCHAR, with `filename := true` |

Errors: the dictionary cannot be read or has no fields for `segnam`; a field lies outside `SDATA`;
with `typed`, an invalid date, time or decimal (naming field, value, segment, document and file).

```sql
SELECT passname, flightdate FROM sap_idoc_read_segment('flight.idoc', 'E1BPSBONEW', 'flight.dict.csv', typed := true);
```

Guides: [1 · Named fields](../guides/01-getting-started.md#named-fields),
[2 · Dictionaries](../guides/02-dictionaries.md).

### `sap_idoc_read_fields`

```text
sap_idoc_read_fields(path VARCHAR | VARCHAR[], dict VARCHAR
                     [, include_unknown, filename, encoding, lenient, framing])
```

Every field of every data record in one call, long form: one row per record and field. A segment
written under its definition is reported by its type.

| Parameter | Type | Default | Meaning |
|---|---|---|---|
| `include_unknown` | BOOLEAN | `true` | a segment the dictionary does not describe gives one row with NULL `field_pos`/`field_name` and its trimmed `SDATA`; `false` drops it |

| Column | Type |
|---|---|
| `document_key` | BIGINT |
| `segnum`, `psgnum`, `hlevel`, `segnam` | VARCHAR |
| `field_pos` | INTEGER |
| `field_name` | VARCHAR, as the dictionary spells it |
| `datatype`, `value` | VARCHAR |
| `filename` | VARCHAR, with `filename := true` |

```sql
SELECT segnam, field_name, value FROM sap_idoc_read_fields('flight.idoc', 'flight.dict.csv') WHERE value <> '';
```

Guides: [1 · Named fields](../guides/01-getting-started.md#named-fields),
[5 · Segment type or segment definition](../guides/05-files-and-formats.md#segment-type-or-segment-definition).

### `sap_idoc_read_xml`

```text
sap_idoc_read_xml(path VARCHAR)
```

An IDoc-XML file as generic long rows, one per field; IDoc-XML names its fields, so no dictionary is
needed. The control record's fields come as `segnam = 'EDI_DC40'`, `hlevel` 0. Reads one IDoc at a
time, so the file's size does not matter. One path, no glob.

| Column | Type |
|---|---|
| `document_key` | BIGINT |
| `seq` | BIGINT |
| `segnam` | VARCHAR |
| `hlevel` | INTEGER |
| `field_name`, `value` | VARCHAR |

```sql
SELECT segnam, field_name, value FROM sap_idoc_read_xml('flight.xml') WHERE segnam <> 'EDI_DC40';
```

Guides: [5 · IDoc-XML](../guides/05-files-and-formats.md#idoc-xml).

## Typed fields

`typed := true` (`sap_idoc_read_segment`, `sap_idoc_decode`) maps the dictionary's `datatype`:

| Dictionary `datatype` | Column type with `typed := true` |
|---|---|
| `DATS` | `DATE` (blank and `00000000` → `NULL`; year `0000` is invalid) |
| `TIMS` | `TIME` (blank → `NULL`; `000000` is midnight, `240000` is invalid) |
| `DEC`, `CURR`, `QUAN` | `DECIMAL(max(length, decimals+1), decimals)` when the dictionary has `decimals` for the field, otherwise `VARCHAR`. Fields wider than 38 digits stay `VARCHAR` |
| `NUMC`, `CHAR`, `LANG`, `UNIT`, `CUKY`, everything else | `VARCHAR`. `NUMC` stays text because leading zeros matter in keys |

`sap_idoc_dictionary` fills `decimals` from each field's domain, so a dictionary read from SAP
gives real `DECIMAL`s:

```sql
SELECT field_name, datatype, decimals FROM 'billing.dict.csv' WHERE datatype = 'DEC' AND decimals > 0 LIMIT 3;
```

DECIMAL text is read as written:
- an explicit point (`1234.50`), an optional sign, and SAP's trailing minus (`5.000-`) are
  understood;
- there is no implied point: `5` is `5.00`;
- exponents, thousands separators, and more fractional digits than `decimals` are invalid. Values
  are never rounded.

An invalid value stops the query with an error naming the field, value, segment, document and
file. `strict := false` reads it as `NULL` instead.

## Decoding records in a table

Records built in SQL, read from SAP (`sap_idoc_sap_records`) or taken from a queue decode the same
way as a file. A records table has the shape of `sap_idoc_read_raw`: `document_key`,
`record_type`, `raw_record` (and `record_index`).

### `sap_idoc_decode_fields`

```text
sap_idoc_decode_fields(rel, dict [, encoding := 'utf-8'])
```

The long rows of `sap_idoc_read_fields` for a records table or file. A table macro: `rel` is a
table or view name, a file, glob or LIST of files (read with `filename := true`), or a query
(`'(SELECT …)'`; see [the argument rule](#arguments-shared-by-many-functions)).

```sql
SELECT value FROM sap_idoc_decode_fields('(SELECT * FROM sap_idoc_read_raw(''flight.idoc'') WHERE record_index / 2 >= 1)',
                                         'flight.dict.csv')
WHERE field_name = 'PASSNAME';
```

| Column | Type |
|---|---|
| `document_key` | BIGINT |
| `segnum`, `psgnum`, `hlevel`, `segnam` | VARCHAR |
| `field_pos` | INTEGER |
| `field_name`, `datatype`, `value` | VARCHAR |
| every other column of `rel` | as in `rel` |

The nine columns come first, always in this order. Every other column of `rel` follows, in `rel`'s
order, and each field row carries the values of its record: `record_index`, `filename`, a DOCNUM
or a batch id. So the records of several files, which all number their IDocs from `document_key`
1, stay apart by `filename`. The columns the macro reads, `record_type` and `raw_record`, are not
repeated. On a name clash the decoded column wins: a column of `rel` named like one of the nine
(`segnam`, `value`, …) is dropped.

Errors: `rel` lacks `document_key`, `record_type` or `raw_record`; the dictionary cannot be read.

```sql
CREATE TABLE recs AS SELECT * FROM sap_idoc_read_raw('flight.idoc', filename := true);
SELECT filename, segnam, field_name, value FROM sap_idoc_decode_fields('recs', 'flight.dict.csv') WHERE field_name = 'PASSNAME';
```

Guides: [3 · Records](../guides/03-building-idocs.md#3-records).

### `sap_idoc_decode`

```text
sap_idoc_decode(segnam VARCHAR, sdata VARCHAR, dict VARCHAR [, typed BOOLEAN [, strict BOOLEAN]]) -> STRUCT
```

One segment's `SDATA` as a STRUCT of the columns `sap_idoc_read_segment` returns, typed alike. It
slices `sdata` as `segnam`'s fields without checking that the record is one: filter on the segment
name first.

Errors: `segnam`, `dict`, `typed` or `strict` not constant, or NULL; `strict` without `typed`; no
fields for `segnam`; with `typed`, an invalid value.

```sql
SELECT sap_idoc_decode('E1BPSBONEW', sdata, 'flight.dict.csv', true).flightdate AS flightdate
FROM sap_idoc_read('flight.idoc') WHERE segnam = 'E1BPSBONEW';
```

### `sap_idoc_control_fields`

```text
sap_idoc_control_fields(raw_record BLOB [, encoding VARCHAR]) -> STRUCT(tabnam, mandt, docnum, …, arckey, serial)
```

The 36 `EDI_DC40` fields of a control record as a STRUCT of right-trimmed VARCHARs, named as the
columns of `sap_idoc_read_control`.

```sql
SELECT sap_idoc_control_fields(raw_record).idoctyp AS idoctyp
FROM sap_idoc_read_raw('flight.idoc') WHERE record_type = 'C';
```

### `sap_idoc_data_fields`

```text
sap_idoc_data_fields(raw_record BLOB [, encoding VARCHAR]) -> STRUCT(segnam, mandt, docnum, segnum, psgnum, hlevel, sdata)
```

The `EDI_DD40` fields of a data record as a STRUCT: the header fields right-trimmed, `sdata` its
full 1000 characters.

```sql
SELECT sap_idoc_data_fields(raw_record).segnam AS segnam
FROM sap_idoc_read_raw('flight.idoc') WHERE record_type = 'D';
```

## Building IDocs

[Guide 3](../guides/03-building-idocs.md) goes from business rows to a validated file with these.

### `sap_idoc_encode_segment`

```text
sap_idoc_encode_segment(segnam VARCHAR, values STRUCT, dict VARCHAR) -> VARCHAR
sap_idoc_encode_segment(segnam VARCHAR, values MAP(VARCHAR, ANY), dict VARCHAR) -> VARCHAR
```

A segment's 1000-character `SDATA` from typed values. The STRUCT's fields, or the MAP's keys, are
matched to the dictionary's fields by name (case-insensitive) and placed at their offsets; a missing
or NULL field is blank, and so is a NULL `values`.

`dict` must be a constant. `segnam` may be a constant or a column:

- **A constant** binds the STRUCT's fields to the dictionary once. A field the segment does not have
  is an error for the whole query.
- **A column** encodes each row with its own segment's definition. The dictionary is read once, with
  all its segments. A STRUCT may then carry the fields of several segments: a field the row's
  segment does not have must be NULL on that row. An unknown segment and a NULL `segnam` are
  errors of that row.

A MAP holds one row's field names and values. Use it when the fields come as rows, e.g. after
`sap_idoc_decode_fields`: `map(list(field_name), list(value))` per segment. Its keys are checked
per row. Text values take the same rules as typed ones: `'20261224'` for a DATS field, `'12.5'` for
a CURR field, `'400'` for NUMC.

| Value | Written as |
|---|---|
| `DATE` | `YYYYMMDD` (years 0001-9999) |
| `TIME` | `HHMMSS` |
| `BOOLEAN` | `X` or blank, in a CHAR(1) field only |
| a number into NUMC | zero-padded |
| a number into DEC/CURR/QUAN | left-justified, with every decimal of the field (the dictionary's `decimals`) and a trailing minus, as SAP writes it |
| text | placed by character, so an umlaut takes one position |

A `BOOLEAN` reads back as the text `X` or blank. Fields SAP keeps as text (`CHAR`), such as the
amounts of POS receipts, take whatever text you pass: pass amounts as `DECIMAL`, or format them
yourself (`printf('%.2f', amount)`).

Errors, never a silent cut or rounding: a value longer than its field; more decimals than the field
keeps; a DOUBLE into a text field (its text would carry float noise, `0.30000000000000004`); a
control character (a line break, TAB), which would split a record in a line-framed file; an unknown
field or segment; a NULL `segnam`; `dict` not constant or NULL; `values` neither a STRUCT nor a MAP
with VARCHAR keys.

```sql
SELECT rtrim(sap_idoc_encode_segment('E1BPSBONEW',
         {airlineid: 'LH', connectid: '0400', flightdate: DATE '2026-12-24', passname: 'Ada Lovelace'},
         'flight.dict.csv')) AS sdata;

-- a fields relation back to SDATA: the segment name from a column, the values as a MAP
SELECT segnum, segnam,
       rtrim(sap_idoc_encode_segment(segnam, map(list(field_name), list(value)), 'flight.dict.csv')) AS sdata
FROM sap_idoc_read_fields('flight.idoc', 'flight.dict.csv')
GROUP BY document_key, segnum, segnam ORDER BY segnum;
```

### `sap_idoc_encode_segment_error`

```text
sap_idoc_encode_segment_error(segnam VARCHAR, values STRUCT | MAP(VARCHAR, ANY), dict VARCHAR) -> VARCHAR
```

Why `sap_idoc_encode_segment` would reject the row: NULL when it encodes, otherwise the message the
encode raises. With a constant `segnam`, an unknown segment or STRUCT field is every row's reason;
with `segnam` from a column, an unknown or NULL segment and an unknown field are the reason of the
rows they concern. Keep the rows where it is NULL
and report the others with their reason (`TRY()` would lose the reason). A dictionary that cannot
be read still raises.

```sql
SELECT sap_idoc_encode_segment_error('E1BPSBONEW', {airlineid: 'LUFTHANSA'}, 'flight.dict.csv') AS reason;
```

### `sap_idoc_number`

```text
sap_idoc_number(rel, structure)
```

`segnum` (1..n), `psgnum` (the nearest earlier segment of the parent's type; 0 for a root) and
`hlevel` (from the structure) for every segment. `rel` (a table name or file) needs `document_key`,
`ord` (the position within the IDoc, unique per IDoc) and `segnam`; every other column is kept.
Rows come in no particular order: `ORDER BY document_key, segnum` where it matters.

Errors: a NULL `document_key`, a duplicate `ord` within an IDoc, a segment before its parent, or one
not in the structure, each naming the document.

```sql
CREATE TABLE segs AS
SELECT * FROM (VALUES (1, 1, 'E1SBO_CRE'), (1, 2, 'E1BPSBONEW')) t(document_key, ord, segnam);
SELECT segnam, segnum, psgnum, hlevel FROM sap_idoc_number('segs', 'flight.structure.csv') ORDER BY segnum;
```

### `sap_idoc_encode_data_record`

```text
sap_idoc_encode_data_record(segnam VARCHAR, mandt VARCHAR, docnum BIGINT, segnum BIGINT,
                            psgnum BIGINT, hlevel BIGINT, sdata VARCHAR) -> BLOB
```

A 1063-byte `EDI_DD40` data record. `docnum`, `segnum`, `psgnum` and `hlevel` are zero-padded to
SAP's widths. Errors: a value that does not fit its field.

```sql
SELECT octet_length(sap_idoc_encode_data_record('E1SBO_CRE', '001', 0, 1, 0, 2, '')) AS bytes;
```

### `sap_idoc_encode_control`

```text
sap_idoc_encode_control(values STRUCT | VARCHAR[]) -> BLOB
```

A 524-byte `EDI_DC40` control record. `values` is a STRUCT of the fields to set, named as the
columns of `sap_idoc_read_control` (`tabnam` defaults to `EDI_DC40`, `credat` takes a DATE, `cretim`
a TIME; the rest stay blank), or a LIST of all 36 fields in `EDI_DC40` order.

Errors: an unknown field, a value too long for its field, a list of another length than 36, a date
outside 0001-9999, a control character.

```sql
SELECT sap_idoc_control_fields(sap_idoc_encode_control(
         {idoctyp: 'FLIGHTBOOKING_CREATEFROMDAT01', mestyp: 'FLIGHTBOOKING_CREATEFROMDAT', direct: '2'})).tabnam AS tabnam;
```

### `sap_idoc_encode_sdata`

```text
sap_idoc_encode_sdata(offsets BIGINT[], lengths BIGINT[], values VARCHAR[]) -> VARCHAR
```

A 1000-character `SDATA` from raw slices: each value is placed at its offset, space-padded and
truncated to its length. The low-level counterpart of `sap_idoc_encode_segment`, without a
dictionary and without its checks.

```sql
SELECT rtrim(sap_idoc_encode_sdata([0, 3], [3, 4], ['LH', '0400'])) AS sdata;
```

## Writing files

### `COPY … (FORMAT sap_idoc)`

```text
COPY (<records, one BLOB or VARCHAR column, in file order>)
  TO 'file.idoc' (FORMAT sap_idoc [, framing 'fixed'|'lf'|'crlf'] [, dict '<dictionary>'] [, validate true])

COPY (SELECT <file name> AS file, <order columns>, raw_record FROM …)
  TO 'dir' (FORMAT sap_idoc, file_column 'file' [, record_order (col, …)]
            [, OVERWRITE | OVERWRITE_OR_IGNORE | APPEND] [, WRITE_EMPTY_FILE false])
```

Not a function but DuckDB's `COPY` with the `sap_idoc` format.

| Option | Meaning |
|---|---|
| `framing` | `'fixed'` (default: 524/1063 bytes per record, no line breaks), `'lf'` or `'crlf'` (one record per line) |
| `dict` | with line framing: write each data record only as long as its segment, as SAP's file port does; the only shape that holds multi-byte UTF-8 |
| `validate` | `true` (default): check each record's **width**, nothing more; use `sap_idoc_validate` for the IDocs |
| `file_column` | one file per value of this column, inside the target directory |
| `record_order` | integer columns that order the records within a file (needs `file_column`); without it, records keep the order they arrive in |
| `OVERWRITE`, `OVERWRITE_OR_IGNORE`, `APPEND` | as DuckDB's Parquet or JSON COPY with `PARTITION_BY`: a directory with files is refused unless one is given |
| `WRITE_EMPTY_FILE false` | a COPY of zero records writes no file |

With `framing 'lf'` and a `dict`, each data record is written only as long as its segment: what
SAP's file port writes. Without `framing` and `dict`, COPY writes the classic fixed-width file, which
holds only single-byte text: a record with an umlaut is longer in bytes than in characters, and COPY
says so rather than writing a file SAP would misread.

**One file per group** (per store and day, per partner) comes from a single COPY: `file_column` names
each record's file inside the target directory, `record_order` orders the records within a file.
`record_index` restarts in every IDoc, so a file that holds several IDocs is ordered by
`(document_key, record_index)`.
- The target directory is treated as DuckDB treats it for a Parquet or JSON COPY with
  `PARTITION_BY`: a directory with files in it is refused, unless `OVERWRITE` (it then holds only
  what this COPY wrote), `OVERWRITE_OR_IGNORE` (other files stay, a file of the same name is
  replaced) or `APPEND` (other files stay, an existing name is an error). For a port folder that
  already holds files, that is `OVERWRITE_OR_IGNORE` or `APPEND`.
- File names must be plain names, and two that differ only in case are refused (one file on Windows
  and macOS). The target must be a local directory.
- The input needs no sort: the records are spooled by file and the files are written at the end,
  sorted in [`erpl_idoc_copy_sort_memory`](settings.md#erpl_idoc_copy_sort_memory) of memory at a
  time; a larger group is sorted in runs on disk.
- Each file is written under a hidden temporary name (`.<name>.erpl_idoc.tmp`) and renamed into place
  only when all are written, so a COPY that fails while writing publishes nothing. The renames
  themselves are one at a time: a failure there (a disk error, a locked file) can leave some files
  published.
- DuckDB's `PARTITION_BY` writes the same bytes into Hive folders (`out/store=S001/data_0.idoc`), but
  needs the records sorted first.

```text
COPY (SELECT store || '_' || day || '.idoc' AS file, document_key, record_index, raw_record FROM outbound)
  TO 'out' (FORMAT sap_idoc, file_column 'file', record_order (document_key, record_index))
```

A COPY of zero records writes an empty file, as every DuckDB COPY does; with `WRITE_EMPTY_FILE false`
it writes none, so a scheduled rerun with nothing to send drops nothing into the port folder.

Errors: a NULL record; a line break inside a record written with line framing; a record of the wrong
width; a multi-byte record in a fixed-width file; a missing parent directory (`COPY` does not
create it); a NULL file name or order; file names that are not plain names or differ only in case;
a non-local target directory for `file_column`.

```sql
COPY (SELECT raw_record FROM sap_idoc_read_raw('flight.idoc')) TO 'flight_copy.idoc' (FORMAT sap_idoc);
SELECT count(*) AS records FROM sap_idoc_read_raw('flight_copy.idoc');
```

Guides: [3 · Check, then write](../guides/03-building-idocs.md#4-check-then-write).

## Validating

### `sap_idoc_validate`

```text
sap_idoc_validate(rel, structure VARCHAR, dict VARCHAR [, encoding := 'utf-8'])
```

IDocs checked against SAP's definition: the segment tree (`structure`, from `sap_idoc_structure`)
and the dictionary. `rel` is an IDoc file, a glob, a LIST of files, or a records table (the shape of
`sap_idoc_read_raw`). One row per problem; no rows means sound. Files are validated one IDoc at a
time, in constant memory. A segment written under its definition is checked as its type.

| Column | Type |
|---|---|
| `filename` | VARCHAR (NULL for a table without a `filename` column) |
| `document_key` | BIGINT |
| `segnum` | INTEGER |
| `segnam`, `field_name`, `rule`, `severity`, `message` | VARCHAR |

| Rules | |
|---|---|
| structure | `unknown_segment`, `wrong_parent`, `wrong_hlevel`, `too_many`, `mandatory_missing`, `segnum_not_canonical` |
| envelope | `docnum_mismatch`, `mandt_mismatch`, `idoctyp_mismatch`, `cimtyp_mismatch`, `no_control_record`, `duplicate_control_record`, `no_data_records` (a warning) |
| values | `numc_invalid`, `dats_invalid`, `tims_invalid`, `dec_invalid`, `data_outside_fields` |

`document_key` restarts in every file, so an IDoc is `(filename, document_key)`.

Errors: `rel`, `structure` or `dict` NULL; the structure or dictionary cannot be read. A file that
cannot be read as records at all (it ends inside a record, or a record is misaligned) is not a
finding: it stops the query with an error naming the file and the byte, like every reader. Sort such
files out first ([guide 5](../guides/05-files-and-formats.md#damaged-files)), or validate file by
file.

```sql
SELECT segnam, rule, message FROM sap_idoc_validate('flight.idoc', 'flight.structure.csv', 'flight.dict.csv');
```

A table of records is grouped per IDoc first, which holds the table's records once more; files stay
flat at any volume (a million IDocs in 500,000 files take ~0.3 GB, [bench](../../bench/README.md)).
IDoc-XML is validated through its records: `CREATE TABLE recs AS SELECT * FROM
sap_idoc_xml_to_records('in.xml', dict)`, then `sap_idoc_validate('recs', …)`. Occurrences and
mandatory segments are SAP's own: a group of segments repeats as often as SAP's definition of the
group allows (`GRP_OCCMAX` in `IDOCTYPE_READ_COMPLETE`), and `mandatory_missing` is checked per
parent instance. Business rules ("does the flight exist?") are SQL joins of your own.

Guides: [3 · Check, then write](../guides/03-building-idocs.md#4-check-then-write).

## Converting flat and XML

### `sap_idoc_to_xml`

```text
sap_idoc_to_xml(flat_path VARCHAR, dict VARCHAR [, encoding := 'utf-8'])
```

A flat IDoc file as IDoc-XML: one row, column `xml` (VARCHAR, always UTF-8). The dictionary names
each field; `encoding` is the flat file's code page. Several IDocs of one basic type become one
root element with an `<IDOC>` each. Segments written under their definition are emitted as their
type.

Namespaced names are written as ABAP's XML serialization writes them, `/` becoming `_-`
(`/BA1/F4_FX_CREATE01` → `<_-BA1_-F4_FX_CREATE01>`). One path, no glob; the result is the whole
document as one value.

Errors: a segment with data the dictionary does not describe; IDocs of more than one basic type in
the file.

```sql
SELECT left(xml, 60) AS xml FROM sap_idoc_to_xml('flight.idoc', 'flight.dict.csv');
```

### `sap_idoc_xml_to_records`

```text
sap_idoc_xml_to_records(xml_path VARCHAR, dict VARCHAR)
```

An IDoc-XML file as flat records, in the shape of `sap_idoc_read_raw`: `SEGNUM`/`PSGNUM` from the
XML nesting, `SDATA` packed by the dictionary. Feed `raw_record` to `COPY … (FORMAT sap_idoc)`, or
validate the records with `sap_idoc_validate`. The file is read one IDoc at a time, so its size does
not matter.

| Column | Type |
|---|---|
| `document_key`, `record_index` | BIGINT |
| `record_type` | VARCHAR |
| `raw_record` | BLOB |

Errors: a segment the dictionary does not describe; a stray root child.

```sql
SELECT record_type, octet_length(raw_record) AS bytes FROM sap_idoc_xml_to_records('flight.xml', 'flight.dict.csv');
```

Guides: [5 · IDoc-XML](../guides/05-files-and-formats.md#idoc-xml).

## Dictionary tooling

The dictionary and the segment tree are described in [guide 2](../guides/02-dictionaries.md).

### `sap_idoc_dict_offsets`

```text
sap_idoc_dict_offsets(src VARCHAR)
```

A dictionary's field offsets computed from the widths alone: each field starts where the previous
field of its segment ends. `src` (a file or table) needs `segnam`, `field_pos`, `field_name`,
`length`; `datatype` is optional.

| Column | Type |
|---|---|
| `segnam`, `field_name`, `datatype` | VARCHAR |
| `field_pos`, `offset`, `length` | BIGINT |

```sql
SELECT segnam, field_name, "offset", length FROM sap_idoc_dict_offsets('flight.dict.csv') LIMIT 3;
```

### `sap_idoc_dict_validate`

```text
sap_idoc_dict_validate(src VARCHAR)
```

One row per structural problem of a dictionary: a negative offset or non-positive length, a field
past `SDATA`'s 1000 characters, a field overlapping the previous one, a duplicate `field_pos`. No
rows means sound.

| Column | Type |
|---|---|
| `segnam`, `field_name`, `problem` | VARCHAR |
| `offset`, `length` | BIGINT |

```sql
SELECT * FROM sap_idoc_dict_validate('flight.dict.csv');
```

### `sap_idoc_structure_validate`

```text
sap_idoc_structure_validate(src)
```

One row per problem of a segment tree (a file or table, e.g. from `sap_idoc_structure`): a duplicate
segment, an unknown parent, a parent cycle, `occmin > occmax`, an `hlevel` that is not the parent's
+ 1. No rows means sound.

| Column | Type |
|---|---|
| `segnam`, `problem` | VARCHAR |

```sql
SELECT * FROM sap_idoc_structure_validate('flight.structure.csv');
```

### `sap_idoc_dict_from_fields`

```text
sap_idoc_dict_from_fields(fields LIST, idoctyp VARCHAR, cimtyp VARCHAR, release VARCHAR) -> STRUCT(…)[]
```

The `PT_FIELDS` list `IDOCTYPE_READ_COMPLETE` returns, reshaped into dictionary rows (`idoctyp`,
`cimtyp`, `release`, `segnam`, `segdef`, `field_pos`, `field_name`, `offset`, `length`, `datatype`,
`data_element`, `description`, `mandatory`). It only reshapes data `erpl_rfc` already returned; no
RFC is made. `sap_idoc_dictionary` is the usual way to get a dictionary.

```sql
SELECT unnest(sap_idoc_dict_from_fields(
         [{SEGMENTTYP: 'E1SBO_CRE', FIELDNAME: 'TEST_RUN', FIELD_POS: 1, BYTE_FIRST: 0, EXTLEN: 1, DATATYPE: 'CHAR'}],
         'FLIGHTBOOKING_CREATEFROMDAT01', '', '740'), recursive := true);
```

### `sap_idoc_version`

```text
sap_idoc_version(tag VARCHAR) -> VARCHAR
```

Returns `'erpl_idoc ' || tag`: proves the extension is loaded.

```sql
SELECT sap_idoc_version('loaded') AS v;
```

## With SAP, through erpl_rfc

These macros need [`erpl_rfc`](https://github.com/DataZooDE/erpl) loaded and a `sap_rfc` secret;
they read SAP tables and call function modules through it. Their arguments must be constants when
the query is bound: a watermark kept in a table reaches the filter through a variable, `SET VARIABLE
since = (SELECT …)`, then `since := getvariable('since')`. SAP accepts an inbound IDoc only from a
sender it knows, through a partner profile (WE20) with an inbound process code.

Every macro here except the two scalar ones takes `secret := 'name'`: the `sap_rfc` secret for each
of its calls to SAP, the EDID4 batches of `sap_idoc_sap_records` included. Without it (or with
`''` or NULL) erpl_rfc picks its default secret, as `sap_read_table` does. One account per IDoc type
or partner is then one secret each:

```text
SELECT * FROM sap_idoc_sap_records(sap_idoc_sap_filter(mestyp := 'SHPCON'), secret := 'sap_wms');
```

[Guide 4](../guides/04-sending-and-monitoring.md) covers sending and monitoring.

### `sap_idoc_params`

```text
sap_idoc_params(idoctyp [, cimtyp := '', version := '4'])
```

A scalar macro: the `IDOCTYPE_READ_COMPLETE` parameters (`PI_IDOCTYP`, `PI_CIMTYP`, `PI_VERSION`)
that `sap_idoc_dictionary` and `sap_idoc_structure` take. Called with literals, it folds to a
constant.

```sql
SELECT sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01') AS params;
```

### `sap_idoc_dictionary`

```text
sap_idoc_dictionary(params [, secret := ''])
```

The type's segment dictionary, read from SAP (`IDOCTYPE_READ_COMPLETE`, plus the decimals of the
fields' domains from `DD01L`). Persist it to a file for offline use.

| Column | Type |
|---|---|
| `idoctyp`, `cimtyp`, `release`, `segnam`, `segdef` | VARCHAR |
| `field_pos`, `offset`, `length` | INTEGER |
| `field_name`, `datatype`, `data_element`, `description` | VARCHAR |
| `mandatory` | BOOLEAN, the segment's flag |
| `decimals` | INTEGER, for DEC/CURR/QUAN fields |

```sql
COPY (SELECT * FROM sap_idoc_dictionary(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01'))) TO 'flight.dict.parquet';
```

Guides: [2 · From SAP](../guides/02-dictionaries.md#from-sap).

### `sap_idoc_structure`

```text
sap_idoc_structure(params [, secret := ''])
```

The segment tree of a basic or extended type, one row per segment in SAP's order. A segment that
heads a group takes the group's occurrences and mandatory flag, as SAP's syntax check does.

| Column | Type |
|---|---|
| `idoctyp`, `cimtyp`, `release`, `segnam`, `segdef`, `parseg` | VARCHAR |
| `nr`, `hlevel` | INTEGER |
| `mandatory` | BOOLEAN |
| `occmin`, `occmax` | BIGINT |

```sql
COPY (SELECT * FROM sap_idoc_structure(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01'))) TO 'flight.structure.parquet';
```

### `sap_idoc_sap_filter`

```text
sap_idoc_sap_filter([mestyp := '', since := NULL, exclusive := false, docnum_from := '', docnum_to := ''])
```

A scalar macro: the one constant filter `sap_idoc_sap_control`, `_status` and `_records` take.
`since` is a TIMESTAMP watermark on EDIDC's `upddat + updtim` (inclusive, or exclusive with
`exclusive := true`); `docnum_from`/`docnum_to` are zero-padded to 16 digits. A NULL counts as not
given. Errors: none of `mestyp`, `since` or a docnum bound given.

```sql
SELECT sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT') AS f;
```

### `sap_idoc_sap_control`

```text
sap_idoc_sap_control(idoc_filter [, secret := ''])
```

EDIDC: one row per IDoc the filter selects, ordered by `docnum`. `upddat`/`updtim` are what a
watermark is kept on; SAP stamps them in the system's time zone.

| Column | Type |
|---|---|
| `docnum`, `status`, `mestyp`, `idoctyp`, `cimtyp`, `direct`, `mandt`, `sndpor`, `sndprt`, `sndprn`, `rcvpor`, `rcvprt`, `rcvprn`, `arckey` | VARCHAR |
| `credat`, `upddat` | DATE |
| `cretim`, `updtim` | TIME |

```sql
SELECT docnum, arckey, status
FROM sap_idoc_sap_control(sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT'));
```

Guides: [4 · Monitoring](../guides/04-sending-and-monitoring.md#monitoring-what-arrived-and-its-status).

### `sap_idoc_sap_status`

```text
sap_idoc_sap_status(idoc_filter [, secret := ''])
```

EDIDS: the status history of the IDocs the filter selects, one row per status record, ordered by
`docnum, countr`. `message` is `statxt` with the variables (`&1`..`&4`, and positional `&`) filled
in.

| Column | Type |
|---|---|
| `docnum`, `countr`, `status`, `statyp`, `stamid`, `stamno`, `segnum`, `segfld`, `stapa1`..`stapa4`, `statxt`, `message` | VARCHAR |
| `logdat`, `credat` | DATE |
| `logtim`, `cretim` | TIME |

```sql
SELECT docnum, status, message
FROM sap_idoc_sap_status(sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT'));
```

### `sap_idoc_sap_records`

```text
sap_idoc_sap_records(idoc_filter [, batch_size := 100, secret := ''])
```

The IDocs the filter selects, whole: per IDoc its control record (`record_index` 0, from EDIDC) and
its data records (EDID4), read `batch_size` IDocs per call. The shape of `sap_idoc_read_raw` plus
the data record's fields, so `sap_idoc_decode_fields` and `sap_idoc_validate` read it like a file.
Needs `/SAPDS/RFC_READ_TABLE2` on the SAP system. The EDID4 batches run on a connection erpl_idoc
opens for itself ([`erpl_idoc_inherit_states`](settings.md#erpl_idoc_inherit_states)).

| Column | Type |
|---|---|
| `document_key` | BIGINT (the DOCNUM) |
| `record_index` | INTEGER |
| `record_type` | VARCHAR |
| `raw_record` | BLOB |
| `docnum`, `segnam`, `segnum`, `psgnum`, `hlevel`, `sdata` | VARCHAR (NULL on the control record, except `docnum`) |

```sql
CREATE TABLE stored AS
SELECT * FROM sap_idoc_sap_records(sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT'));
```

Guides: [4 · What SAP stored](../guides/04-sending-and-monitoring.md#what-sap-stored).

### `sap_idoc_sap_queues`

```text
sap_idoc_sap_queues(queue [, secret := ''])
```

SAP's qRFC inbound queues (SMQ2) for a name or a pattern with `*`, one row per queue. SAP keeps the
units of a queue that is not registered for inbound processing (SMQR) waiting `READY` and creates no
IDoc;
check the queue before and after sending with `unit := 'qrfc'`. A queue named exactly is reported
also when it is empty.

| Column | Type |
|---|---|
| `queue` | VARCHAR |
| `registered` | BOOLEAN, registered in SMQR |
| `registration` | VARCHAR, the SMQR entry it matches |
| `units` | BIGINT, units waiting |
| `state`, `error` | VARCHAR, of the first unit |
| `first_unit` | TIMESTAMP |
| `hint` | VARCHAR, why the units are not processed, when something keeps them |

```sql
SELECT queue, registered, units, state, hint FROM sap_idoc_sap_queues('WMS_1000');
```

Guides: [4 · qRFC](../guides/04-sending-and-monitoring.md#qrfc-the-queue-must-be-registered).

### `sap_idoc_send_records`

```text
sap_idoc_send_records(rel [, unit := 'trfc', queue := NULL, confirm := true, encoding := 'utf-8', secret := ''])
```

Each IDoc of a records table or IDoc file to `IDOC_INBOUND_ASYNCHRONOUS` as one transactional unit
(`unit` `'trfc'`, `'qrfc'` with a `queue`, or `'bgrfc'`). Keep the returned TIDs: a `tid` column in
`rel` resends under them, and SAP does not process a unit twice until it is confirmed
(`confirm := false`, then `sap_rfc_unit_confirm`). Run `sap_idoc_validate` first. SAP accepts the IDoc
only from a sender with a partner profile (WE20).

| Column | Type |
|---|---|
| `document_key` | BIGINT |
| `tid`, `unit_type`, `queue`, `status` | as `erpl_rfc` returns them |

Errors: an IDoc without exactly one control record.

```sql
CREATE TABLE outbound AS SELECT * FROM sap_idoc_read_raw('bookings.idoc');  -- or the table you built
SELECT * FROM sap_idoc_send_records('outbound', unit := 'bgrfc');
```

Guides: [4 · Exactly once](../guides/04-sending-and-monitoring.md#exactly-once-even-through-a-crash).

### `sap_idoc_send`

```text
sap_idoc_send(path [, unit := 'trfc', queue := NULL, confirm := true, encoding := 'utf-8', secret := ''])
```

`sap_idoc_send_records` for an IDoc file.

```sql
SELECT * FROM sap_idoc_send('bookings.idoc');
```
