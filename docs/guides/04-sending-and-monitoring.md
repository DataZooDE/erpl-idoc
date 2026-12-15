# 4 · Sending and monitoring

With `erpl_rfc` loaded and a secret for the system, erpl_idoc sends IDocs to SAP's
`IDOC_INBOUND_ASYNCHRONOUS` and reads SAP's IDoc tables back. All blocks on this page need an SAP
system, and they continue from [guide 3](03-building-idocs.md): they send the `bookings.idoc` built
there. Each section uses the tables of the one before.

```text
INSTALL erpl FROM 'https://get.erpl.io';   -- the erpl package; it loads erpl_rfc
LOAD erpl;
LOAD erpl_idoc;
CREATE SECRET my_sap (TYPE sap_rfc, ASHOST 'sap.example.com', SYSNR '00', CLIENT '100',
                      USER 'RFC_USER', PASSWD '...', LANG 'EN');
```

## The SAP side

SAP accepts an inbound IDoc only from a sender it knows:
- the **logical system** in the control record's `SNDPRN` (transaction BD54);
- an **inbound partner profile** (WE20) for that partner and message type, with a **process code**
  (for a BAPI-based message type, `BAPI`) and *trigger immediately*.

The control record's ports and partners must match that profile. `test/e2e/setup_a4h_idoc.sh` sets
all of it up on the a4h trial for `FLIGHTBOOKING_CREATEFROMDAT`.

## Exactly once, even through a crash

`sap_idoc_send_records(table, unit := …)` sends each IDoc of a records table as **one
transactional unit**: tRFC (`'trfc'`), qRFC (`'qrfc'`, with `queue`), or bgRFC (`'bgrfc'`).
- A unit has an ID, and SAP runs a unit once.
- Until the sender **confirms** a unit, SAP also recognises a resend under the same ID and doesn't
  run it again.

So exactly-once needs one thing from the job: **the ID must be stored before the unit is sent.** If
the job dies after SAP accepted a unit but before the ID was saved, the restart would send under a
new ID, and SAP would post the IDoc twice.

A bgRFC unit ID is a GUID written as 32 hexadecimal characters, and the sender may choose it. So
generate the IDs, persist them with the records in the job's own database, and only then send:

```sql
ATTACH 'idoc_job.duckdb' AS job;
USE job;

-- 1. the records with their unit IDs, stored before anything is sent (and kept on a rerun)
CREATE TABLE IF NOT EXISTS outbound AS
SELECT r.*, i.tid
FROM sap_idoc_read_raw('bookings.idoc') r
JOIN (SELECT document_key, upper(replace(gen_random_uuid()::VARCHAR, '-', '')) AS tid
      FROM (SELECT DISTINCT document_key FROM sap_idoc_read_raw('bookings.idoc'))) i USING (document_key);
```

```sql
-- 2. send under those IDs, without confirming yet. Running this again after a crash resends the
--    same units, and SAP posts nothing twice.
CREATE OR REPLACE TABLE sent AS
SELECT * FROM sap_idoc_send_records('outbound', unit := 'bgrfc', confirm := false);
SELECT document_key, tid, status FROM sent;
```

```sql
-- 3. confirm once the run is through: SAP may now forget the IDs
SELECT * FROM sap_rfc_unit_confirm((SELECT tid, unit_type, queue FROM sent));
```

`sap_idoc_send('file.idoc', unit := …)` sends a file in one call. It confirms each unit right away
and issues the IDs itself, so it suits a sender that can tolerate the crash window.

### qRFC: the queue must be registered

`unit := 'qrfc', queue := '…'` keeps the IDocs of one queue in order: SAP runs its units one after
the other. SAP runs an inbound queue only if it is **registered for inbound processing** (SMQR,
table QIWKTAB), by its name or a generic entry such as `WMS*`. Otherwise its units wait in SMQ2 with
state `READY` and SAP creates no IDoc. The send still succeeds, and nothing in SAP reports an
error.

`sap_idoc_sap_queues(queue)` reads the registrations and the units waiting (SMQ2, table TRFCQIN), for a
queue name or a pattern with `*`. It returns one row per queue: `queue`, `registered`, `registration`
(the SMQR entry that matches), `units`, `state` and `error` of the first unit, `first_unit`, and
`hint`. A queue named exactly is reported also when it is empty, so check it before you send:

```sql
SELECT queue, registered, registration, units, state, hint FROM sap_idoc_sap_queues('WMS_1000');
```

```text
CREATE OR REPLACE TABLE sent AS
SELECT * FROM sap_idoc_send_records('outbound', unit := 'qrfc', queue := 'WMS_1000', confirm := false);
```

After the send, units that stay in the queue show the cause in `hint`:

| `hint` says | what to do |
|---|---|
| *is not registered for inbound processing (SMQR)* | register the queue in SMQR, or send to a queue name that a registration covers. To process the waiting units once, activate the queue in SMQ2. |
| *stopped with SYSFAIL / CPICERR …* | correct the cause in `error`, then activate the queue in SMQ2 |
| *was stopped by hand* / *waits for a retry* | SMQ2 |
| NULL | nothing to do: units in a registered queue are being processed |

The pattern form lists every queue that has units, e.g. one queue per plant:
`SELECT * FROM sap_idoc_sap_queues('WMS_*')`. erpl_idoc's own test sends into a registered queue
and into an unregistered one on the a4h trial (`test/e2e/m26_qrfc.sh`).

