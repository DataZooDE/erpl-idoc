---
name: erpl-idoc-pipelines
description: >
  Running IDoc processing as a repeatable job: a scheduled inbound folder job (new files found with glob() and
  a load log keyed by file name, sap_idoc_read_control to route by idoctyp, sap_idoc_validate per type,
  sap_idoc_read / sap_idoc_read_segment to land clean files, findings kept, everything committed in one
  transaction so a re-run is idempotent), the outbound send job with its state in a database file
  (duckdb -bail job.duckdb < job.sql, sap_idoc_send_records, sap_idoc_sap_control watermark), scheduling, and
  volume and memory (erpl_idoc_split_size, erpl_idoc_split_threads, erpl_idoc_copy_sort_memory, bench numbers),
  and embedding erpl_idoc in a service (erpl_idoc_query_arguments, erpl_idoc_inherit_states, lock_configuration).
  Use when someone wants to "process the inbox folder every night", "load partner IDocs into tables",
  "not load the same file twice", "quarantine bad IDocs", asks how many IDocs DuckDB can handle, how to
  operationalise an erpl_idoc query, or how to run erpl_idoc behind an API or gateway for other users. For one-off reading use erpl-idoc-read-files, for the send and monitor
  details erpl-idoc-send-and-monitor.
user-invocable: false
---

# erpl-idoc — IDoc Jobs Cheat Sheet

A query reads IDocs once; a job does it every night without loading a file twice, without landing a broken
IDoc, and with a log that says what happened to every file. The pattern: find the new files, read their
control records, validate per IDoc type, land the clean ones and log every file, all in one transaction.

## Critical gotchas

1. **The job's database file is the main database**: `duckdb -bail inbound.duckdb < inbound_job.sql`. The load
   log, the landed tables and the findings must survive the process. Never run a job on `:memory:`.
2. **Always `-bail`.** Without it the CLI continues after an error and can still reach `COMMIT` with half a
   run. With it, nothing of the failed run is committed and the next run sees the same files as new.
3. **Idempotent by file name**, through the load log: a file in `load_log` is never read again. A partner that
   resends a corrected file under the same name is therefore skipped: either require new names, or key the log
   by `(filename, size, last_modified)` from `read_blob('drop/*.idoc')` (selecting those columns only does not
   read the content).
4. **An empty file list is NULL, and a NULL path is an error** (`Cannot open file "NULL"`). Wrap every list in
   `coalesce(list(…), [])`: an empty list reads zero rows.
5. **Reader arguments must be constants.** Pass file lists through `SET VARIABLE` and `getvariable()`.
   `sap_idoc_validate` takes one dictionary and one segment tree, so validate once per IDoc type you land.
6. **A file that cannot be read stops the whole run** (truncated, misaligned, wrong code page): readers raise
   errors, they do not report findings. With `-bail` nothing is committed; move the file aside, then rerun.
   erpl-idoc-validate-and-repair covers damaged files; erpl-idoc-formats-and-code-pages the `encoding`.
7. **`document_key` restarts in every file.** Keep `filename` on every landed row and join on
   `(filename, document_key)`.
8. **Decide per file, not per IDoc**, unless the partner agrees otherwise: a file with one bad IDoc is rejected
   whole, so it can be corrected and resent as a unit.

## The inbound folder job (offline)

A partner drops IDoc files into a folder. Here the folder `partner_drop/` is filled from the sample files (nine
IDoc types, one file each):

```sql
COPY (SELECT regexp_extract(filename, '[^/]+$') AS file, raw_record
      FROM sap_idoc_read_raw('inbox/*.idoc', filename := true))
  TO 'partner_drop' (FORMAT sap_idoc, file_column 'file');
```

The job, `inbound_job.sql`. The types it lands, with their dictionary and segment tree, are a table; a file of
any other type is logged as `no_dictionary` and left alone.

