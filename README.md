<a name="top"></a>

[![License: BSL 1.1](https://img.shields.io/badge/License-BSL%201.1-blue.svg)](LICENSE)
[![DuckDB](https://img.shields.io/badge/DuckDB-2.0.1%20%7C%201.5.6-green.svg)](https://duckdb.org)
[![Community Extension](https://img.shields.io/badge/DuckDB-Community%20Extension-informational.svg)](https://duckdb.org/community_extensions/)
[![Build](https://github.com/DataZooDE/erpl-idoc/actions/workflows/MainDistributionPipeline.yml/badge.svg?branch=main)](https://github.com/DataZooDE/erpl-idoc/actions/workflows/MainDistributionPipeline.yml)

# ERPL IDoc — SAP IDocs in DuckDB: read, build, validate, send, monitor

**SAP IDoc integration in plain SQL.** `erpl_idoc` is a DuckDB extension for SAP **IDocs**, the
documents ALE and EDI interfaces exchange every day: orders, bookings, invoices, POS receipts,
master data. It covers an IDoc's whole life:
- **read** flat files and IDoc-XML into tables, with named and typed fields;
- **build** IDocs from business tables, numbered from the type's segment tree;
- **validate** them against SAP's syntax;
- **send** them into SAP exactly once;
- **monitor** what SAP made of them: status, messages, stored segments.

Reading, building, validating and converting work offline. Sending and monitoring compose with
[`erpl_rfc`](https://github.com/DataZooDE/erpl), part of the same **erpl** SAP family.

**What it doesn't do:** receive SAP's outbound IDocs over RFC (read them from a file port or EDID4
instead), convert to or from X12/EDIFACT, or check business rules (those stay your own SQL). See
[Scope and limits](#-scope-and-limits).

> **🤖 Using an AI assistant?** erpl-idoc ships a [Claude Code plugin](#-claude-code-plugin): seven skills
> organised by task (read a folder of IDocs, build outbound IDocs, find out why SAP rejects a file, send and
> monitor, …) and commands that inspect, validate or trace IDocs for you. Install with
> `/plugin marketplace add DataZooDE/erpl-idoc` → `/plugin install erpl-idoc@erpl-idoc`.

<p align="center">
  <img src="assets/erpl_idoc_demo.gif" alt="erpl_idoc demo: read an IDoc file, decode SDATA into named columns, write a byte-exact IDoc back, and convert flat to IDoc-XML — all in DuckDB SQL" width="820">
</p>

> SEO topics: DuckDB SAP IDoc, read IDoc file SQL, parse EDI_DC40 EDI_DD40, IDoc flat file
> to table, IDoc XML to flat, generate IDoc from SQL, send IDoc to SAP, IDOC_INBOUND_ASYNCHRONOUS,
> IDoc status monitoring EDIDC EDIDS, SAP ALE EDI DuckDB, decode SDATA, segment dictionary WE60,
> IDOCTYPE_READ_COMPLETE, IDoc round trip.

## ✨ Highlights

- **Read any IDoc file as a table**: flat (fixed width or one record per line) or IDoc-XML, one
  file, a glob or a whole archive, in parallel and constant memory.
- **Named, typed fields.** The segment dictionary splits the 1000-character `SDATA` into columns.
  `typed := true` gives `DATE`, `TIME` and `DECIMAL`.
- **Build IDocs from business tables.**
  - `sap_idoc_encode_segment` turns typed values into `SDATA`.
  - `sap_idoc_number` derives `SEGNUM`/`PSGNUM`/`HLEVEL` from the segment tree.
  - `COPY … (FORMAT sap_idoc)` writes the file, fixed width or as SAP's file port writes it.
- **Validate before you send.** `sap_idoc_validate` checks every IDoc against the type's syntax:
  segments, parents, levels, occurrences, mandatory segments, the envelope, and every field's value.
- **Send into SAP exactly once.** With `erpl_rfc`, `sap_idoc_send_records` sends each IDoc as one
  tRFC, qRFC or bgRFC unit, and a resend after a crash does not post twice.
- **Monitor.** `sap_idoc_sap_control`, `_status` and `_records` read EDIDC, EDIDS (with SAP's
  messages) and EDID4, incrementally from a watermark.
- **Code pages and Unicode.** Reads UTF-8, latin-1, cp1252 and ASCII. A Unicode SAP's UTF-8 lines
  are read by character, so the fields after an umlaut aren't shifted.
- **Byte-exact round trips**, flat ⇄ IDoc-XML conversion, and offline use on an air-gapped host.

---

## 🚀 Install

```text
INSTALL erpl_idoc FROM community;
LOAD erpl_idoc;
```

For sending and monitoring, also `INSTALL erpl FROM 'https://get.erpl.io'; LOAD erpl;` and a secret
for the system (`CREATE SECRET … (TYPE sap_rfc, …)`).

### Platforms and DuckDB versions

CI builds and deploys the extension for **DuckDB v2.0.1** and **DuckDB v1.5.6**:
- on `linux_amd64`, `linux_arm64`, `osx_arm64` and `windows_amd64`;
- for v1.5.6 also on `osx_amd64`, which DuckDB 2.0's build tooling no longer produces.

The release gate installs the built artifact into the official DuckDB CLI on every one of those
platforms and calls a function. WebAssembly and the `windows_amd64_mingw`/`rtools` builds are not
published, and DuckDB 1.4.x is no longer supported. To build from source, see the end of this page.

---

## ⚡ Quick start

The SQL on this page runs as shown: `make check_docs` runs every block against the build. The
sample files it uses come from `test/fixtures`; `bash scripts/doc_snippets/fixtures.sh ~/idoc-docs`
puts them in a directory under the names used here, and [guide 1](docs/guides/01-getting-started.md)
says which file is which.

The control record: who sent what.

```sql
SELECT idoctyp, mestyp, sndprn, rcvprn, credat FROM sap_idoc_read_control('flight.idoc');
```

The segments, and one segment type with named, typed fields:

```sql
SELECT segnum, segnam, psgnum, hlevel FROM sap_idoc_read('flight.idoc');

SELECT airlineid, connectid, flightdate, class, passname
FROM sap_idoc_read_segment('flight.idoc', 'E1BPSBONEW', 'flight.dict.csv', typed := true);
```

Every field of every segment, one row each:

```sql
SELECT segnam, field_name, value FROM sap_idoc_read_fields('flight.idoc', 'flight.dict.csv') WHERE value <> '';
```

A folder of files: which types arrived, and how many.

```sql
SELECT idoctyp, count(*) AS idocs FROM sap_idoc_read_control('inbox/*.idoc') GROUP BY idoctyp ORDER BY idoctyp;
```

---

## 📚 Documentation

**Guides**, to read in order, with the sample files from the [quick start](#-quick-start).

| Guide | What it covers |
|---|---|
| [1 · Getting started](docs/guides/01-getting-started.md) | what an IDoc file is; reading control records, segments and fields |
| [2 · Dictionaries and segment trees](docs/guides/02-dictionaries.md) | where field names, types and the segment tree come from; from SAP or by hand |
| [3 · Building IDocs](docs/guides/03-building-idocs.md) | from business rows to a validated file, step by step |
| [4 · Sending and monitoring](docs/guides/04-sending-and-monitoring.md) | exactly-once delivery into SAP; status, messages and stored data, incrementally |
| [5 · Files and formats](docs/guides/05-files-and-formats.md) | framing, code pages, IDoc-XML, archives, damaged files; [embedding erpl_idoc in a service](docs/guides/05-files-and-formats.md#embedding-erpl_idoc-in-a-service) |

**Examples:** complete scenarios that check themselves, run by `make examples` like tests.

| Example | What it shows |
|---|---|
| [Reading an IDoc file](examples/01_read_basics/) | control record, segments, named and typed fields |
| [Order intake from a trading partner](examples/02_order_intake/) | a partner's CSV, code lists, rejections with reasons, IDocs, a file for SAP's inbound port |
| [POS receipts from store systems](examples/03_pos_receipts/) | many receipts with many lines and returns as WPUBON01; the sales report and reconciliation from them |
| [Searching an IDoc archive](examples/04_archive_search/) | inventory of a folder of mixed files; find a document by a business value or the partner's reference |
| [Outbound in other formats](examples/05_outbound_formats/) | the same IDocs as CSV, JSON and IDoc-XML, and back without loss |
| [Code pages](examples/06_code_pages/) | files from non-Unicode SAP, Windows tools and Unicode file ports |
| [The job against SAP](examples/live/) | dictionary from SAP; sending exactly once through a crash; monitoring with a watermark |

**Reference:** [every function](docs/reference/functions.md) (signature, parameters, output,
errors, an example) and [every setting](docs/reference/settings.md). Every function also documents
itself: `SELECT function_name, description, examples FROM duckdb_functions() WHERE function_name
LIKE 'sap_idoc_%'`.

---

## 🤖 Claude Code plugin

erpl-idoc ships a [Claude Code](https://claude.com/claude-code) plugin, so an assistant working with you
on IDocs knows the functions, their traps and what an error means, instead of guessing. Install it in any
Claude Code session:

```
/plugin marketplace add DataZooDE/erpl-idoc
/plugin install erpl-idoc@erpl-idoc
```

On Claude Code 2.1.275 or later this is one step: `/plugin install erpl-idoc --marketplace DataZooDE/erpl-idoc`.

| Skill | The task it helps with |
|---|---|
| `erpl-idoc-setup` | installing, choosing the function for a task, getting a segment dictionary and tree |
| `erpl-idoc-read-files` | what is in this file or folder: control records, typed segments, archive inventory and search |
| `erpl-idoc-build-outbound` | turning business rows into IDoc files SAP accepts, with rejections and their reasons |
| `erpl-idoc-validate-and-repair` | why SAP rejects a file, what each finding means, damaged files and how to fix them |
| `erpl-idoc-send-and-monitor` | posting IDocs into SAP exactly once; status, messages and stored data afterwards |
| `erpl-idoc-formats-and-code-pages` | IDoc-XML ⇄ flat, files from non-Unicode SAP, Windows tools and file ports |
| `erpl-idoc-pipelines` | scheduled inbound and outbound jobs, volume and memory, next steps with other DataZoo plugins |

| Command | Does |
|---|---|
| `/erpl-idoc:inspect <file\|glob> [dict]` | what a file or folder holds: framing, code page, types, partners, a segment sample |
| `/erpl-idoc:validate <file\|glob> <structure> <dict>` | findings grouped by rule, each with its fix |
| `/erpl-idoc:status [docnum\|time range]` | an IDoc's status history in SAP, with error messages explained (needs SAP) |

For SAP tables, function modules and connection setup, add erpl's own plugin:
`/plugin marketplace add DataZooDE/erpl` → `/plugin install erpl@erpl`.

---

## 📖 Function reference

One line per function here; the **[function reference](docs/reference/functions.md)** has each one's
signature, parameters, output columns, errors and an example, and the
**[settings reference](docs/reference/settings.md)** every setting.

An argument that names a dictionary, a structure or a table of records is a **file** when it ends
in `.csv`, `.parquet`, `.json` (or, for records, `.idoc`, a glob, a path with a directory), and
otherwise a **table or view**. A dictionary or structure argument may also be a query in parentheses,
`'(SELECT * FROM my_dict WHERE …)'`, exactly one `SELECT`
([details](docs/reference/functions.md#arguments-shared-by-many-functions)).

### Reading

| Function | What you get |
|---|---|
| [`sap_idoc_read`](docs/reference/functions.md#sap_idoc_read) | one row per data record: `document_key, docnum, segnum, segnam, psgnum, hlevel, mandt, sdata` |
| [`sap_idoc_read_control`](docs/reference/functions.md#sap_idoc_read_control) | one row per IDoc: all 36 `EDI_DC40` fields (flat **or** XML) |
| [`sap_idoc_read_segment`](docs/reference/functions.md#sap_idoc_read_segment) | one segment type as named columns, `VARCHAR` or (`typed := true`) `DATE`/`TIME`/`DECIMAL` |
| [`sap_idoc_read_fields`](docs/reference/functions.md#sap_idoc_read_fields) | **every field of every record** in one call, as long rows |
| [`sap_idoc_read_raw`](docs/reference/functions.md#sap_idoc_read_raw) | one row per physical record with its exact bytes, the byte-exact writer source |
| [`sap_idoc_read_xml`](docs/reference/functions.md#sap_idoc_read_xml) | generic long rows from an IDoc-XML file, no dictionary needed |

The flat-file readers take a path, a glob or a `LIST` of paths, read in parallel and in constant
memory, and keep file and record order. `document_key` restarts in every file: join on
`(filename, document_key)`. [Typed fields](docs/reference/functions.md#typed-fields) lists the type
mapping.

```sql
SELECT regexp_extract(c.filename, '[^/]+$') AS file, c.document_key, c.idoctyp, s.passname
FROM sap_idoc_read_control('inbox/*.idoc', filename := true) c
JOIN sap_idoc_read_segment('inbox/*.idoc', 'E1BPSBONEW', 'flight.dict.csv', filename := true) s
  USING (filename, document_key);
```

Records that are already **in a table** (built in SQL, pulled from SAP, taken from a queue) decode
the same way as a file:

| Function | What you get |
|---|---|
| [`sap_idoc_decode_fields`](docs/reference/functions.md#sap_idoc_decode_fields) | the long rows of `sap_idoc_read_fields`, for a table shaped like `sap_idoc_read_raw` |
| [`sap_idoc_decode`](docs/reference/functions.md#sap_idoc_decode) | one segment's `SDATA` as a `STRUCT` of named, optionally typed fields |
| [`sap_idoc_control_fields`](docs/reference/functions.md#sap_idoc_control_fields) | a control record's `EDI_DC40` fields as a `STRUCT` |
| [`sap_idoc_data_fields`](docs/reference/functions.md#sap_idoc_data_fields) | a data record's `EDI_DD40` fields as a `STRUCT` |

### Writing and building

| Function | Produces |
|---|---|
| [`COPY … (FORMAT sap_idoc)`](docs/reference/functions.md#copy--format-sap_idoc) | an IDoc file, fixed-width or one record per line; or one file per group (`file_column`) in one COPY |
| [`sap_idoc_encode_segment`](docs/reference/functions.md#sap_idoc_encode_segment) | `SDATA` from **typed values**, matched to the dictionary by field name; never a silent cut |
| [`sap_idoc_encode_segment_error`](docs/reference/functions.md#sap_idoc_encode_segment_error) | why `sap_idoc_encode_segment` would reject a row, or NULL |
| [`sap_idoc_number`](docs/reference/functions.md#sap_idoc_number) | `segnum`, `psgnum` and `hlevel` for every segment, from the segment tree |
| [`sap_idoc_encode_data_record`](docs/reference/functions.md#sap_idoc_encode_data_record) | an `EDI_DD40` data record |
| [`sap_idoc_encode_control`](docs/reference/functions.md#sap_idoc_encode_control) | an `EDI_DC40` control record from a STRUCT of the fields to set |
| [`sap_idoc_encode_sdata`](docs/reference/functions.md#sap_idoc_encode_sdata) | `SDATA` from raw slices |

```text
COPY (<one BLOB/VARCHAR column of records, in file order>)
  TO 'file.idoc' (FORMAT sap_idoc [, framing 'fixed'|'lf'|'crlf'] [, dict '<dictionary>'] [, validate true])
```

[Guide 3](docs/guides/03-building-idocs.md) goes from business rows to a validated file, step by
step.

### Validating

| Function | What you get |
|---|---|
| [`sap_idoc_validate`](docs/reference/functions.md#sap_idoc_validate) | one row per problem (structure, envelope, field values) of a file, glob, list or records table; no rows means sound |

```sql
SELECT segnam, rule, message FROM sap_idoc_validate('flight.idoc', 'flight.structure.csv', 'flight.dict.csv');
```

### Converting (flat ⇄ XML)

| Function | Direction |
|---|---|
| [`sap_idoc_to_xml`](docs/reference/functions.md#sap_idoc_to_xml) | flat → IDoc-XML text (always UTF-8) |
| [`sap_idoc_xml_to_records`](docs/reference/functions.md#sap_idoc_xml_to_records) | IDoc-XML → flat records, for `COPY … (FORMAT sap_idoc)` |

### Dictionary tooling

| Function | Purpose |
|---|---|
| [`sap_idoc_dict_offsets`](docs/reference/functions.md#sap_idoc_dict_offsets) | field offsets from widths (author a dictionary from field order and width) |
| [`sap_idoc_dict_validate`](docs/reference/functions.md#sap_idoc_dict_validate) | structural problems of a dictionary; empty = sound |
| [`sap_idoc_structure_validate`](docs/reference/functions.md#sap_idoc_structure_validate) | problems of a segment tree; empty = sound |
| [`sap_idoc_dict_from_fields`](docs/reference/functions.md#sap_idoc_dict_from_fields) | a raw `IDOCTYPE_READ_COMPLETE` field list as dictionary rows |
| [`sap_idoc_version`](docs/reference/functions.md#sap_idoc_version) | smoke function: returns `erpl_idoc <name>` |

### With SAP, through `erpl_rfc`

| Function | What it does |
|---|---|
| [`sap_idoc_params`](docs/reference/functions.md#sap_idoc_params) | the IDoc type parameters `sap_idoc_dictionary` and `sap_idoc_structure` take |
| [`sap_idoc_dictionary`](docs/reference/functions.md#sap_idoc_dictionary) | the type's dictionary, with `decimals` and `mandatory` |
| [`sap_idoc_structure`](docs/reference/functions.md#sap_idoc_structure) | the segment tree |
| [`sap_idoc_send_records`](docs/reference/functions.md#sap_idoc_send_records) | each IDoc of a records table into SAP as **one transactional unit**, exactly once (tRFC, qRFC, bgRFC) |
| [`sap_idoc_send`](docs/reference/functions.md#sap_idoc_send) | the same for an IDoc file |
| [`sap_idoc_sap_filter`](docs/reference/functions.md#sap_idoc_sap_filter) | the one constant filter the readers below take |
| [`sap_idoc_sap_control`](docs/reference/functions.md#sap_idoc_sap_control) | EDIDC: one row per IDoc |
| [`sap_idoc_sap_status`](docs/reference/functions.md#sap_idoc_sap_status) | EDIDS: the status history, messages filled in |
| [`sap_idoc_sap_records`](docs/reference/functions.md#sap_idoc_sap_records) | EDID4 and EDIDC as whole IDocs, in the shape of `sap_idoc_read_raw` |
| [`sap_idoc_sap_queues`](docs/reference/functions.md#sap_idoc_sap_queues) | qRFC inbound queues: registered or not, units waiting, and a hint |

```sql
COPY (SELECT * FROM sap_idoc_dictionary(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01'))) TO 'flight.dict.parquet';

SELECT docnum, arckey, status
FROM sap_idoc_sap_control(sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT',
                                              since := TIMESTAMP '2026-12-01 00:00:00'));
```

[Guide 4](docs/guides/04-sending-and-monitoring.md) covers the SAP side, exactly-once delivery, and
monitoring.

---

## 🔤 The segment dictionary and the segment tree

The **segment dictionary** is any relation (a file, a table, a view) with these columns:

```text
idoctyp, cimtyp, release, segnam, segdef, field_pos, field_name, offset, length, datatype,
data_element, description, mandatory, decimals      -- the last four are optional
```

- Column names are case-insensitive.
- `segnam` is the lookup key.
- `offset` is the 0-based position inside `SDATA`, `length` the width.

The **segment tree** (`segnam, parseg, hlevel, occmin, occmax, mandatory, …`) drives numbering
and validation. Both are read from SAP once (`sap_idoc_dictionary`, `sap_idoc_structure`) and
kept as files; [guide 2](docs/guides/02-dictionaries.md) shows both ways, from SAP and by hand.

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

## 🧭 Scope and limits

**In scope:**
- flat `EDI_DC40`/`EDI_DD40` and IDoc-XML, reading and writing;
- dictionary-driven, typed fields;
- building, numbering and validating IDocs;
- sending them into SAP as transactional units, and monitoring EDIDC, EDIDS and EDID4 (with
  `erpl_rfc`);
- multi-IDoc files, globs and archives;
- `utf-8`/`ascii`/`latin-1`/`cp1252`;
- byte-exact round trips.

**Not (yet):**
- receiving SAP's **outbound** IDocs over RFC (read them from a file port or with
  `sap_idoc_sap_records` instead);
- X12/EDIFACT conversion;
- business-rule validation, which stays SQL of your own;
- globs for the **XML** functions (one file per call; each file is read one IDoc at a time, so
  its size does not matter).

**Good to know:**
- SAP's file port writes one record per line, each data record only as long as its segment
  (`SEGLEN + 63`); `erpl_idoc` pads such lines. Widths count characters: in a Unicode SAP's UTF-8
  file, an umlaut is two bytes in one position, and such lines are read by character. A record
  exactly 524 or 1063 *bytes* wide stays byte-sliced.
- SAP's file port writes a segment's **definition** into `SEGNAM` (`E2EDK01005`, `Z2MARAM000`), EDID4
  and IDoc-XML its **type** (`E1EDK01`, `Z1MARAM`). Every function that works from a dictionary
  (`sap_idoc_read_fields`, `_read_segment`, `_decode`, `_decode_fields`, `_validate`, `_to_xml`) reads a
  definition as its type and reports the type; `sap_idoc_read`/`_read_raw` show `SEGNAM` as written.
- qRFC units go nowhere if SAP has not registered the queue for inbound processing (SMQR): they wait
  in SMQ2 and no IDoc is created. Check the queue with `sap_idoc_sap_queues`.
- `document_key` restarts in every file: join on `(filename, document_key)`.
- `COPY … TO 'out/sub/file.idoc'` does not create a missing `out/sub`, just as DuckDB's own `COPY`
  (`FORMAT csv`, `parquet`) does not: the error is `Cannot open file …`. Create it first (`mkdir -p`).
- `COPY` writes rows in the order given. Records read by the readers come in file order; records
  you build yourself need an `ORDER BY`.
- A large file is read by up to `erpl_idoc_split_threads` threads (8; `0` = all of DuckDB's),
  in ranges of `erpl_idoc_split_size` (`'32MiB'`; `'0'` = one thread per file). Every thread of an
  order-keeping `COPY` or `CREATE TABLE AS` buffers its rows, so fewer threads use less memory.
- Dictionaries, structures and `sap_idoc_sap_records`' EDID4 batches are read on a connection
  erpl_idoc opens for itself, with your session's settings. A host that tells callers apart by
  `ClientContextState` entries on their connection (a guard, an audit) lists their keys in
  `erpl_idoc_inherit_states` (`'key1,key2'`); those entries of the caller are then shared with that
  connection. A key the caller has no entry under is skipped, without an error. The entries'
  callbacks run for that connection's queries too, all inside the caller's statement: after the
  caller's `QueryBegin`, per query of that connection `TransactionBegin`, `QueryBegin`,
  `TransactionCommit` (or `TransactionRollback`), `QueryEnd` (in this order on DuckDB 1.x; one to three queries per dictionary
  read, one per EDID4 batch, from worker threads, possibly at the same time), and on every DuckDB line all
  of them before the caller's `QueryEnd`. `erpl_idoc_query_arguments` and `erpl_idoc_inherit_states` hold for the whole
  database (`SET SESSION` is refused) and follow `lock_configuration`.
- `sap_idoc_read_segment`'s column names are lower-case. `sap_idoc_read_fields` returns `field_name`
  as the dictionary spells it.

---

## ⬆️ Upgrading

Every release's changes are in the [CHANGELOG](CHANGELOG.md).

### From v2026.12.15

- The dictionary-driven functions (`sap_idoc_read_fields`, `sap_idoc_read_segment`,
  `sap_idoc_decode`, `sap_idoc_decode_fields`, `sap_idoc_validate`, `sap_idoc_to_xml`) report a
  segment that SAP's file port wrote under its **definition** (`Z2MARAM000`, `E2EDK01005`) by its
  **type** (`Z1MARAM`, `E1EDK01`), as EDID4 and IDoc-XML do. Such records used to come back as unknown
  segments; a filter or join on the definition name (`segnam = 'E2EDK01005'`) now matches nothing
  there, so filter on the type. `sap_idoc_read` and `sap_idoc_read_raw` still show `SEGNAM` as written.
- A dictionary or structure argument written as a query must be exactly one `SELECT`; one with a `;`
  or a second statement is refused. `erpl_idoc_query_arguments = false` refuses query arguments
  altogether ([Embedding erpl_idoc in a service](docs/guides/05-files-and-formats.md#embedding-erpl_idoc-in-a-service)).

### From v2026.11.x

- `sap_idoc_encode_control` takes a STRUCT of the fields to set, or a LIST of **all 36** fields;
  a shorter list, which earlier releases padded, is an error, so a value cannot land in the wrong
  field.
- `sap_idoc_sap_records` returns a control record per IDoc (`record_type 'C'`, `record_index 0`)
  besides the data records; a plain `count(*)` grows by one row per IDoc.
- The encoders refuse what they used to cut or round: a value longer than its field, a DOUBLE in a
  text field or with more decimals than the field, a date outside 0001-9999, a control character.
- The readers keep file and record order, so a `COPY` of one file needs no `ORDER BY`.

---

## 🛠️ Build from source

```sh
git clone --recurse-submodules https://github.com/DataZooDE/erpl-idoc.git
cd erpl-idoc
GEN=ninja make debug
make sql_tests core_tests    # SQL and C++ tests, offline
make examples check_docs     # the examples and every SQL block of the docs, offline
```

With the a4h trial and `erpl_rfc` (from a sibling checkout of [erpl](https://github.com/DataZooDE/erpl)),
`make e2e`, `make examples_live` and `make check_docs_live` run against SAP.

The `duckdb` submodule tracks **DuckDB v2.0.1**, with `extension-ci-tools` on `v2.0-cyanoptera`;
v1.5.6 is covered by CI. On 2.0 the `build/release/duckdb` shell does not link the extension
statically, so use `build/release/test/unittest`, or `LOAD
'build/release/extension/erpl_idoc/erpl_idoc.duckdb_extension'` in a shell started with
`-unsigned`.

`tinyxml2` (IDoc-XML) comes from vcpkg; set `VCPKG_ROOT` before building.

## 🤝 Contributing

Issues and PRs are welcome. The engineering norm here is **TDD with no mocks**: "done" means it
works end to end against a real SAP system. Documentation is held to the same standard:
- every SQL block in the README and `docs/` runs under `make check_docs`;
- every example checks itself under `make examples`;
- every `sap_idoc_*` name and setting the docs mention exists, and every registered function and
  setting has a section in the [reference](docs/reference/functions.md);
- every relative link and anchor in the markdown resolves (`make check_links`);
- the plugin's version is the newest release in the [CHANGELOG](CHANGELOG.md).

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
