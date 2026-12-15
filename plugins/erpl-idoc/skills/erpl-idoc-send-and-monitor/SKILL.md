---
name: erpl-idoc-send-and-monitor
description: >
  Sending IDocs into SAP exactly once and following them there: sap_idoc_send_records(table, unit := 'trfc' |
  'qrfc' | 'bgrfc', queue, confirm) and sap_idoc_send(path) to IDOC_INBOUND_ASYNCHRONOUS, unit IDs (tid) stored
  before sending and confirmed with sap_rfc_unit_confirm, resending after a crash; monitoring with
  sap_idoc_sap_filter(mestyp, since, exclusive, docnum_from, docnum_to) and sap_idoc_sap_control (EDIDC),
  sap_idoc_sap_status (EDIDS, SAP's messages) and sap_idoc_sap_records (EDID4, batch_size), qRFC queues with
  sap_idoc_sap_queues (SMQR registration, units stuck in SMQ2), an incremental watermark, finding your IDocs by
  ARCKEY, and what the status codes mean. Use when someone wants to push IDocs into SAP, asks "did SAP post
  them?", "why is my IDoc in status 51?", "was it posted twice?", "sent by qRFC but no IDoc arrived", sees "has 2 control
  records, it needs exactly one", "give mestyp, since or a docnum range", or "Table Function with name
  sap_rfc_invoke_units does not exist". For building the file use erpl-idoc-build-outbound, for checking it
  erpl-idoc-validate-and-repair, for a scheduled job erpl-idoc-pipelines.
user-invocable: false
---

# erpl-idoc — Sending and Monitoring Cheat Sheet

Sending and monitoring are the two live halves of an integration job: `sap_idoc_send_records` delivers each IDoc
to SAP's `IDOC_INBOUND_ASYNCHRONOUS` as one transactional unit, and the readers `sap_idoc_sap_control`, `sap_idoc_sap_status` and `sap_idoc_sap_records` report what SAP
made of it. Both go through the `erpl_rfc` extension and a `sap_rfc` secret; everything before the send (build,
validate) is offline.

## Critical gotchas

1. **This needs `erpl_rfc` and a secret.** `INSTALL erpl FROM 'https://get.erpl.io'; LOAD erpl;` then `LOAD
   erpl_idoc;` and `CREATE SECRET … (TYPE sap_rfc, …)`. Without it the first call fails with `Table Function with
   name sap_rfc_invoke_units does not exist` (send) or `… sap_read_table does not exist` (monitor). For the
   secret and logon errors use erpl's `erpl-setup` skill (`/plugin marketplace add DataZooDE/erpl` →
   `/plugin install erpl@erpl`).
2. **SAP accepts an inbound IDoc only from a sender it knows.** The control record's `SNDPRN` must be a logical
   system (BD54), with an inbound partner profile (WE20) for that partner and message type, a process code
   (`BAPI` for a BAPI-based message type) and *trigger immediately*. Ports and partners in the control record
   must match the profile. This is Basis work, not SQL.
3. **Validate before you send.** `sap_idoc_validate` catches structure and value errors offline; SAP would
   report them one IDoc at a time as a failed status. See erpl-idoc-validate-and-repair.
4. **Store the unit ID before the unit is sent.** SAP runs a unit once and recognises a resend under the same
   ID until the sender confirms it. A job that dies after SAP accepted a unit but before the ID was saved would
   resend under a new ID, and SAP would post twice. So: generate the IDs (`tid`, 32 hex characters for bgRFC),
   persist them with the records, send with `confirm := false`, confirm with `sap_rfc_unit_confirm` when the run
   is through. **A confirmed ID is forgotten**: never resend with it. The unit semantics (tRFC, qRFC queues in
   SMQR, bgRFC, unit states) are erpl's `erpl-rfc-functions` skill.
5. **`sap_idoc_send(path)` confirms at once and issues its own IDs** (defaults `unit := 'trfc'`,
   `confirm := true`). Fine for a sender that tolerates the crash window, not for exactly-once.
6. **Exactly one control record per `document_key`.** `sap_idoc_send_records` groups records by `document_key`,
   and the readers restart it in every file: a glob or list of files fails with `document 1 has 2 control
   records, it needs exactly one`. Renumber across files first (recipe below), or send file by file.