```sql
CREATE TABLE IF NOT EXISTS idoc_types (idoctyp VARCHAR PRIMARY KEY, dict VARCHAR, structure VARCHAR);
INSERT OR IGNORE INTO idoc_types VALUES
  ('FLIGHTBOOKING_CREATEFROMDAT01', 'flight.dict.csv', 'flight.structure.csv'),
  ('WPUBON01', 'pos.dict.csv', 'pos.structure.csv');
CREATE TABLE IF NOT EXISTS load_log (filename VARCHAR PRIMARY KEY, idoctyp VARCHAR, idocs BIGINT,
  errors BIGINT, status VARCHAR, run_at TIMESTAMP);
CREATE TABLE IF NOT EXISTS idoc_control (filename VARCHAR, document_key BIGINT, idoctyp VARCHAR, mestyp VARCHAR,
  sndprn VARCHAR, rcvprn VARCHAR, docnum VARCHAR, arckey VARCHAR, credat VARCHAR);
CREATE TABLE IF NOT EXISTS idoc_segments (filename VARCHAR, document_key BIGINT, docnum VARCHAR, segnum VARCHAR,
  segnam VARCHAR, psgnum VARCHAR, hlevel VARCHAR, sdata VARCHAR);
CREATE TABLE IF NOT EXISTS idoc_findings (filename VARCHAR, document_key BIGINT, segnum INTEGER, segnam VARCHAR,
  field_name VARCHAR, rule VARCHAR, severity VARCHAR, message VARCHAR);

-- 1. the new files and their control records
SET VARIABLE new_files = (SELECT coalesce(list(file ORDER BY file), []) FROM glob('partner_drop/*.idoc')
                          WHERE file NOT IN (SELECT filename FROM load_log));
CREATE OR REPLACE TEMP TABLE new_control AS
SELECT * FROM sap_idoc_read_control(getvariable('new_files'), filename := true);

-- 2. validate, one statement per type that is landed
CREATE OR REPLACE TEMP TABLE new_findings AS FROM idoc_findings WHERE false;
SET VARIABLE files = (SELECT coalesce(list(DISTINCT filename), []) FROM new_control
                      WHERE idoctyp = 'FLIGHTBOOKING_CREATEFROMDAT01');
INSERT INTO new_findings
SELECT * FROM sap_idoc_validate(getvariable('files'), 'flight.structure.csv', 'flight.dict.csv');
SET VARIABLE files = (SELECT coalesce(list(DISTINCT filename), []) FROM new_control WHERE idoctyp = 'WPUBON01');
INSERT INTO new_findings
SELECT * FROM sap_idoc_validate(getvariable('files'), 'pos.structure.csv', 'pos.dict.csv');

-- 3. a verdict per file
CREATE OR REPLACE TEMP TABLE verdict AS
SELECT c.filename, string_agg(DISTINCT c.idoctyp, ',') AS idoctyp, count(*) AS idocs,
       coalesce(any_value(e.errors), 0) AS errors,
       CASE WHEN bool_or(t.idoctyp IS NULL) THEN 'no_dictionary'
            WHEN coalesce(any_value(e.errors), 0) > 0 THEN 'rejected' ELSE 'loaded' END AS status
FROM new_control c
LEFT JOIN idoc_types t USING (idoctyp)
LEFT JOIN (SELECT filename, count(*) AS errors FROM new_findings WHERE severity = 'error' GROUP BY ALL) e
  USING (filename)
GROUP BY c.filename;
SET VARIABLE good = (SELECT coalesce(list(filename), []) FROM verdict WHERE status = 'loaded');

-- 4. land the clean files and log every file, in one transaction
BEGIN;
INSERT INTO idoc_control
SELECT filename, document_key, idoctyp, mestyp, sndprn, rcvprn, docnum, arckey, credat
FROM new_control WHERE filename IN (SELECT filename FROM verdict WHERE status = 'loaded');
INSERT INTO idoc_segments
SELECT filename, document_key, docnum, segnum, segnam, psgnum, hlevel, sdata
FROM sap_idoc_read(getvariable('good'), filename := true);
INSERT INTO idoc_findings SELECT * FROM new_findings;
INSERT INTO load_log SELECT filename, idoctyp, idocs, errors, status, now() FROM verdict;
COMMIT;

SELECT regexp_extract(filename, '[^/]+$') AS file, idoctyp, idocs, errors, status FROM load_log ORDER BY file;
```

On the sample folder the POS file is `loaded`, the flight booking `rejected` (its placeholder data fails
`dats_invalid`, `numc_invalid`, `data_outside_fields`; the reasons are in `idoc_findings`), and the seven types
without an entry in `idoc_types` are `no_dictionary`. Land typed business columns the same way, with
`sap_idoc_read_segment(getvariable('good'), '<segment>', '<dict>', typed := true, filename := true)` into a table
of its own.

