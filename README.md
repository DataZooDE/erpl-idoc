<a name="top"></a>

<p align="center">
  <img src="docs/assets/erpl-logo.png" alt="ERPL logo" width="96" height="96">
</p>

<h1 align="center">ERPL IDoc</h1>
<p align="center"><strong>SAP IDocs in DuckDB, in plain SQL</strong></p>

<p align="center">
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-BSL%201.1-blue.svg" alt="License: BSL 1.1"></a>
  <a href="https://duckdb.org"><img src="https://img.shields.io/badge/DuckDB-2.0.1%20%7C%201.5.6-green.svg" alt="DuckDB 2.0.1 | 1.5.6"></a>
  <a href="https://duckdb.org/community_extensions/"><img src="https://img.shields.io/badge/DuckDB-Community%20Extension-informational.svg" alt="DuckDB Community Extension"></a>
  <a href="https://github.com/DataZooDE/erpl-idoc/actions/workflows/MainDistributionPipeline.yml"><img src="https://github.com/DataZooDE/erpl-idoc/actions/workflows/MainDistributionPipeline.yml/badge.svg?branch=main" alt="Build"></a>
  <a href="#claude-code-plugin"><img src="https://img.shields.io/badge/Claude_Code-skills_plugin-8A2BE2.svg" alt="Claude Code plugin"></a>
</p>

<p align="center"><img src="docs/assets/header.svg" alt="IDoc files, IDoc-XML and the IDocs stored in SAP are read into typed DuckDB tables, and business tables are written out as IDoc files, IDoc-XML, or sent into SAP exactly once" width="860"></p>

`erpl_idoc` is a DuckDB extension for SAP IDocs, the documents that ALE and EDI interfaces exchange every day:
orders, deliveries, bookings, invoices, POS receipts, master data.

- **Read** IDoc files (fixed width or one record per line, in any common code page) and IDoc-XML into tables: one
  file, a folder or an archive at a time. Segments come back as named columns, typed as `DATE`, `TIME` and
  `DECIMAL` if you like.
- **Build** IDocs from business tables: field values encoded and checked, segments numbered from the IDoc type's
  segment tree, files written as SAP's file port reads them.
- **Validate** IDocs against the type's syntax before SAP sees them, with one row per problem.
- **Send** IDocs into SAP exactly once, as tRFC, qRFC or bgRFC units, and **monitor** what SAP made of them:
  status, messages, stored segments.