7. **`DOCNUM` is empty when you send; SAP numbers the IDoc on arrival.** `ARCKEY` in the control record is how
   you find your IDoc in EDIDC: set it to the business key when you build (erpl-idoc-build-outbound).
8. **The monitor's filter must be a constant.** Pass a watermark through `SET VARIABLE since = (SELECT …)` and
   `since := getvariable('since')`. `sap_idoc_sap_filter()` with no `mestyp`, `since` or docnum range is an
   error. `docnum_from`/`docnum_to` are zero-padded to 16 digits for you.
9. **Read inclusively and upsert by `docnum`; keep the watermark when nothing arrived.** EDIDC times have
   second precision, and `max()` over no rows is NULL, which would mean "no bound". `upddat`/`updtim` are in the
   SAP system's time zone; keep the watermark in that time zone.
10. **EDIDS is the whole history.** The current reason is the entry with the highest `countr`
    (`arg_max(message, countr::INTEGER)`). A docnum range alone also covers other interfaces' IDocs numbered in
    between: name the `mestyp` too.
11. **`sap_idoc_sap_records` returns a control record per IDoc** (`record_type 'C'`, `record_index 0`) besides the
    data records, reads `batch_size` IDocs per call (default 100, 1 to 10000) and needs `/SAPDS/RFC_READ_TABLE2`
    on the SAP side.

## Prepare the records to send (offline)

Run the job with its state in a database file (`duckdb -bail idoc_job.duckdb < send.sql`), so the unit IDs
survive a crash. Validate, give every IDoc one `document_key` across all files and its own unit ID, and store
it all before anything is sent. `CREATE TABLE IF NOT EXISTS` keeps the IDs of an earlier run.

```sql
-- a second file of the same partner, to show the renumbering
COPY (SELECT raw_record FROM sap_idoc_read_raw('flight.idoc')) TO 'flight_2.idoc' (FORMAT sap_idoc);

SELECT CASE WHEN (SELECT count(*) FROM sap_idoc_validate(['flight.idoc', 'flight_2.idoc'],
                                                         'flight.structure.csv', 'flight.dict.csv')
                  WHERE severity = 'error') = 0
            THEN 'sound' ELSE error('fix the findings before sending') END AS verdict;

CREATE TABLE IF NOT EXISTS outbound AS
WITH r AS (SELECT filename, document_key AS file_key, record_index, record_type, raw_record
           FROM sap_idoc_read_raw(['flight.idoc', 'flight_2.idoc'], filename := true)),
     ids AS (SELECT filename, file_key, row_number() OVER (ORDER BY filename, file_key) AS document_key,
                    upper(replace(gen_random_uuid()::VARCHAR, '-', '')) AS tid
             FROM (SELECT DISTINCT filename, file_key FROM r))
SELECT ids.document_key, r.record_index, r.record_type, r.raw_record, ids.tid, r.filename
FROM r JOIN ids USING (filename, file_key);

-- one control record and one unit ID per IDoc
SELECT document_key, count(*) FILTER (WHERE record_type = 'C') AS control_records, count(DISTINCT tid) AS tids
FROM outbound GROUP BY document_key ORDER BY document_key;
```

## Send, exactly once (live)

```sql
-- send under the stored IDs, without confirming. After a crash, run the same statement again:
-- the same IDs, and SAP posts nothing twice.
CREATE OR REPLACE TABLE sent AS
SELECT * FROM sap_idoc_send_records('outbound', unit := 'bgrfc', confirm := false);
SELECT document_key, tid, unit_type, status FROM sent ORDER BY document_key;   -- status 'submitted'

-- confirm once the run is through: SAP may now forget the IDs
SELECT * FROM sap_rfc_unit_confirm((SELECT tid, unit_type, queue FROM sent));
```

`unit := 'trfc'` needs no SAP configuration; `'qrfc'` takes `queue := '…'` and needs the queue registered in
SMQR. A bgRFC unit is sent with `no_commit_check` automatically (`IDOC_INBOUND_ASYNCHRONOUS` commits itself).
One file, IDs issued and confirmed in one go: `SELECT * FROM sap_idoc_send('flight.idoc', unit := 'trfc');`.