A re-run finds nothing new; the next file the partner drops is the only one the next run reads:

```sql
SELECT CASE WHEN (SELECT count(*) FROM glob('partner_drop/*.idoc')
                  WHERE file NOT IN (SELECT filename FROM load_log)) = 0
            THEN 'nothing new' ELSE error('a logged file would be read again') END AS rerun;

COPY (SELECT 'booking_0001.idoc' AS file, raw_record FROM sap_idoc_read_raw('flight.idoc'))
  TO 'partner_drop' (FORMAT sap_idoc, file_column 'file', APPEND);

SELECT list(file) AS next_run_reads FROM glob('partner_drop/*.idoc')
WHERE file NOT IN (SELECT filename FROM load_log);
```

Running the job file three times (first run, re-run, after the new file) gives ten log rows, segments for two
files (the POS file and `booking_0001.idoc`, which validates clean), and the flight file's three findings once.

## Scheduling

```text
# crontab: every 15 minutes; the job's database is the main database, -bail stops at the first error
*/15 * * * *  cd /srv/idoc && duckdb -bail inbound.duckdb < inbound_job.sql >> inbound.log 2>&1
```

Script via stdin, never several statements in one `duckdb -c` string. Start the script with `LOAD erpl_idoc;`
(after `INSTALL erpl_idoc FROM community;` once on the host). DuckDB lets one process write a database file, so
a second instance fails with `Could not set lock on file`; keep runs from overlapping (`flock` around the
command, or a systemd timer, which does not start a run while the last one is active).

## Volume and memory

Measured on a release build, 32 cores, `threads=16` (bench/README.md, 2026-12-09):

| Workload | Time, peak memory |
|---|---|
| Inventory of 500,000 files, ~1M IDocs (control records per type) | 2.9-4.2 s, 0.8 GB |
| Validate the same 500,000 files | 5.5 s, 302 MB |
| Validate 1,500 files with ~3.6M records | 2.1 s, 313 MB |
| Read one 744 MB line-framed UTF-8 file, 1M IDocs | 0.33 s |
| The same into typed Parquet | 0.82 s, 0.5 GB |
| Round trip of that file through `COPY (FORMAT sap_idoc)` | 7.2 s, 95 MB |
| IDoc-XML of 767 MB, read | 25.6 s, 135 MB |
| Build 1,500 WPUBON01 files from 1.5M receipt lines | 33.9 s, 4.6 GB (DuckDB storing 3.6M 1 KB rows; fewer threads lower it) |

- Validation of files streams one IDoc at a time; a **table** of records is grouped per IDoc first and holds
  the records once more.
- A large file is split across up to `erpl_idoc_split_threads` threads (8) in ranges of
  `erpl_idoc_split_size` (`'32MiB'`). Each thread of an order-keeping `COPY` or `CREATE TABLE AS` buffers its
  rows: fewer threads, less memory.
- A grouped `COPY … (FORMAT sap_idoc, file_column …)` sorts in `erpl_idoc_copy_sort_memory` (`'256MiB'`) at a
  time and spills larger groups to disk. Add `WRITE_EMPTY_FILE false` so a run with nothing to send writes
  nothing.
- Debug builds are 50-100x slower; measure on a release build.

## Embedding erpl_idoc in a service

A host that runs erpl_idoc for its users (an API, a gateway) sets two global settings before it hands out
connections, then locks the configuration:

```sql
SET erpl_idoc_query_arguments = false;               -- refuse '(SELECT …)' dictionary/structure arguments
SET erpl_idoc_inherit_states = 'my_guard, my_audit'; -- ClientContextState keys the host registers
SET lock_configuration = true;                       -- no SET or RESET changes them after this
```

- **`erpl_idoc_query_arguments`** (BOOLEAN, default `true`): a query argument must always be exactly one
  `SELECT` (a `;` or a second statement is refused before anything runs); `false` refuses query arguments
  altogether. Files, tables and views still work. Set it when users type the arguments.
- **`erpl_idoc_inherit_states`** (comma list, default empty): dictionary and structure reads and the EDID4
  batches of `sap_idoc_sap_records` run on a connection erpl_idoc opens for itself, with the caller's session
  settings. The caller's `ClientContextState` entries under these keys are shared with it, so a guard or an
  audit sees those reads as the caller's. A key the caller has no entry under is skipped, without an error.
