# Changelog

Notable changes to `erpl_idoc`. Releases are tagged `vYYYY.MM.DD`, the date the binaries were
cut; the Claude Code plugin (`plugins/erpl-idoc/.claude-plugin/plugin.json`) carries the same
version as the newest release below, and `make check_docs` fails when they differ.
Binaries are published to get.erpl.io; community-extensions builds the same commit.

## [Unreleased]

### Added
- **`secret := 'name'` on every function that calls SAP.** `sap_idoc_dictionary`, `sap_idoc_structure`,
  `sap_idoc_sap_control`, `_status`, `_records`, `sap_idoc_sap_queues`, `sap_idoc_send_records` and
  `sap_idoc_send` pass it to each of their RFC calls, the EDID4 batches `sap_idoc_sap_records` runs on a
  connection of its own included. Without it, or with `''` or NULL, erpl_rfc's default secret is used as
  before. A dictionary and a send can now use the same SAP account when each IDoc type has its own.

### Fixed
- Telemetry obeys `enable_external_access = false`, and a telemetry server that hangs up no longer ends the process
  (SIGPIPE on Linux and macOS). Nothing is sent from CI.

## [2026.12.18] - 2026-12-18

### Added
- **`sap_idoc_decode_fields` keeps every other column of its input.** After its nine columns,
  unchanged in name and order, come the input's other columns in the input's order (`record_index`,
  `filename`, a DOCNUM, a batch id), each field row carrying its record's values. Records of several
  files that all start at `document_key` 1 no longer mix: they stay apart by `filename`. A file, glob
  or LIST passed as `rel` is now read with `filename := true`. The columns it reads (`record_type`,
  `raw_record`) are not repeated, and on a name clash the decoded column wins. A query that combines
  `SELECT *` of it with a nine-column relation (`UNION`, `EXCEPT`) now needs
  `EXCLUDE (record_index)` or an explicit column list.
- **`sap_idoc_encode_segment` and `_error` take the segment name from a column, and `values` as a MAP.**
  With `segnam` from a column, each row is encoded by its own segment's definition (the dictionary is
  read once, with all its segments); a constant name keeps the bind-once fast path. An unknown or NULL
  segment is an error of that row, and `_error` reports it as that row's reason. `values` may be a
  `MAP(VARCHAR, …)` of field name to value, so a fields relation encodes back with
  `map(list(field_name), list(value))` per segment. `dict` must still be a constant.

### Fixed
- **A records argument that is a query is read as a query, even with a `/` in it.**
  `sap_idoc_decode_fields`, `sap_idoc_validate` and `sap_idoc_send_records` took
  `'(SELECT * FROM sap_idoc_read_raw(''dir/x.idoc''))'`, a division or a `'a/b'` string for a file
  path ("no files match the pattern"). The rule is now: text that starts with `(` or ends with `)`
  (blanks around it ignored) is a query; otherwise a file by its extension, glob or directory;
  otherwise a table or view name. A file path that starts with `(` or ends with `)` is given as a
  one-element LIST (`['(2026)/x.idoc']`).

## [2026.12.17] - 2026-12-17

### Fixed
- **Telemetry reports the real version, and `DO_NOT_TRACK` is honoured.** The load event and every
  other event carried a hard-coded `2026.07.02` (and `0.1.0`); they now carry the release as
  `duckdb_extensions()` shows it, as does the feedback banner. `DO_NOT_TRACK=1` now turns telemetry
  off like `DATAZOO_DISABLE_TELEMETRY=1`, and either one, set before DuckDB starts, also stops the
  load event. `ERPL_IDOC_TELEMETRY_HOST` points telemetry at your own PostHog host.