**qRFC: an unregistered queue fails silently.** SAP runs an inbound queue only if SMQR (table QIWKTAB)
registers it, by name or a generic entry (`WMS*`). Otherwise the send succeeds, the units wait in SMQ2 with
state `READY`, and no IDoc is ever created. Check the queue before sending, and again if no IDoc arrives:

```sql
-- one row per queue (a name, or a pattern with '*'): registered, registration (the SMQR entry), units,
-- state, error, first_unit, hint. A queue named exactly is reported also when it is empty.
SELECT queue, registered, registration, units, state, hint FROM sap_idoc_sap_queues('WMS_1000');
```

`hint` is NULL when nothing is wrong. Otherwise it says *not registered for inbound processing (SMQR)*: register
the queue, or use a name a registration covers; SMQ2 *activate* processes waiting units once. It may also say
*stopped with SYSFAIL …* (fix `error`, then activate in SMQ2), *stopped by hand*, or *waits for a retry*.

## Monitor: what arrived, and its status (live)

| Reader | SAP table | Returns |
|---|---|---|
| `sap_idoc_sap_control(filter)` | EDIDC | one row per IDoc: `docnum, status, mestyp, idoctyp, cimtyp, direct, mandt`, ports and partners, `credat, cretim, upddat, updtim, arckey` |
| `sap_idoc_sap_status(filter)` | EDIDS | the history: `docnum, countr, status, logdat, logtim, statyp, stamid, stamno, segnum, segfld, stapa1-4, statxt, message` (variables filled in) |
| `sap_idoc_sap_records(filter [, batch_size])` | EDID4 | records in the shape of `sap_idoc_read_raw`, plus `docnum, segnam, segnum, psgnum, hlevel, sdata` |

Incremental, from a watermark kept in the job's database:

```sql
CREATE TABLE IF NOT EXISTS watermark AS SELECT TIMESTAMP '2026-12-01 00:00:00' AS since;
CREATE TABLE IF NOT EXISTS idoc_status (docnum VARCHAR PRIMARY KEY, arckey VARCHAR, status VARCHAR,
                                        upddat DATE, updtim TIME);

SET VARIABLE since = (SELECT since FROM watermark);
CREATE OR REPLACE TABLE polled AS
SELECT docnum, arckey, status, upddat, updtim
FROM sap_idoc_sap_control(sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT',
                                              since := getvariable('since')));
INSERT OR REPLACE INTO idoc_status SELECT * FROM polled;
UPDATE watermark SET since = coalesce((SELECT max(upddat + updtim) FROM polled), since);

-- our IDocs, by ARCKEY: no row = not arrived (yet), two rows = arrived twice
SELECT c.arckey, s.docnum, s.status
FROM sap_idoc_read_control('flight.idoc') c LEFT JOIN idoc_status s USING (arckey);
```

Why did they fail? The IDocs whose current status is 51, with SAP's latest message:

```sql
SET VARIABLE first_doc = (SELECT min(docnum) FROM idoc_status);
SET VARIABLE last_doc = (SELECT max(docnum) FROM idoc_status);
SELECT f.docnum, f.arckey, arg_max(h.message, h.countr::INTEGER) AS latest_message,
       arg_max(h.stamid || '/' || h.stamno, h.countr::INTEGER) AS message_id,
       arg_max(h.segnum || ' ' || h.segfld, h.countr::INTEGER) AS segment_field
FROM idoc_status f
JOIN sap_idoc_sap_status(sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT',
                                             docnum_from := getvariable('first_doc'),
                                             docnum_to := getvariable('last_doc'))) h USING (docnum)
WHERE f.status = '51'
GROUP BY f.docnum, f.arckey;
```

Did SAP store what we sent? Decode EDID4 with the same dictionary and compare:

```sql
CREATE OR REPLACE TABLE stored AS
SELECT * FROM sap_idoc_sap_records(sap_idoc_sap_filter(docnum_from := getvariable('first_doc'),
                                                       docnum_to := getvariable('last_doc')));
SELECT count(*) AS differences FROM (
  SELECT value FROM sap_idoc_read_fields('flight.idoc', 'flight.dict.csv') WHERE field_name = 'PASSNAME'
  EXCEPT ALL
  SELECT value FROM sap_idoc_decode_fields('stored', 'flight.dict.csv') WHERE field_name = 'PASSNAME');
```

