# erpl_idoc Telemetry

`erpl_idoc` collects **anonymous, privacy-preserving usage telemetry** so we can
see which capabilities are used, on which platforms, and where they fail — and
prioritise accordingly. It is **on by default** and **trivial to turn off**.

Telemetry is emitted through the shared
[`DataZooDE/posthog-telemetry`](https://github.com/DataZooDE/posthog-telemetry)
library and follows the cross-product **`telemetry_schema: 2`** envelope.
Ingestion is the EU PostHog cloud.

## How to turn it off

Set one of these environment variables before DuckDB starts; then **nothing leaves the
machine**, not even the load event:

```bash
export DO_NOT_TRACK=1                  # the cross-tool convention
export DATAZOO_DISABLE_TELEMETRY=1     # the DataZoo one; both take 1|true|yes
```

With `enable_external_access = false` the extension sends no telemetry either, whether the setting was made when the
database was opened or later.

Nothing is sent when a CI environment is detected, unless `DATAZOO_TELEMETRY_IN_CI=1` is set.

Or switch it off from SQL:

```sql
SET erpl_telemetry_enabled = false;
```

The `SET` stops everything after it. The `extension_loaded` event is queued when the extension
loads, before any `SET` can run, so only the environment variables prevent that one. The telemetry
client is one per process and shared by every DuckDB connection and database in it:
`SET erpl_telemetry_enabled = false` switches it off for all of them, whether it is set with `SET`,
`SET GLOBAL` or `SET SESSION`, and `SET erpl_telemetry_key` likewise changes the key for the whole
process.

To receive the events yourself, set `erpl_telemetry_key` to your own PostHog project key, and
`ERPL_IDOC_TELEMETRY_HOST` (environment) to your PostHog host.

`scripts/test_telemetry.sh` (`make test_telemetry`, and in CI) points the extension at a loopback
recorder and checks what is sent: the real version and no content without an opt-out, nothing at
all with either environment variable.

## The guarantee: bounded, enumerated, non-PII

Every property we send is **either** a constant drawn from a small,
code-controlled enumeration **or** a pure number (durations, counts). The
library additionally clamps every outgoing string to 512 bytes as a backstop.

We **never** send: IDoc file paths or names, IDoc contents, control-record or
segment field values, message/basic types, dictionary contents, segment or
field names, SQL text, row/result data, or any error messages. The only
free-form identifier we emit is the DuckDB **function name** of an `erpl_idoc`
function (a fixed, code-defined string such as `sap_idoc_read`), never any
argument passed to it.

The instrumentation is a single call at each function's **bind** site (not on
any per-row scan path), so a large multi-file read produces O(1) telemetry, not
a firehose.

## What is collected

### Envelope (attached to every event)

`product` (`erpl_idoc`), `product_version` (the release, as `duckdb_extensions()` shows it),
`product_edition` (`oss`),
`telemetry_schema` (`2`), `duckdb_version`, `os`, `arch`, `platform`, `is_ci`,
`is_container`, a per-process `$session_id`, and — once associated — the
`deployment` group. `distinct_id` is the SHA-256 of a machine id: a **stable,
pseudonymous** identifier, not tied to any personal data.

### Events

| Event | When | Properties (beyond the envelope) |
|---|---|---|
| `extension_loaded` | the `erpl_idoc` extension loads | — |
| `function_executed` | an instrumented `erpl_idoc` function is bound — **aggregated** per function per process (not per row) | `function_name`, `call_count`, `duration_ms_p50` |

This repository emits **no** `feature_used` and **no** `$exception` events — it
associates only the `deployment` group and records the two events above.
`erpl_idoc` is offline core; live-SAP feature/error instrumentation lives in
`erpl_rfc`.

### Instrumented functions (`function_name` values)

`sap_idoc_read`, `sap_idoc_read_control`, `sap_idoc_read_raw`,
`sap_idoc_read_segment`, `sap_idoc_read_fields`, `sap_idoc_read_xml`,
`sap_idoc_decode`, `sap_idoc_decode_fields`, `sap_idoc_validate`,
`sap_idoc_to_xml`, `sap_idoc_xml_to_records`, `sap_idoc_dict_offsets`,
`sap_idoc_dict_validate`. The other functions record nothing.

## Enterprise / account analytics

OSS `erpl_idoc` associates only the `deployment` group. Enterprise builds with a
license key would additionally associate an `account` group keyed on
`sha256(license_id)` (the raw key is hashed, never sent). OSS `erpl_idoc` has no
license key, so this is not active here.

## Function-call aggregation

DuckDB function calls are recorded via `RecordFunctionCall(function_name)`, which
aggregates in-process into a single `function_executed` event per function per
process (carrying `call_count` and `duration_ms_p50`). This is never done on a
per-row path, so a million-row read produces O(1) telemetry rows, not a
firehose.
