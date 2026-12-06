# 4 · Sending IDocs to SAP, and seeing what SAP made of them

With `erpl_rfc` loaded and a secret for the system, erpl_idoc sends IDocs to SAP's
`IDOC_INBOUND_ASYNCHRONOUS` and reads SAP's IDoc tables back. All blocks on this page need an SAP
system: they are what the [live examples](../../examples/live/) run.

```text
LOAD erpl_rfc;
LOAD erpl_idoc;
CREATE SECRET my_sap (TYPE sap_rfc, ASHOST 'sap.example.com', SYSNR '00', CLIENT '100',
                      USER 'RFC_USER', PASSWD '...', LANG 'EN');
```

## The SAP side

SAP accepts an inbound IDoc only from a sender it knows:
- the **logical system** from the control record's `SNDPRN` (BD54);
- an **inbound partner profile** (WE20) for that partner and message type, with a **process code**
  (for a BAPI-based message type, `BAPI`) and *trigger immediately*.

The control record's ports and partners must match that profile. `test/e2e/setup_a4h_idoc.sh` sets
all of it up on the a4h trial for `FLIGHTBOOKING_CREATEFROMDAT`.

## Exactly once

`sap_idoc_send_records(table, unit := …)` sends each IDoc of a records table as **one
transactional unit**: tRFC (`'trfc'`), qRFC (`'qrfc'`, with `queue`), or bgRFC (`'bgrfc'`). A unit
has an ID, and SAP runs a unit once. Until the sender **confirms** it, SAP also recognises a resend
under the same ID and doesn't run it again. That makes a job that crashed halfway safe to restart:

```sql
CREATE TABLE outbound AS SELECT * FROM sap_idoc_read_raw('bookings.idoc');

-- send, but do not confirm yet; keep the unit IDs
CREATE TABLE sent AS SELECT * FROM sap_idoc_send_records('outbound', unit := 'bgrfc', confirm := false);

-- after a crash: the same records with the IDs they were sent under -- nothing runs twice
CREATE TABLE resend AS SELECT o.*, s.tid FROM outbound o JOIN sent s USING (document_key);
SELECT * FROM sap_idoc_send_records('resend', unit := 'bgrfc', confirm := false);

-- confirm: SAP may now forget the IDs
SELECT * FROM sap_rfc_unit_confirm((SELECT tid, unit_type, queue FROM sent));
```

`sap_idoc_send('file.idoc', unit := …)` does the same for a file in one call. With `confirm :=
true`, the default, each unit is confirmed as soon as it is sent.

## What arrived: EDIDC, EDIDS, EDID4

Three readers take one filter, `sap_idoc_sap_filter(mestyp, since, exclusive, docnum_from,
docnum_to)`:

| Reader | SAP table | Returns |
|---|---|---|
| `sap_idoc_sap_control` | EDIDC | one row per IDoc: number, type, status, partner, `ARCKEY`, `upddat`/`updtim` typed |
| `sap_idoc_sap_status` | EDIDS | the status history, `message` with SAP's variables filled in |
| `sap_idoc_sap_records` | EDID4 | the segments, in the shape of `sap_idoc_read_raw` |

Status **53** means posted, **51** means failed (the message says why), and 64 and 62 mean still
in processing.

```sql
SELECT docnum, arckey, status
FROM sap_idoc_sap_control(sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT',
                                              since := TIMESTAMP '2026-12-01 00:00:00'));
```

## Incremental: a watermark

A monitoring job reads only what is new since its last run. Keep the watermark in a table. The
readers' filter must be a constant when the query is bound, so pass the watermark through a
variable:

```sql
CREATE TABLE watermark AS SELECT TIMESTAMP '2026-12-01 00:00:00' AS since;

SET VARIABLE since = (SELECT since FROM watermark);
CREATE TABLE new_idocs AS
SELECT * FROM sap_idoc_sap_control(sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT',
                                                       since := getvariable('since'), exclusive := true));

UPDATE watermark SET since = (SELECT max(upddat + updtim) FROM new_idocs);
```

## Why did one fail?

The status history of the run's IDocs, and the failures among them with SAP's reason:

```sql
SET VARIABLE first_doc = (SELECT min(docnum) FROM new_idocs);
SET VARIABLE last_doc = (SELECT max(docnum) FROM new_idocs);
SELECT docnum, countr, status, message
FROM sap_idoc_sap_status(sap_idoc_sap_filter(docnum_from := getvariable('first_doc'),
                                             docnum_to := getvariable('last_doc')))
WHERE status = '51';
```

## What SAP stored

`sap_idoc_sap_records` returns EDID4 in the shape of `sap_idoc_read_raw`. The same decoder and
validator take it, so "did SAP store what we sent?" is an `EXCEPT ALL` between two decodes:

```sql
CREATE TABLE stored AS
SELECT * FROM sap_idoc_sap_records(sap_idoc_sap_filter(docnum_from := getvariable('first_doc'),
                                                       docnum_to := getvariable('last_doc')));
SELECT field_name, value FROM sap_idoc_decode_fields('stored', 'flight.dict.csv') WHERE field_name = 'PASSNAME';
```

## Next

[5 · Files and formats](05-files-and-formats.md).
