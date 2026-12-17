# Settings reference

Every setting `erpl_idoc` registers. Set them with `SET name = value` (or `SET GLOBAL`); `RESET name`
restores the default. `SELECT name, value, description FROM duckdb_settings() WHERE name LIKE
'erpl_%' OR name LIKE 'datazoo_%'` shows them in DuckDB. The functions are in
[functions.md](functions.md).

| Setting | Type | Default | Scope |
|---|---|---|---|
| [`erpl_idoc_split_size`](#erpl_idoc_split_size) | VARCHAR | `'32MiB'` | session or global |
| [`erpl_idoc_split_threads`](#erpl_idoc_split_threads) | BIGINT | `8` | session or global |
| [`erpl_idoc_copy_sort_memory`](#erpl_idoc_copy_sort_memory) | VARCHAR | `'256MiB'` | session or global |
| [`erpl_idoc_query_arguments`](#erpl_idoc_query_arguments) | BOOLEAN | `true` | global only |
| [`erpl_idoc_inherit_states`](#erpl_idoc_inherit_states) | VARCHAR | `''` | global only |
| [`erpl_telemetry_enabled`](#erpl_telemetry_enabled) | BOOLEAN | `true` | session or global; acts on the whole process |
| [`erpl_telemetry_key`](#erpl_telemetry_key) | VARCHAR | the erpl project key | session or global; acts on the whole process |
| [`datazoo_banner`](#datazoo_banner) | BOOLEAN | `true` | session or global |

*Session or global*: `SET SESSION` changes it for the connection, `SET` / `SET GLOBAL` for the
database. *Global only*: `SET SESSION` is refused. Every setting follows `lock_configuration`: once
it is `true`, no `SET` or `RESET` changes any of them.

## Volume and memory

### `erpl_idoc_split_size`

VARCHAR, default `'32MiB'`. A flat file of at least twice this size is read by several threads, in
ranges of about this size cut where an IDoc starts, when a scan has fewer files than threads. `'0'`
reads every file with one thread. Takes a size such as `'32MiB'`, `'1GB'` or a number of bytes; any
other value is refused when it is SET.

```sql
SET erpl_idoc_split_size = '64MiB';
```

### `erpl_idoc_split_threads`

BIGINT, default `8`. At most this many threads read the ranges of one split file; `0` uses all of
DuckDB's threads. Every thread of an order-keeping `COPY` or `CREATE TABLE AS` buffers its rows, so
fewer threads use less memory. A negative value is refused when it is SET.

```sql
SET erpl_idoc_split_threads = 4;
```

### `erpl_idoc_copy_sort_memory`

VARCHAR, default `'256MiB'`. The memory a grouped `COPY … (FORMAT sap_idoc, file_column …)` sorts a
group in at a time; a larger group is sorted in runs on disk and merged. Takes a size, like
`erpl_idoc_split_size`.

```sql
SET erpl_idoc_copy_sort_memory = '1GiB';
```

The [pipelines skill's volume table](../../plugins/erpl-idoc/skills/erpl-idoc-pipelines/SKILL.md#volume-and-memory)
and the [bench](../../bench/README.md) have measured numbers.

## Host policy

For a service that runs erpl_idoc for its users; [guide 5](../guides/05-files-and-formats.md#embedding-erpl_idoc-in-a-service)
explains both. They hold for the whole database: set them before handing out connections, then
`SET lock_configuration = true`.

### `erpl_idoc_query_arguments`

BOOLEAN, default `true`, global only. Whether a dictionary or structure argument may be a query in
parentheses, `'(SELECT * FROM my_dict WHERE …)'`. Even when allowed, such a query must parse as
exactly one `SELECT`. `false` refuses every query argument at bind ("is a query, and
erpl_idoc_query_arguments is false"); files, tables and views work as before.

```sql
SET erpl_idoc_query_arguments = false;
```

### `erpl_idoc_inherit_states`

VARCHAR, default `''` (none), global only. A comma-separated list of `ClientContextState` keys.
Dictionary and structure reads and the EDID4 batches of `sap_idoc_sap_records` run on a connection
erpl_idoc opens for itself, with the caller's session settings; the caller's entries under these
keys are shared with that connection, so a guard or an audit registered on the caller's connection
sees those reads as the caller's. Spaces around a key are ignored; a key the caller has no entry
under is skipped without an error. The entries' callbacks run for that connection's queries too,
inside the caller's statement and possibly from several worker threads at once.

```sql
SET erpl_idoc_inherit_states = 'my_guard, my_audit';
```

## Telemetry and banner

### `erpl_telemetry_enabled`

BOOLEAN, default `true`. Anonymous, opt-out usage telemetry: extension and DuckDB version, OS and
architecture, which functions run; never IDoc content, paths, connection details or personal data.
`false` turns it off; the telemetry client is shared by every connection of the process, so the
switch acts on all of them. The load event is sent before any `SET` can run; the environment
variables `DO_NOT_TRACK=1` or `DATAZOO_DISABLE_TELEMETRY=1`, set before DuckDB starts, stop that one
too. [TELEMETRY.md](../../TELEMETRY.md) has the details.

```sql
SET erpl_telemetry_enabled = false;
```

### `erpl_telemetry_key`

VARCHAR, default the erpl project's key. The project key telemetry is sent under; set your own to
receive the events yourself. Like `erpl_telemetry_enabled`, it acts on the whole process.

### `datazoo_banner`

BOOLEAN, default `true`. The feedback banner shown at most once a day, the first time the extension
is loaded in an interactive terminal; it never prints when output is piped, in notebooks or in CI.
`false`, or the environment variable `DATAZOO_NO_BANNER=1`, silences it.

```sql
SET datazoo_banner = false;
```