## What the status codes mean

From guide 4, for inbound IDocs:

| Status | Meaning | Next step |
|---|---|---|
| 64, 62, 66 | still in processing: ready for the application, passed to it, waiting | poll again later |
| **53** | posted: the application document was created | done |
| **51** | the application refused it; the status message says why | read `message`, fix the data, send a corrected IDoc |
| 56, 60, 65 | refused before the application: partner profile, syntax, ALE service | 56: WE20 profile (gotcha 2); 60: run `sap_idoc_validate`; 65: Basis |
| 68 | marked as not to be processed further | none |

SAP standard meanings of codes you may also meet (SAP's status table, transaction WE47; check the texts there
for your release): **50** IDoc added (inbound, received), **69** IDoc was edited; outbound: **01** IDoc
generated, **02** error passing data to port, **03** data passed to port OK, **12** dispatch OK, **30** IDoc ready
for dispatch (ALE service). A file written by SAP's file port carries the sender-side status in its control
record's `STATUS` field (often 30 or 03), not the receiver's.

**Reprocessing a 51.** Build a new IDoc for the corrected business data with a **new** unit ID and send it.
`ARCKEY` can carry an attempt counter (`BOOKING-1/2`), so the monitor sees which attempt posted. The failed IDoc
stays in SAP in status 51; agree with the SAP side whether they reprocess it there (BD87, SAP standard) or set
it aside (68), so a booking is never posted from both.

## Delivering by file port instead

Write `COPY … (FORMAT sap_idoc, framing 'lf', dict …)` into the port's inbound directory, with the control
record's `SNDPOR` naming the WE21 file port; SAP processes it when triggered (e.g. a scheduled RSEINB00). There
is no unit ID on this path: keep a ledger of the files and IDocs written and never write an IDoc twice. Not
exercised against SAP by this repository's tests.

## When it fails

| Error / symptom | Cause | Fix |
|---|---|---|
| `Table Function with name sap_rfc_invoke_units / sap_read_table does not exist` | `erpl_rfc` not loaded | `LOAD erpl;` (install per gotcha 1) |
| `document N has 2 control records, it needs exactly one` | several files (keys restart per file) or a table with duplicate keys | renumber across files (recipe above) |
| `sap_idoc_sap_filter: give mestyp, since or a docnum range` | empty filter | name at least one |
| `batch_size must be between 1 and 10000 IDocs` | `sap_idoc_sap_records` batch out of range | pick 1-10000 |
| Status 56 | no inbound partner profile for sender + message type | WE20 (gotcha 2) |
| Status 51 | the application refused the data | read the latest message (recipe above) |
| Status 60 | the IDoc fails SAP's syntax check | `sap_idoc_validate` against the type's tree and dictionary |
| Our ARCKEY has no row in EDIDC | not arrived yet, other `mestyp`, or watermark in the wrong time zone | poll again; check `mestyp`; watermark in SAP time |
| Sent by qRFC, `status` confirmed, but no IDoc in EDIDC | the queue is not registered for inbound processing (SMQR): the units wait `READY` in SMQ2 | `sap_idoc_sap_queues('<queue>')`; register it in SMQR or activate it in SMQ2 |
| Same ARCKEY twice in EDIDC | resent under a new ID, or after confirming | store IDs before sending; resend only unconfirmed units |
| Bound error on a filter argument | a subquery inside `sap_idoc_sap_filter` | `SET VARIABLE` first, then `getvariable()` |

## Related

- erpl-idoc-build-outbound: business rows to IDocs, `ARCKEY`, control record.
- erpl-idoc-validate-and-repair: findings before sending, and the status-51 data.
- erpl-idoc-pipelines: the send job and the monitor as scheduled jobs with persistent state.
- erpl-idoc-setup: installing, dictionaries from SAP.
- erpl's `erpl-rfc-functions` (units, TIDs, queues) and `erpl-deploy` (RFC user, authorizations, servers).
- `/erpl-idoc:status` walks a status question end to end.
