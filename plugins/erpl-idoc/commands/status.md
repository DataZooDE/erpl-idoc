---
description: Look up IDocs in SAP by number or time range — current status from EDIDC, the status history and messages from EDIDS, why a status 51 failed, and the next step
argument-hint: "[docnum | from-to time range] [message type]"
---

Report the SAP status of these IDocs: $ARGUMENTS

Use the `erpl-idoc-send-and-monitor` skill (the readers, the filter, status codes, reprocessing) and erpl's
`erpl-setup` for the connection (`/plugin marketplace add DataZooDE/erpl` → `/plugin install erpl@erpl`).

**How to run SQL.** Use the DuckDB CLI the user works with (ask if unclear) with `-unsigned`, and feed a script
through stdin (`duckdb -unsigned <<'SQL' … SQL`). Never put several statements into one `duckdb -c` string: a
`LOAD`, `SET VARIABLE` or `CREATE SECRET` there is invisible to the statements after it. Start every script with
`LOAD erpl; LOAD erpl_idoc;` (installed once with `INSTALL erpl FROM 'https://get.erpl.io';` and `INSTALL erpl_idoc
FROM community;`). This command reads from SAP and never writes. Never print or log passwords; if no `sap_rfc`
secret exists, ask the user to create it themselves (`erpl-setup`).

1. The connection: `SELECT name FROM duckdb_secrets() WHERE type = 'sap_rfc';`. None: stop and point to
   `erpl-setup`. Several: ask which one is the system.
2. Build the filter from the arguments; below, `<filter>` stands for it, written out in full in every
   statement. One IDoc: `sap_idoc_sap_filter(docnum_from := '<docnum>', docnum_to := '<docnum>')` (zero-padded to
   16 digits for you). A time range: `sap_idoc_sap_filter(mestyp := '<message type>', since := TIMESTAMP
   '<from>')`, plus `WHERE upddat + updtim <= TIMESTAMP '<to>'` on the EDIDC result. Times are in the SAP
   system's time zone. The filter must be a constant: a value from a table goes in through `SET VARIABLE` and
   `getvariable()`, never a subquery. No argument: ask for a docnum or a range; an empty filter is refused
   (`give mestyp, since or a docnum range`).
3. Current status (EDIDC): `CREATE TABLE idocs AS SELECT docnum, status, idoctyp, mestyp, direct, sndprn, rcvprn,
   arckey, credat, cretim, upddat, updtim FROM sap_idoc_sap_control(<filter>);` and `SELECT status,
   count(*) FROM idocs GROUP BY ALL ORDER BY ALL;`. No row: the IDoc did not arrive, has another message type, or
   the range is in the wrong time zone.
4. The history (EDIDS): `CREATE TABLE history AS SELECT docnum, countr, status, logdat, logtim, statyp, stamid,
   stamno, segnum, segfld, message FROM sap_idoc_sap_status(<filter>);` and `SELECT * FROM history ORDER BY
   docnum, countr::INTEGER;`. It covers the IDocs the filter selects in EDIDC, so for a range also those changed after `<to>`:
   restrict it with `WHERE docnum IN (SELECT docnum FROM idocs)`, and show the full history only for a handful.
5. The current reason for every IDoc in status 51 (and 56, 60, 65): `SELECT i.docnum, i.arckey, i.status,
   arg_max(h.message, h.countr::INTEGER) AS latest_message, arg_max(h.stamid || '/' || h.stamno,
   h.countr::INTEGER) AS message_id, arg_max(h.segnum || ' ' || h.segfld, h.countr::INTEGER) AS segment_field FROM
   idocs i JOIN history h USING (docnum) WHERE i.status IN ('51', '56', '60', '65') GROUP BY ALL;`. Explain the
   message in business terms; `segment_field` names the segment number and field SAP objected to, and the data
   can be read with `sap_idoc_sap_records(<filter>)` and `sap_idoc_decode_fields` (with the type's
   dictionary).
6. Meaning and next step per status, from `erpl-idoc-send-and-monitor`: 64/62/66 still processing (look again
   later); 53 posted; 51 the application refused the data (fix it, send a corrected IDoc with a new unit ID, and
   agree with the SAP side whether the old one is reprocessed in BD87 or set aside); 56 partner profile (WE20);
   60 syntax (`/erpl-idoc:validate` on the file sent); 65 ALE service (Basis); 68 not processed further. Name
   any other code as an SAP standard status and point to WE47 for its text.
7. Report a table — docnum, arckey, status and meaning, latest message, next step — then a one-line summary
   (counts per status). Several IDocs with the same `arckey` mean it arrived more than once: say so.