- The shared entries' callbacks run for that connection's queries too, inside the caller's statement: after the
  caller's `QueryBegin`, per child query `TransactionBegin`, `QueryBegin`, `TransactionCommit` (or
  `TransactionRollback`), `QueryEnd` (this order on DuckDB 1.x), all before the caller's `QueryEnd`; one to
  three queries per dictionary read, one per EDID4 batch, from worker threads, possibly at the same time.
- Both hold for the whole database: `SET SESSION` is refused, and `lock_configuration` freezes them.

Guide 5 of the repository (`docs/guides/05-files-and-formats.md`) has the details.

## The send job (live)

The outbound counterpart keeps its state (unit IDs, watermark) in its own database file and is run the same
way: `duckdb -bail idoc_job.duckdb < send_job.sql`. The unit IDs are stored before the send, so rerunning the
whole script after a crash resends under the same IDs. erpl-idoc-send-and-monitor explains each step.

```sql
CREATE TABLE IF NOT EXISTS outbound AS
SELECT r.*, i.tid
FROM sap_idoc_read_raw('flight.idoc') r
JOIN (SELECT document_key, upper(replace(gen_random_uuid()::VARCHAR, '-', '')) AS tid
      FROM (SELECT DISTINCT document_key FROM sap_idoc_read_raw('flight.idoc'))) i USING (document_key);
CREATE TABLE IF NOT EXISTS watermark AS
SELECT coalesce(max(upddat + updtim), TIMESTAMP '2000-01-01') AS since
FROM sap_idoc_sap_control(sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT'));

CREATE OR REPLACE TABLE sent AS
SELECT * FROM sap_idoc_send_records('outbound', unit := 'bgrfc', confirm := false);
CREATE OR REPLACE TABLE confirmed AS
SELECT * FROM sap_rfc_unit_confirm((SELECT tid, unit_type, queue FROM sent));
```

A later run of a monitor script reads `sap_idoc_sap_control` from the watermark and moves it on
(erpl-idoc-send-and-monitor). The job needs erpl's extension and a secret: erpl's `erpl-setup` and
`erpl-deploy` skills (`/plugin marketplace add DataZooDE/erpl` → `/plugin install erpl@erpl`).

## When a run fails

| Failure | Do |
|---|---|
| `Cannot open file "NULL"` | an empty list without `coalesce(…, [])` (gotcha 4) |
| A reader error naming a file and byte (truncated, misaligned) | move the file aside, rerun; repair per erpl-idoc-validate-and-repair |
| `IDoc text is not valid UTF-8` | the partner writes a single-byte code page: pass `encoding` for that partner |
| `Could not set lock on file "inbound.duckdb"` | the previous run is still active | let runs not overlap (see Scheduling) |
| `Constraint Error` (duplicate key) on `load_log` | a file was logged outside the job | remove the stray row, rerun |
| A file was resent under the same name and skipped | key the log by size and modification time (gotcha 3), or remove its log row deliberately |
| Crash during the send | rerun the script: the stored IDs make the resend safe; confirm only at the end |

## Next steps with other DataZoo plugins

Each plugin is installed separately: `/plugin marketplace add DataZooDE/<repo>` → `/plugin install <repo>@<repo>`.

| Goal | Skill | Repo |
|---|---|---|
| Read the SAP master data the IDocs refer to | `erpl-rfc-tables` | erpl |
| Check completeness, freshness, null rates of the landed tables | `anofox-tabular-data-quality`, `anofox-tabular-profiling` | anofox-tabular |
| Validate master data (VAT, IBAN, addresses), find PII | `anofox-tabular-master-data`, `anofox-tabular-pii` | anofox-tabular |
| Serve the landed tables as REST or MCP endpoints | `flapi-rest`, `flapi-mcp` | flapi |
| Forecast demand or sales from POS receipts | `anofox-forecast-data-prep`, `anofox-forecast-models` | anofox-forecast |

Hand them the landed tables, not the IDoc files.

## Related

erpl-idoc-read-files, erpl-idoc-validate-and-repair, erpl-idoc-send-and-monitor, erpl-idoc-build-outbound,
erpl-idoc-formats-and-code-pages, erpl-idoc-setup.