- **Segment definitions in `SEGNAM` read as their segment type (#95).** SAP's file port writes a
  segment's definition into a data record's `SEGNAM` (`Z2MARAM000`, `E2EDK01005`); EDID4 and
  IDoc-XML carry its type (`Z1MARAM`, `E1EDK01`). The dictionary-driven functions reported every
  such record as an unknown segment. `sap_idoc_read_fields`, `sap_idoc_read_segment`,
  `sap_idoc_decode`, `sap_idoc_decode_fields`, `sap_idoc_validate` and `sap_idoc_to_xml` now
  resolve a definition to its type (through the dictionary's `segdef` column, else SAP's naming
  rule) and report the type. `sap_idoc_read` and `sap_idoc_read_raw` still show `SEGNAM` as written.
- **A dictionary or structure argument written as a query runs as exactly one `SELECT` (#96).**
  Before, an argument such as `'(SELECT * FROM d); CREATE TABLE t AS …'` ran every statement in it.
  A `;`, an unbalanced `)` or a statement other than `SELECT` is now refused at bind
  ("is not one query"), and nothing runs.

### New
- **`sap_idoc_sap_queues(queue)` (#95)** reports qRFC inbound queues: whether SAP has registered
  them (SMQR), how many units wait in them (SMQ2), their state and error, and a hint when SAP will
  not run them. A qRFC unit sent into an unregistered queue waits there and no IDoc is created; check
  the queue before a send.
- **`erpl_idoc_query_arguments` (#96)**, BOOLEAN, default `true`. Set to `false`, every dictionary or
  structure argument written as a query is refused; files, tables and views are unaffected. For a
  host that passes arguments its users typed.
- **`erpl_idoc_inherit_states` (#96)**, VARCHAR, default empty. A comma-separated list of
  `ClientContextState` keys. The connections erpl_idoc opens for itself (dictionary and structure
  reads, the EDID4 batches of `sap_idoc_sap_records`) share the caller's entries under these keys, so
  a host that judges calls by them (a guard, an audit) sees those reads as the caller's. A key the
  caller has no entry under is skipped.
- Both new settings hold for the whole database: `SET SESSION` is refused, and `lock_configuration`
  freezes them.

### Changed
- Every connection erpl_idoc opens for itself now carries the caller's session settings; before,
  only the EDID4 batches of `sap_idoc_sap_records` did (#96).

### Docs
- A function reference (`docs/reference/functions.md`) and a settings reference
  (`docs/reference/settings.md`); `make check_docs` fails when either misses a registered function or
  setting, or names one that does not exist. The README's function tables link into it.
- The README is task by task, each with SQL and the result it gives, under an erpl-style header; the
  function tables moved to the reference, the round-trip guarantees to guide 5, the upgrade notes
  here.
- `make test_telemetry` (and CI) records what telemetry sends on a loopback host: the real version,
  no SQL, paths or IDoc content, nothing at all under either opt-out.

## [2026.12.15] - 2026-12-15

### Fixed
- `sap_idoc_encode_segment_error` returns an unknown field or segment as the reason, instead of
  raising the error (#94).

### Docs
- `COPY … (FORMAT sap_idoc)` does not create a missing parent directory, as DuckDB's own `COPY`
  does not (#94).
- Plugin version 2026.12.15.

## [2026.12.10] - 2026-12-10

A patch release on top of v2026.12.09, from its correctness, design and usability reviews (#91).

### New
- **Claude Code plugin** (#93): seven skills, one per task (setup, reading files, building outbound
  IDocs, validating and repairing, sending and monitoring, formats and code pages, pipelines), and
  the commands `/erpl-idoc:inspect`, `/erpl-idoc:validate` and `/erpl-idoc:status`. CI runs every SQL
  example in them.

### Fixed
- A record of a Unicode SAP's file port (1,063 characters, up to about 4 KB in UTF-8) is read whole.
  It could fail with "terminated IDoc record exceeds maximum length without a terminator"; with
  `lenient := true` the rest of the file was dropped silently.
- A NULL bound in `sap_idoc_sap_filter` no longer widens the filter to every IDoc in SAP; it counts
  as not given.

### Improved
- `erpl_idoc_split_size`, `erpl_idoc_copy_sort_memory` and `erpl_idoc_split_threads` reject a bad
  value when they are SET.
- A code-page error while reading many files names the file and the record.
- A grouped COPY that refuses a non-empty directory says so when its `OVERWRITE*` options could not
  be read, as in a prepared statement.
- Docs: control records by field name, file vs. table arguments, the *Upgrading from v2026.11.x*
  section, validating IDoc-XML, `'(SELECT …)'` dictionary arguments; CI runs every SQL block in the
  README, guides and examples.

## [2026.12.09] - 2026-12-09

erpl_idoc builds, validates and sends IDocs, not just reads them, in bounded memory at volume
(1M IDocs, 500,000 files, or a 3 GB file). See the README's *Upgrading from v2026.11.x*.

### New
- Build IDocs in SQL: `sap_idoc_encode_segment` (#38; a BOOLEAN goes into a CHAR(1) flag as `X` or
  blank, #69), `sap_idoc_encode_segment_error` (#69), `sap_idoc_number` derives `segnum`, `psgnum` and
  `hlevel` from the segment tree (#37); the dictionary carries structure, mandatory flags and
  decimals (#36).
- `sap_idoc_validate` checks structure, envelope and field values against SAP's definition
  (#40, #58, #64, #67).
- With erpl_rfc: `sap_idoc_sap_control`, `sap_idoc_sap_status` and `sap_idoc_sap_records` read EDIDC,
  EDIDS and EDID4 with one filter (#41); `sap_idoc_send_records` and `sap_idoc_send` send IDocs exactly
  once as tRFC, qRFC or bgRFC units (#42).
- `sap_idoc_decode_fields` and the scalar decoders decode records held in a table (#39).
- `COPY … (FORMAT sap_idoc, file_column …, record_order …)` writes one file per group, sorting in
  bounded memory; `OVERWRITE`, `OVERWRITE_OR_IGNORE` and `APPEND` as for Parquet; a failed COPY
  publishes nothing. `WRITE_EMPTY_FILE false` writes no file for zero records (#69).
- A large file is read by several threads in file order (`erpl_idoc_split_size`,
  `erpl_idoc_split_threads`); IDoc-XML is read one IDoc at a time.

### Changed
- `sap_idoc_encode_control` takes a STRUCT, or a LIST of all 36 fields; a shorter list is an error.
- `sap_idoc_sap_records` returns a control record per IDoc besides the data records.
- The encoders refuse what they used to cut or round (too long, too many decimals, a date outside
  0001-9999, a control character).
- The readers keep file and record order.

## [2026.11.24] - 2026-11-24

Same extension code as v2026.11.23.
- Build: drop the openssl 3.5.0 pin (#35, fixes #23).

## [2026.11.23] - 2026-11-23

Same extension code as v2026.11.22.
- Build: stamp the release tag on DuckDB v1.5.6 binaries, which carried the short commit SHA (#34).

## [2026.11.22] - 2026-11-22

- Builds on DuckDB v2.0.1 and v1.5.6 from one source tree (#33); the 2.0 line gets smoke tests and a
  get.erpl.io deploy.
- DuckDB 1.4.x LTS is no longer supported (#31).
- The compat headers compile with stray DuckDB headers on the include path (#32).

## [2026.10.22] - 2026-10-22

- **DuckDB 2.0:** one source tree builds on v2.0.0, v1.5.6 and v1.4.5 LTS (#27, #30).
- `sap_idoc_read_segment` gets opt-in typed columns, `typed := true` (#19).
- The `encoding` option is validated; `cp1252` is added; invalid UTF-8 is rejected (#20).
- IDoc-XML: a dictionary without a segment fails loudly (#18); several IDocs convert into one
  well-formed document (#22); stray root children are rejected, namespaced names render as SAP
  renders them (#26).
- `COPY (FORMAT sap_idoc)` publishes by rename, so a failed COPY leaves no file.
- DuckDB bumped to v1.5.6 (#14). Docs: overclaims corrected and limits documented (#21); recipe for
  building an IDoc file from EDIDC/EDID4 (#25).

## [2026.09.26] - 2026-09-26

- Function descriptions and examples are registered with every function, so `duckdb_functions()`
  shows them.
- CI: the shipped artifact is smoke-tested on every platform (#9, #10).

## [2026.08.07] - 2026-08-07

- A feedback banner, shown once a day on the first load in an interactive terminal; silent when
  stderr is not a terminal, in CI and in notebooks. `SET datazoo_banner = false` or
  `DATAZOO_NO_BANNER=1` turns it off. Errors end with a link to the issue tracker (#7).
- Per-platform smoke tests load the built artifact in a stock DuckDB CLI (#8).

## [2026.07.24] - 2026-07-24

- DuckDB v1.5.5 on the stable line; the v1.4.5 LTS build stays (#6).

## [2026.07.17.1] - 2026-07-17

- Telemetry: captured errors are accepted by error tracking (#5). `v2026.07.17` is the same commit.

## [2026.07.13] - 2026-07-13

- `sap_idoc_read_fields` decodes every field of every record in one call.
- Globs, lists of paths and a `filename` column on all flat readers; reads stream in constant
  memory and run in parallel per file.
- `COPY (FORMAT sap_idoc)` finalizes idempotently.
- Telemetry schema 2: only enumerated and numeric properties leave the machine; opt-out unchanged
  (#4).

## [2026.07.02] - 2026-07-02

First release.
- Read IDoc files as tables: `sap_idoc_read`, `sap_idoc_read_control`, `sap_idoc_read_raw`.
- Typed segment decoding with a segment dictionary: `sap_idoc_read_segment`.
- Write IDocs with `COPY … (FORMAT sap_idoc)`, recomputing `SEGNUM`/`PSGNUM`/`HLEVEL` in typed mode.
- Flat ⇄ IDoc-XML: `sap_idoc_to_xml`, `sap_idoc_read_xml`, `sap_idoc_xml_to_records`.
- Dictionary tooling: `sap_idoc_dict_offsets`, `_validate`, `_from_fields`, and the
  `sap_idoc_dictionary` macro (live, through erpl_rfc).
- Anonymous, opt-out telemetry (`SET erpl_telemetry_enabled = false`).