## Monitoring: what arrived, and its status

Three readers take one filter, `sap_idoc_sap_filter(mestyp, since, exclusive, docnum_from,
docnum_to)`:

| Reader | SAP table | Returns |
|---|---|---|
| `sap_idoc_sap_control` | EDIDC | one row per IDoc: `docnum`, `status`, `idoctyp`, `mestyp`, partners, `arckey`, `upddat`/`updtim` |
| `sap_idoc_sap_status` | EDIDS | the status history: `docnum`, `countr`, `status`, `logdat`, `logtim`, `message` (SAP's text, variables filled in) |
| `sap_idoc_sap_records` | EDID4 | the segments, in the shape of `sap_idoc_read_raw` |

**`ARCKEY` connects your records to SAP's IDocs.** SAP numbers an inbound IDoc when it arrives,
which is why `DOCNUM` was empty when you sent it. The control record's `ARCKEY`, set in guide 3 to
the business key, is kept in EDIDC, so it is how you find your IDoc there.

Status codes an inbound monitor meets:

| | |
|---|---|
| 64, 62, 66 | still in processing: ready for the application, passed to it, waiting |
| **53** | posted: the application document was created |
| **51** | the application refused it; the status message says why |
| 56, 60, 65 | refused before the application: partner profile, syntax, ALE service |
| 68 | marked as not to be processed further |

`upddat`/`updtim` are in the SAP system's time zone; keep the watermark in that time zone too.

### Incremental, with a watermark

A monitoring job reads only what changed since its last run. The readers' filter must be a constant
when the query is bound, so the watermark passes through a variable. Two details make it robust:
- **Read inclusively from the watermark and upsert by `docnum`.** EDIDC times have second
  precision, so an exclusive bound could miss an IDoc that changed later in the boundary second.
- **Keep the watermark when nothing arrived.** `max()` over no rows is NULL, and a NULL `since`
  means no bound at all.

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
```

### Our bookings, by ARCKEY

```sql
SELECT c.arckey, s.docnum, s.status
FROM sap_idoc_read_control('bookings.idoc') c
LEFT JOIN idoc_status s USING (arckey)
ORDER BY c.arckey;
```

A booking with no row in `idoc_status` hasn't arrived (yet). One with two rows arrived twice.

### Why did one fail?

The IDocs whose **current** status is 51, each with SAP's latest message. EDIDS holds the whole
history, so the message is taken from its last entry, and the filter names the message type: a
`docnum` range alone also covers other interfaces' IDocs numbered in between.

```sql
SET VARIABLE first_doc = (SELECT min(docnum) FROM idoc_status);
SET VARIABLE last_doc = (SELECT max(docnum) FROM idoc_status);
SELECT f.docnum, f.arckey, arg_max(h.message, h.countr::INTEGER) AS latest_message
FROM idoc_status f
JOIN sap_idoc_sap_status(sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT',
                                             docnum_from := getvariable('first_doc'),
                                             docnum_to := getvariable('last_doc'))) h USING (docnum)
WHERE f.status = '51'
GROUP BY f.docnum, f.arckey;
```

To reprocess a corrected booking, build a new IDoc for it, with a new unit ID, and send it.
`ARCKEY` can carry an attempt counter (`BOOKING-1/2`), so the monitor sees which attempt posted.

## What SAP stored

`sap_idoc_sap_records` returns EDID4 in the shape of `sap_idoc_read_raw`, for the IDocs the filter
selects. It reads them `batch_size` IDocs per call (default 100), so a large selection never goes
through SAP in one piece. So "did SAP store what we sent?" is an `EXCEPT ALL` between two decodes,
here of the passenger names:

```sql
SET VARIABLE our_first = (SELECT min(s.docnum) FROM idoc_status s JOIN sap_idoc_read_control('bookings.idoc') USING (arckey));
SET VARIABLE our_last = (SELECT max(s.docnum) FROM idoc_status s JOIN sap_idoc_read_control('bookings.idoc') USING (arckey));
CREATE OR REPLACE TABLE stored AS
SELECT * FROM sap_idoc_sap_records(sap_idoc_sap_filter(docnum_from := getvariable('our_first'),
                                                       docnum_to := getvariable('our_last')));

SELECT count(*) AS differences FROM (
  (SELECT value FROM sap_idoc_read_fields('bookings.idoc', 'flight.dict.csv') WHERE field_name = 'PASSNAME'
   EXCEPT ALL
   SELECT value FROM sap_idoc_decode_fields('stored', 'flight.dict.csv') WHERE field_name = 'PASSNAME'));
```

## Delivering by file port instead

SAP can also take inbound IDocs as files. Write the file the way a file port reads it, into the
port's inbound directory:
- one record per line, data records cut to their segment, UTF-8 for a Unicode system:
  `COPY … (FORMAT sap_idoc, framing 'lf', dict …)`;
- the control record's `SNDPOR` naming the file port defined in WE21.

SAP processes the directory when it is triggered, for example by a scheduled run of report RSEINB00.
There is no unit ID on this path, so exactly-once is the job's own business: keep a ledger of the
files and IDocs written, and never write the same IDoc into a second file. ARCKEY and monitoring
work as above. This path is not exercised by this repository's tests against a4h.