Who it is for: SAP integration developers, EDI and middleware teams, and data teams who get IDoc files from
partners or have to produce them. You need SQL, not ABAP. Reading, building, validating and converting work
offline; sending and monitoring use [`erpl_rfc`](https://github.com/DataZooDE/erpl).

It is part of the [erpl](https://erpl.io) family, next to [`erpl_edi`](https://github.com/DataZooDE/erpl-edi)
(e-invoices and EDI) and `erpl_rfc` (SAP RFC).

## Install

```text
INSTALL erpl_idoc FROM community;
LOAD erpl_idoc;
```

`SELECT extension_version FROM duckdb_extensions() WHERE extension_name = 'erpl_idoc'` shows which version you
have; the [changelog](CHANGELOG.md) says what is new, and what to act on when you upgrade.

To send and monitor, add erpl and a secret for your SAP system:

```text
INSTALL erpl FROM 'https://get.erpl.io';   -- start DuckDB with `duckdb -unsigned`
LOAD erpl;
CREATE SECRET my_sap (TYPE sap_rfc, ASHOST 'sap.example.com', SYSNR '00', CLIENT '100',
                      USER 'RFC_USER', PASSWD '...', LANG 'EN');
```

## Your first query

Point `sap_idoc_read_control` at a folder of IDoc files. Every IDoc becomes a row with its control record: type,
message type, sender, receiver, dates.

```text
SELECT idoctyp, mestyp, sndprn, rcvprn, credat, filename
FROM sap_idoc_read_control('inbox/*.idoc', filename := true);
```

The queries below use the sample files of this repository. From a checkout, copy them under the names used here:

```text
git clone https://github.com/DataZooDE/erpl-idoc && cd erpl-idoc
bash scripts/doc_snippets/fixtures.sh ~/idoc-docs && cd ~/idoc-docs
duckdb -cmd "LOAD erpl_idoc"     # after the INSTALL above, once
```

A folder of mixed IDoc files: which types arrived, and how many.

```sql
SELECT idoctyp, mestyp, count(*) AS idocs
FROM sap_idoc_read_control('inbox/*.idoc')
GROUP BY ALL ORDER BY idoctyp;
```

```text
┌───────────────────────────────┬─────────────────────────────┬───────┐
│            idoctyp            │           mestyp            │ idocs │
├───────────────────────────────┼─────────────────────────────┼───────┤
│ ACC_BILLING02                 │ ACC_BILLING                 │     1 │
│ ADRMAS03                      │ ADRMAS                      │     1 │
│ ALEAUD01                      │ ALEAUD                      │     1 │
│ ALEREQ01                      │ ALEREQ                      │     1 │
│ BANK_CREATE01                 │ BANK_CREATE                 │     1 │
│ FLIGHTBOOKING_CREATEFROMDAT01 │ FLIGHTBOOKING_CREATEFROMDAT │     1 │
│ TXTRAW01                      │ TXTRAW                      │     1 │
│ WPUBON01                      │ WPUBON                      │     1 │
│ WPUWBW01                      │ WPUWBW                      │     1 │
└───────────────────────────────┴─────────────────────────────┴───────┘
```

The framing (fixed width, or one record per line as SAP's file port writes it) is detected. A file that is not an
IDoc, or is cut off, is an error that says so.

## What you can do

### Read IDoc files as tables

A segment's 1000-character `SDATA` holds its fields side by side. The **segment dictionary** (field names, offsets,
lengths and types per segment, read from SAP once or written by hand) splits it into named columns:

```sql
SELECT airlineid, connectid, flightdate, class, passname
FROM sap_idoc_read_segment('flight.idoc', 'E1BPSBONEW', 'flight.dict.csv', typed := true);
```

```text
┌───────────┬───────────┬────────────┬─────────┬──────────┐
│ airlineid │ connectid │ flightdate │  class  │ passname │
│  varchar  │  varchar  │    date    │ varchar │ varchar  │
├───────────┼───────────┼────────────┼─────────┼──────────┤
│ LH        │ 0400      │ 2026-07-15 │ Y       │ MUELLER  │
└───────────┴───────────┴────────────┴─────────┴──────────┘
```

Every field of every segment, one row each, for when you don't know yet what you are looking for:

```sql
SELECT segnam, field_name, value
FROM sap_idoc_read_fields('flight.idoc', 'flight.dict.csv')
WHERE value <> '' LIMIT 5;
```

```text
┌────────────┬────────────┬──────────┐
│   segnam   │ field_name │  value   │
├────────────┼────────────┼──────────┤
│ E1BPSBONEW │ AIRLINEID  │ LH       │
│ E1BPSBONEW │ CONNECTID  │ 0400     │
│ E1BPSBONEW │ FLIGHTDATE │ 20260715 │
│ E1BPSBONEW │ CUSTOMERID │ 00000042 │
│ E1BPSBONEW │ CLASS      │ Y        │
└────────────┴────────────┴──────────┘
```

The readers take a file, a glob or a list, read in parallel and in constant memory, and keep file and record order.
`document_key` numbers the IDocs within a file; join the readers on `(filename, document_key)`.

Guides: [getting started](docs/guides/01-getting-started.md), [dictionaries and segment trees](docs/guides/02-dictionaries.md)
(from SAP or by hand).

### Build IDocs from business tables

One row per segment, its fields as typed values. `sap_idoc_encode_segment` writes them into `SDATA`,
`sap_idoc_number` numbers the segments from the segment tree, and `COPY … (FORMAT sap_idoc)` writes the file:

```sql
CREATE TABLE bookings AS SELECT * FROM (VALUES
  (1, 'LH', 400, DATE '2030-12-15', 42, 'Y', 55, 'Anna Müller'),
  (2, 'LH', 400, DATE '2030-12-15', 42, 'C', 55, 'Jörg Weiß')
) t(booking_id, airline, connid, fldate, customer, class, agency, passenger);

CREATE TABLE segments AS
SELECT booking_id AS document_key, 1 AS ord, 'E1SBO_CRE' AS segnam,
       sap_idoc_encode_segment('E1SBO_CRE', {test_run: ''}, 'flight.dict.csv') AS sdata
FROM bookings
UNION ALL
SELECT booking_id, 2, 'E1BPSBONEW',
       sap_idoc_encode_segment('E1BPSBONEW', {airlineid: airline, connectid: connid, flightdate: fldate,
                               customerid: customer, class: class, agencynum: agency, passname: passenger},
                               'flight.dict.csv')
FROM bookings;

CREATE TABLE outbound AS
SELECT booking_id AS document_key, 0 AS record_index, 'C' AS record_type,
       sap_idoc_encode_control({tabnam: 'EDI_DC40', mandt: '001', direct: '2',
                                idoctyp: 'FLIGHTBOOKING_CREATEFROMDAT01', mestyp: 'FLIGHTBOOKING_CREATEFROMDAT',
                                sndpor: 'SAPA4H', sndprt: 'LS', sndprn: 'A4HCLNT001',
                                rcvpor: 'SAPA4H', rcvprt: 'LS', rcvprn: 'A4HCLNT001',
                                arckey: 'BOOKING-' || booking_id}) AS raw_record
FROM bookings
UNION ALL
SELECT document_key, segnum, 'D', sap_idoc_encode_data_record(segnam, '001', 0, segnum, psgnum, hlevel, sdata)
FROM sap_idoc_number('segments', 'flight.structure.csv');

COPY (SELECT raw_record FROM outbound ORDER BY document_key, record_index)
  TO 'flights_out.idoc' (FORMAT sap_idoc, framing 'lf', dict 'flight.dict.csv');

SELECT passname, flightdate, class
FROM sap_idoc_read_segment('flights_out.idoc', 'E1BPSBONEW', 'flight.dict.csv', typed := true);
```

```text
┌─────────────┬────────────┬─────────┐
│  passname   │ flightdate │  class  │
├─────────────┼────────────┼─────────┤
│ Anna Müller │ 2030-12-15 │ Y       │
│ Jörg Weiß   │ 2030-12-15 │ C       │
└─────────────┴────────────┴─────────┘
```

A `DATE` becomes `YYYYMMDD`, NUMC is zero-padded, decimals are written the way SAP writes them, and an umlaut takes
one position, as in a Unicode SAP. Nothing is cut or rounded silently. Guide:
[building IDocs](docs/guides/03-building-idocs.md).

### Validate before you send

`sap_idoc_validate` checks IDocs against the type's segment tree and dictionary: unknown segments, wrong parent or
level, too many occurrences, missing mandatory segments, and every field's value. No rows means the IDocs are
sound. A second passenger in one booking is something the type does not allow:

```sql
CREATE TABLE broken AS
SELECT * FROM outbound WHERE document_key = 1
UNION ALL
SELECT 1, 3, 'D', sap_idoc_encode_data_record('E1BPSBONEW', '001', 0, 3, 1, 2,
                    (SELECT sdata FROM segments WHERE document_key = 2 AND segnam = 'E1BPSBONEW'));

SELECT document_key, segnum, segnam, rule, message
FROM sap_idoc_validate('broken', 'flight.structure.csv', 'flight.dict.csv');
```

```text
┌──────────────┬────────┬────────────┬──────────┬───────────────────────────────────────────────┐
│ document_key │ segnum │   segnam   │   rule   │                    message                    │
├──────────────┼────────┼────────────┼──────────┼───────────────────────────────────────────────┤
│            1 │      3 │ E1BPSBONEW │ too_many │ 2 x E1BPSBONEW under one E1SBO_CRE, at most 1 │
└──────────────┴────────┴────────────┴──────────┴───────────────────────────────────────────────┘
```

A bad value is caught one step earlier. `sap_idoc_encode_segment_error` returns the reason a row would be refused,
or NULL, so one bad row goes back to its sender instead of stopping the batch:

```sql
SELECT sap_idoc_encode_segment_error('E1BPSBONEW', {passname: 'A passenger name longer than the field'},
                                     'flight.dict.csv') AS reason;
```

```text
sap_idoc_encode_segment: E1BPSBONEW-PASSNAME: 'A passenger name longer than the field' is 38 characters, the field holds 25
```

Guide: [building IDocs](docs/guides/03-building-idocs.md#4-check-then-write). The `/erpl-idoc:validate` command of
the plugin explains each finding with its fix.

### IDoc-XML, code pages, damaged files

- **IDoc-XML.** `sap_idoc_read_control` reads IDoc-XML like a flat file; `sap_idoc_to_xml` and
  `sap_idoc_xml_to_records` convert between the two, byte for byte for canonically numbered IDocs.
- **Code pages.** UTF-8, latin-1, cp1252 and ASCII. A Unicode SAP's file port writes UTF-8 lines, which are read by
  character, so the fields after an umlaut are not shifted:

  ```sql
  SELECT passname FROM sap_idoc_read_segment('flight_utf8.idoc', 'E1BPSBONEW', 'flight.dict.csv');
  ```

  ```text
  Müller €
  ```

- **Segment definitions.** SAP's file port writes a segment's definition (`E2EDK01005`) where EDID4 and IDoc-XML
  carry its type (`E1EDK01`); the functions that work from a dictionary read both as the type.
- **Damaged files** say where they break (`truncated.idoc: the file ends inside record #1 (byte 524)`), and
  `sap_idoc_read_raw` returns every record's exact bytes for a repair.

Guide: [files and formats](docs/guides/05-files-and-formats.md).

### Send into SAP exactly once, and monitor

With `erpl_rfc` loaded, `sap_idoc_send_records` sends each IDoc of a table as one tRFC, qRFC or bgRFC unit; a
resend after a crash does not post twice. The monitoring readers follow EDIDC, EDIDS (with SAP's messages) and
EDID4 from a watermark. The dictionary and the segment tree come from SAP the same way:

```sql
COPY (SELECT * FROM sap_idoc_dictionary(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01'))) TO 'flight.dict.parquet';

SELECT docnum, arckey, status
FROM sap_idoc_sap_control(sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT',
                                              since := TIMESTAMP '2026-12-01 00:00:00'));
```

`sap_idoc_sap_queues` says whether a qRFC queue is registered for inbound processing, and what waits in it. Guide:
[sending and monitoring](docs/guides/04-sending-and-monitoring.md).

## What is supported

| | Read | Write |
|---|---|---|
| Flat IDoc files, fixed width (`EDI_DC40`/`EDI_DD40`, 524 and 1063 bytes) | ✅ | ✅ |
| Flat IDoc files, one record per line (SAP's file port, LF or CRLF) | ✅ | ✅ |
| IDoc-XML | ✅ | ✅ |
| Basic types and extensions (`CIMTYP`), segment definitions in `SEGNAM` | ✅ | ✅ |
| Code pages: UTF-8, latin-1, cp1252, ASCII | ✅ | UTF-8 and single-byte |
| Many files: globs, lists, archives, remote file systems (`s3://`, `https://`) | ✅ | one file per group (`file_column`) |
| SAP: EDIDC, EDIDS, EDID4, qRFC queues (with erpl_rfc) | ✅ | – |
| SAP: inbound IDocs as tRFC, qRFC or bgRFC units (with erpl_rfc) | – | ✅ exactly once |
| Segment dictionary and tree, from SAP (`IDOCTYPE_READ_COMPLETE`) or by hand | ✅ | – |

**Platforms.** CI builds and deploys for DuckDB v2.0.1 and v1.5.6 on `linux_amd64`, `linux_arm64`, `osx_arm64` and
`windows_amd64`, and for v1.5.6 also on `osx_amd64`. The release gate loads every artifact into the official DuckDB
CLI on its platform. WebAssembly and DuckDB 1.4.x are not supported.

## Documentation

| Guide | For |
|---|---|
| [1 Getting started](docs/guides/01-getting-started.md) | what an IDoc file is; control records, segments and fields |
| [2 Dictionaries and segment trees](docs/guides/02-dictionaries.md) | where field names, types and the tree come from; from SAP or by hand |
| [3 Building IDocs](docs/guides/03-building-idocs.md) | from business rows to a validated file, step by step |
| [4 Sending and monitoring](docs/guides/04-sending-and-monitoring.md) | exactly-once delivery into SAP; status, messages and stored data, incrementally |
| [5 Files and formats](docs/guides/05-files-and-formats.md) | framing, code pages, IDoc-XML, archives, damaged files, byte-for-byte guarantees, embedding in a service |
| [Function reference](docs/reference/functions.md) | every function: signature, parameters, output columns, errors, an example |
| [Settings](docs/reference/settings.md) | every setting: type, default, scope |
| [Changelog](CHANGELOG.md) | what changed in each release, and what to act on |

**Examples.** [`examples/`](examples/README.md) holds complete scenarios that check themselves: reading an IDoc
file, order intake from a trading partner, POS receipts, searching an archive, outbound formats, code pages, and
[the job against SAP](examples/live/). `make examples` runs them like tests.

## Claude Code plugin

`plugins/erpl-idoc` is a Claude Code plugin. Its skills let Claude do the tasks above with you, knowing the
functions, their traps and what an error means instead of guessing:

```text
/plugin marketplace add DataZooDE/erpl-idoc
/plugin install erpl-idoc@erpl-idoc
```

| Skill | The task it helps with |
|---|---|
| `erpl-idoc-setup` | installing, choosing the function for a task, getting a segment dictionary and tree |
| `erpl-idoc-read-files` | what is in this file or folder: control records, typed segments, archive inventory and search |
| `erpl-idoc-build-outbound` | turning business rows into IDoc files SAP accepts, with rejections and their reasons |
| `erpl-idoc-validate-and-repair` | why SAP rejects a file, what each finding means, damaged files and how to fix them |
| `erpl-idoc-send-and-monitor` | posting IDocs into SAP exactly once; status, messages and stored data afterwards |
| `erpl-idoc-formats-and-code-pages` | IDoc-XML ⇄ flat, files from non-Unicode SAP, Windows tools and file ports |
| `erpl-idoc-pipelines` | scheduled inbound and outbound jobs, volume and memory, next steps with other DataZoo plugins |

Commands: `/erpl-idoc:inspect` (what a file or folder holds), `/erpl-idoc:validate` (findings grouped by rule, each
with its fix) and `/erpl-idoc:status` (an IDoc's history in SAP, its messages explained). For SAP tables, function
modules and connections, add erpl's own plugin: `/plugin marketplace add DataZooDE/erpl`, then
`/plugin install erpl@erpl`.

## Scope and limits

- **No outbound IDocs over RFC.** SAP's outbound IDocs are read from a file port or from EDID4
  (`sap_idoc_sap_records`); `erpl_idoc` is not an RFC server.
- **IDocs only.** EDIFACT, X12 and e-invoices are [`erpl_edi`](https://github.com/DataZooDE/erpl-edi)'s, which
  turns invoices into INVOIC02 records that `erpl_idoc` writes.
- **Validation is syntax.** Business rules (may this customer order this material?) stay SQL of your own.
- **The XML functions take one file per call.** They read one IDoc at a time, so a file's size does not matter.
- **qRFC needs a registered queue.** Units for a queue SAP has not registered for inbound processing (SMQR) wait in
  SMQ2 and create no IDoc; `sap_idoc_sap_queues` shows it.
- **`COPY` writes rows in the order given** and does not create a missing directory, like DuckDB's own `COPY`.
- **Memory.** A large file is read by up to `erpl_idoc_split_threads` threads; fewer threads buffer less in an
  order-keeping `COPY`. The [settings](docs/reference/settings.md) say how to tune it.

## Build

```text
git clone --recurse-submodules https://github.com/DataZooDE/erpl-idoc && cd erpl-idoc
GEN=ninja make debug
make sql_tests core_tests      # SQL and C++ tests, offline
make examples check_docs       # the examples, and every SQL block, name and link of the docs
make test_telemetry            # what telemetry sends (release build)
```

With the A4H trial and `erpl_rfc` from a sibling checkout of [erpl](https://github.com/DataZooDE/erpl),
`make e2e`, `make examples_live` and `make check_docs_live` run against SAP. `tinyxml2` comes from vcpkg; set
`VCPKG_ROOT` first. On DuckDB 2.0 the `build/release/duckdb` shell does not link the extension statically: use
`build/release/test/unittest`, or `LOAD` the built `.duckdb_extension` in a shell started with `-unsigned`.

Contributions: tests first, end to end against a real SAP system, no mocks; docs in the same commit. Every SQL
block of the docs runs in CI, and the plugin's version is the newest release in the changelog.

## Feedback

If `erpl_idoc` misreads a file, writes something SAP rejects, or surprises you,
[open an issue](https://github.com/DataZooDE/erpl-idoc/issues), with a (redacted) sample if you can: IDoc layouts
vary by release, segment version and customer extension. Every error the extension raises ends with that link. A
banner says the same once a day in an interactive terminal; `SET datazoo_banner = false` silences it.

## Telemetry

`erpl_idoc` sends pseudonymous usage telemetry: the extension version, the DuckDB version, the platform, a hashed
machine id, and which of its functions run, counted per process. It never sends SQL, paths, IDoc content, field
values or error texts. Turn it off with `DO_NOT_TRACK=1` or `DATAZOO_DISABLE_TELEMETRY=1` in the environment before
DuckDB starts, or with `SET erpl_telemetry_enabled = false` for everything after the load event. Details:
[TELEMETRY.md](TELEMETRY.md).

## License

[Business Source License 1.1](LICENSE). Production use is allowed, except offering erpl_idoc to third parties as a
hosted or embedded service. Each version converts to MPL 2.0 on its change date.
