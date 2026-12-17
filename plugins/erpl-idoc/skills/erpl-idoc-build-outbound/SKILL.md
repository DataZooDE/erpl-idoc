---
name: erpl-idoc-build-outbound
description: >
  Building IDoc files SAP accepts from business rows, offline in SQL: sap_idoc_encode_segment(segnam,
  values STRUCT or MAP, dict; segnam constant or per row) and sap_idoc_encode_segment_error for per-row rejections, sap_idoc_number(table,
  structure) for SEGNUM/PSGNUM/HLEVEL, sap_idoc_encode_control({idoctyp, mestyp, sndprn, rcvprn, arckey, …}),
  sap_idoc_encode_data_record, a check with sap_idoc_validate, and COPY … (FORMAT sap_idoc, framing 'lf', dict,
  file_column, record_order, OVERWRITE / OVERWRITE_OR_IGNORE / APPEND, WRITE_EMPTY_FILE false). Use when
  someone wants to "turn this partner CSV / order export / POS export into IDocs", build ORDERS05,
  FLIGHTBOOKING or WPUBON01 IDocs for a file port, write one IDoc file per store or partner, or hits
  "is N characters, the field holds M", "has no field", "is CHAR text; a DOUBLE …", "contains a control
  character", "has no place in a fixed-width file" or "Directory … is not empty". For sending the result into
  SAP use erpl-idoc-send-and-monitor; for reading a finding of the validator use
  erpl-idoc-validate-and-repair.
user-invocable: false
---

# erpl-idoc — Building Outbound IDocs Cheat Sheet

Business rows become an IDoc file in four SQL steps, all offline: one row per **segment** with its fields as
typed values (`sap_idoc_encode_segment`), the segment **numbers** from the segment tree (`sap_idoc_number`),
a **control record** per IDoc plus a data record per segment (`sap_idoc_encode_control`,
`sap_idoc_encode_data_record`), then a **check** (`sap_idoc_validate`) and a **file**
(`COPY … (FORMAT sap_idoc)`). The dictionary and the segment tree come from SAP once
(`sap_idoc_dictionary` / `sap_idoc_structure`, see erpl-idoc-setup) and are kept as files.

## Critical gotchas

1. **Read partner files with `all_varchar = true`.** A customer number or postal code that `read_csv`
   guesses to be a number loses its leading zeros, and SAP gets a wrong value. Convert each column
   deliberately (`try_strptime(…, '%d.%m.%Y')::DATE`, `TRY_CAST`).
2. **The encoder never cuts a value.** Too long, too many decimals, a non-digit in NUMC, an unparseable date,
   a line break or TAB in text: each is an error naming segment, field and value. Use
   `sap_idoc_encode_segment_error` (same arguments, NULL when the row encodes) to turn rejections into rows
   with a reason. `TRY()` would lose the reason.
3. **Struct field names are checked at bind time.** A field the segment does not have (`passnam`) or a
   segment the dictionary does not have fails the whole query (Binder Error) — it is a typo in your SQL,
   not a bad row. `…_error` returns that same message as every row's reason instead of failing.
   With the segment name from a column (`sap_idoc_encode_segment(segnam, …)`), each row is encoded by its
   own segment and these checks move to the row: an unknown or NULL segment, or a non-NULL field the row's
   segment lacks, is that row's error. Fields that come as rows (a fields relation) encode as a MAP:
   `sap_idoc_encode_segment(segnam, map(list(field_name), list(value)), dict)` grouped per segment.
4. **Amounts kept as CHAR take text.** WPUBON01 and many BAPI segments hold quantities and amounts as `CHAR`:
   pass `printf('%.2f', amount)` or a `DECIMAL`. A `DOUBLE` is refused, because `0.1 + 0.2` would be written
   as `0.30000000000000004`.
5. **`ord` must be unique within an IDoc.** It is the segment's position. For repeating segments (line items,
   passengers) number them, e.g. `receipt_no * 10000 + line_no * 10`.
6. **`sap_idoc_number` takes a table *name*.** Its output comes in no particular order; `ORDER BY
   document_key, segnum` where order matters. It keeps your extra columns (`sdata`).
7. **Leave DOCNUM empty for inbound IDocs.** The control record's DOCNUM stays blank and data records carry
   `0`: SAP numbers an inbound IDoc. Put your own key in `arckey` to find the IDoc in SAP later.
8. **Unicode file ports need `framing 'lf', dict …`.** Without them COPY writes the classic fixed-width file
   (524/1063 bytes per record), which cannot hold an umlaut: COPY refuses ("has no place in a fixed-width
   file") rather than writing a file SAP would misread.
9. **Validate before COPY.** COPY's `validate` (on by default) checks only record *width*. Structure, values
   and envelope are `sap_idoc_validate`'s job — no rows means sound.
10. **COPY writes into an existing directory only.** It creates the target file or the one target directory
    of a `file_column` COPY, never missing parents. A re-run into a directory with files needs `OVERWRITE`
    (only this COPY's files remain), `OVERWRITE_OR_IGNORE` or `APPEND` (for a shared port folder).

## Recipe 1 — partner rows to validated bookings

The rows as a partner file delivers them (all text), mapped and checked; rejected rows keep their reason.
From a real file: `CREATE TABLE inbound AS FROM read_csv('bookings.csv', delim = ';', header = true,
all_varchar = true);` — here the same rows inline:

```sql
CREATE OR REPLACE TABLE inbound AS SELECT * FROM (VALUES
  ('AG-1001', 'LH400', '15.12.2030', 'Economy',  '00000042', 'Anna Müller'),
  ('AG-1002', 'LH400', '15.12.2030', 'Business', '00000042', 'Jörg Weiß'),
  ('AG-1003', 'LH400', '31.02.2030', 'Economy',  '00000042', 'Zoë Lefèvre'),
  ('AG-1004', 'LH400', '15.12.2030', 'Economy',  '00000042', 'Maximiliane Augusta von Hohenstein')
) t(agency_ref, flight, flight_date, travel_class, customer_no, passenger);

CREATE OR REPLACE TABLE class_codes(partner_value VARCHAR, sap_value VARCHAR);
INSERT INTO class_codes VALUES ('Economy', 'Y'), ('Business', 'C'), ('First', 'F');

CREATE OR REPLACE TABLE mapped AS
SELECT b.agency_ref, substr(b.flight, 1, 2) AS airlineid, TRY_CAST(substr(b.flight, 3) AS INTEGER) AS connectid,
       try_strptime(b.flight_date, '%d.%m.%Y')::DATE AS flightdate, c.sap_value AS class,
       b.customer_no, b.passenger AS passname,
       CASE WHEN try_strptime(b.flight_date, '%d.%m.%Y') IS NULL THEN 'invalid flight date ' || b.flight_date
            WHEN c.sap_value IS NULL THEN 'unknown travel class ' || b.travel_class
            -- check the same struct that is encoded later, so every field's problem becomes a reason
            ELSE sap_idoc_encode_segment_error('E1BPSBONEW',
                     {airlineid: substr(b.flight, 1, 2), connectid: TRY_CAST(substr(b.flight, 3) AS INTEGER),
                      flightdate: try_strptime(b.flight_date, '%d.%m.%Y')::DATE, customerid: b.customer_no,
                      class: c.sap_value, passname: b.passenger}, 'flight.dict.csv')
       END AS rejection
FROM inbound b LEFT JOIN class_codes c ON c.partner_value = b.travel_class;

SELECT agency_ref, rejection FROM mapped WHERE rejection IS NOT NULL ORDER BY agency_ref;
```

AG-1003 has an impossible date; AG-1004's name is 34 characters for a 25-character field
(`'…' is 34 characters, the field holds 25`). Send those back to the partner; build the rest:

```sql
CREATE OR REPLACE TABLE accepted AS
SELECT row_number() OVER (ORDER BY agency_ref) AS document_key, * FROM mapped WHERE rejection IS NULL;

CREATE OR REPLACE TABLE segments AS
SELECT document_key, 1 AS ord, 'E1SBO_CRE' AS segnam,
       sap_idoc_encode_segment('E1SBO_CRE', {reserve_only: '', test_run: ''}, 'flight.dict.csv') AS sdata
FROM accepted
UNION ALL
SELECT document_key, 2, 'E1BPSBONEW',
       sap_idoc_encode_segment('E1BPSBONEW', {airlineid: airlineid, connectid: connectid, flightdate: flightdate,
                               customerid: customer_no, class: class, passname: passname},
                               'flight.dict.csv')
FROM accepted;

CREATE OR REPLACE TABLE numbered AS SELECT * FROM sap_idoc_number('segments', 'flight.structure.csv');

SET VARIABLE run_at = TIMESTAMP '2026-12-06 09:30:00';   -- CREDAT/CRETIM; in a job: now()::TIMESTAMP

-- sender = the partner (SAP finds its inbound partner profile, WE20, by sndprt/sndprn);
-- receiver = your SAP system's logical system; sndpor = the port the profile names (WE21)
CREATE OR REPLACE MACRO control_record(idoctyp, mestyp, sender, arckey) AS
  sap_idoc_encode_control({tabnam: 'EDI_DC40', mandt: '001', direct: '2',   -- 2 = inbound into SAP
                           idoctyp: idoctyp, mestyp: mestyp,
                           sndpor: 'SAPA4H', sndprt: 'LS', sndprn: sender,
                           rcvpor: 'SAPA4H', rcvprt: 'LS', rcvprn: 'A4HCLNT001',
                           credat: getvariable('run_at')::DATE, cretim: getvariable('run_at')::TIME,
                           arckey: arckey});

CREATE OR REPLACE TABLE outbound AS
SELECT document_key, 0 AS record_index, 'C' AS record_type,
       control_record('FLIGHTBOOKING_CREATEFROMDAT01', 'FLIGHTBOOKING_CREATEFROMDAT', 'SUNTRAVEL',
                      agency_ref) AS raw_record
FROM accepted
UNION ALL
SELECT document_key, segnum, 'D', sap_idoc_encode_data_record(segnam, '001', 0, segnum, psgnum, hlevel, sdata)
FROM numbered;

SELECT * FROM sap_idoc_validate('outbound', 'flight.structure.csv', 'flight.dict.csv');   -- no rows: sound
```

`outbound` has the shape of `sap_idoc_read_raw` (`document_key, record_index, record_type, raw_record`), so
everything that takes a records table takes it: `sap_idoc_decode_fields('outbound', 'flight.dict.csv')` shows
the fields you built, `sap_idoc_send_records` sends it. The file readers (`sap_idoc_read*`) read files only.

Write the file a Unicode SAP's file port reads (one record per line, each as long as its segment, UTF-8) and
read it back:

```sql
COPY (SELECT raw_record FROM outbound ORDER BY document_key, record_index)
  TO 'out_bookings.idoc' (FORMAT sap_idoc, framing 'lf', dict 'flight.dict.csv');

SELECT c.arckey, s.passname, s.flightdate, s.class
FROM sap_idoc_read_control('out_bookings.idoc') c
JOIN sap_idoc_read_segment('out_bookings.idoc', 'E1BPSBONEW', 'flight.dict.csv', typed := true) s
  USING (document_key);

-- the file as SAP will read it: no rows means sound
SELECT * FROM sap_idoc_validate('out_bookings.idoc', 'flight.structure.csv', 'flight.dict.csv');
```

## Recipe 2 — many segments per IDoc, one IDoc per store and day

WPUBON01: receipts (`E1WPB01`) with lines (`E1WPB02`), each line's price (`E1WPB03`), and a mandatory payment
(`E1WPB06`). Amounts are CHAR: format them.

```sql
CREATE OR REPLACE TABLE pos_lines AS SELECT * FROM (VALUES
  ('R110', '01', '4711', TIMESTAMP '2026-12-05 10:15:00', '4006381333931', 2.000::DECIMAL(13,3), 1.49::DECIMAL(11,2), 'CASH'),
  ('R110', '01', '4711', TIMESTAMP '2026-12-05 10:15:00', '4000417025005', 0.875::DECIMAL(13,3), 3.98::DECIMAL(11,2), 'CASH'),
  ('R220', '02', '9001', TIMESTAMP '2026-12-05 17:40:00', '4006381333931', -1.000::DECIMAL(13,3), 1.49::DECIMAL(11,2), 'CARD')
) t(store, register, receipt, sold_at, article, quantity, unit_price, payment);

CREATE OR REPLACE TABLE lines AS
SELECT dense_rank() OVER (ORDER BY store, sold_at::DATE) AS document_key, *,
       round(quantity * unit_price, 2) AS line_value,
       dense_rank() OVER (PARTITION BY store, sold_at::DATE ORDER BY register, receipt) AS receipt_no,
       row_number() OVER (PARTITION BY store, register, receipt ORDER BY article) AS line_no
FROM pos_lines;

CREATE OR REPLACE TABLE pos_segments AS
WITH receipts AS (
  SELECT document_key, receipt_no, any_value(store) AS store, any_value(register) AS register,
         any_value(receipt) AS receipt, any_value(sold_at) AS sold_at, any_value(payment) AS payment,
         sum(line_value) AS total
  FROM lines GROUP BY document_key, receipt_no)
SELECT document_key, receipt_no * 10000 AS ord, 'E1WPB01' AS segnam,
       sap_idoc_encode_segment('E1WPB01', {poskreis: store, kassid: register, vorgdatum: sold_at::DATE,
                               vorgzeit: sold_at::TIME, bonnummer: receipt, belegwaers: 'EUR'}, 'pos.dict.csv') AS sdata
FROM receipts
UNION ALL
SELECT document_key, receipt_no * 10000 + line_no * 10, 'E1WPB02',
       sap_idoc_encode_segment('E1WPB02', {vorgangart: 'FP01', qualartnr: 'EANG', artnr: article,
                               vorzeichen: CASE WHEN quantity < 0 THEN '-' ELSE '+' END,
                               menge: abs(quantity)::VARCHAR}, 'pos.dict.csv')
FROM lines
UNION ALL
SELECT document_key, receipt_no * 10000 + line_no * 10 + 1, 'E1WPB03',
       sap_idoc_encode_segment('E1WPB03', {vorzeichen: '+', kondition: 'PN10',
                               kondvalue: printf('%.2f', abs(line_value))}, 'pos.dict.csv')
FROM lines
UNION ALL
SELECT document_key, receipt_no * 10000 + 9999, 'E1WPB06',
       sap_idoc_encode_segment('E1WPB06', {vorzeichen: CASE WHEN total < 0 THEN '-' ELSE '+' END,
                               zahlart: CASE payment WHEN 'CASH' THEN 'PTCS' ELSE 'PTCC' END,
                               summe: printf('%.2f', abs(total)), waehrung: 'EUR'}, 'pos.dict.csv')
FROM receipts;

CREATE OR REPLACE TABLE pos_numbered AS SELECT * FROM sap_idoc_number('pos_segments', 'pos.structure.csv');

CREATE OR REPLACE TABLE pos_outbound AS
SELECT document_key, 0 AS record_index, 'C' AS record_type,
       sap_idoc_encode_control({tabnam: 'EDI_DC40', mandt: '001', direct: '2', idoctyp: 'WPUBON01', mestyp: 'WPUBON',
                                sndpor: 'POSDM', sndprt: 'LS', sndprn: 'STORE_' || store,
                                rcvpor: 'SAPA4H', rcvprt: 'LS', rcvprn: 'A4HCLNT001',
                                arckey: store || '-' || strftime(day, '%Y%m%d')}) AS raw_record
FROM (SELECT DISTINCT document_key, store, sold_at::DATE AS day FROM lines)
UNION ALL
SELECT document_key, segnum, 'D', sap_idoc_encode_data_record(segnam, '001', 0, segnum, psgnum, hlevel, sdata)
FROM pos_numbered;

SELECT segnam, rule, message FROM sap_idoc_validate('pos_outbound', 'pos.structure.csv', 'pos.dict.csv');
```

## Recipe 3 — one file per group in one COPY

`file_column` names each record's file inside the target directory; `record_order` orders the records in a
file. `record_index` restarts in every IDoc, so order by `(document_key, record_index)`. The input needs no
sort. `OVERWRITE` makes the re-run safe; `WRITE_EMPTY_FILE false` drops nothing when there is nothing to send.

```sql
COPY (SELECT o.raw_record, o.document_key, o.record_index,
             l.store || '_' || strftime(l.day, '%Y%m%d') || '.idoc' AS file
      FROM pos_outbound o
      JOIN (SELECT DISTINCT document_key, store, sold_at::DATE AS day FROM lines) l USING (document_key))
  TO 'out_pos' (FORMAT sap_idoc, file_column 'file', record_order (document_key, record_index), OVERWRITE);

SELECT regexp_extract(filename, '[^/]+$') AS file, count(*) AS idocs
FROM sap_idoc_read_control('out_pos/*.idoc', filename := true) GROUP BY ALL ORDER BY file;
```

A single file of no records: `COPY (…) TO 'x.idoc' (FORMAT sap_idoc, WRITE_EMPTY_FILE false)` writes none.
Each group is written under a hidden temporary name and renamed when all are written, so a failing COPY
publishes nothing. Big groups are sorted in `erpl_idoc_copy_sort_memory` (`'256MiB'`) chunks, spilling to disk.

## Choosing the file shape

| Receiver | COPY options |
|---|---|
| Unicode SAP file port (any non-ASCII text) | `framing 'lf', dict '<dictionary>'` |
| Classic fixed-width (single-byte text only, Latin-1 tools) | no `framing`, no `dict` |
| Windows tooling that wants CR LF | `framing 'crlf', dict '<dictionary>'` |
| IDoc-XML, CSV, JSON, other code pages | see erpl-idoc-formats-and-code-pages |

## Encoder conversions

| Value passed | Field type | Written as |
|---|---|---|
| `DATE` / text `YYYYMMDD` | DATS | `YYYYMMDD` (text like `'2026-07-15'` is refused) |
| `TIME` | TIMS | `HHMMSS` |
| integer or digits text | NUMC | zero-padded; a sign or letter is refused |
| `DECIMAL` / integer | DEC, CURR, QUAN | as SAP writes them; more decimals than the field: refused |
| `BOOLEAN` | CHAR(1) flag | `X` or blank |
| `VARCHAR` | CHAR | placed by character (an umlaut is one position) |
| `DOUBLE` | CHAR | refused — format it or cast to `DECIMAL` |
| `NULL` struct field | any | blank, as an unset field in SAP |

## When it fails

| Error text / symptom | Cause | Fix |
|---|---|---|
| `E1BPSBONEW-PASSNAME: '…' is 30 characters, the field holds 25` | value too long | shorten, or reject the row via `sap_idoc_encode_segment_error` |
| `'-5' is not a number (NUMC)` / `'00A1' is not a number (NUMC)` | sign or letter in NUMC | map the value; NUMC is digits only |
| `'2026-07-15' is not a date; DATS takes a DATE or text YYYYMMDD` | ISO text passed | pass a `DATE` |
| `is CHAR text; a DOUBLE such as 0.1 would be written with float noise` | DOUBLE into a CHAR amount | `printf('%.2f', x)` or `CAST(x AS DECIMAL(15,2))` |
| `the value contains a control character 0x0A` | line break / TAB in text | `regexp_replace(value, '[\x00-\x1F]', ' ', 'g')` |
| Binder Error `E1BPSBONEW has no field PASSNAM` | typo in a struct field | field names are the dictionary's `field_name` (any case) |
| Binder Error `segment E1NOSUCH is not in the dictionary` | wrong segment or dictionary | check `segnam` against the dictionary file |
| Binder Error `EDI_DC40 has no field FOO` | typo in the control STRUCT | names are `sap_idoc_read_control`'s columns |
| `a record holds multi-byte UTF-8 characters … has no place in a fixed-width file` | umlauts, no framing | `framing 'lf', dict '<dictionary>'` |
| `Directory "out_pos" is not empty! Enable OVERWRITE …` | re-run of a `file_column` COPY | `OVERWRITE`, `OVERWRITE_OR_IGNORE` or `APPEND` |
| `Cannot open file "out/x.idoc.erpl_idoc.tmp"` / `Failed to create directory "out/x"` | parent directory missing; `COPY` does not create it, as DuckDB's own `COPY … (FORMAT csv)` does not | create it outside SQL (`mkdir -p out`) |
| `sap_idoc_validate` reports `too_many` / `mandatory_missing` | the type's syntax | see erpl-idoc-validate-and-repair |
| SAP status 56 / 51 after sending | partner profile or application check | erpl-idoc-send-and-monitor |

## Related

- erpl-idoc-setup — dictionaries and segment trees (from SAP or by hand), the file-vs-table argument rule.
- erpl-idoc-validate-and-repair — every `sap_idoc_validate` rule, and fixing what it finds.
- erpl-idoc-send-and-monitor — `sap_idoc_send_records` exactly once, then status from SAP.
- erpl-idoc-formats-and-code-pages — IDoc-XML, CSV/JSON, non-Unicode receivers.
- erpl-idoc-pipelines — the scheduled outbound job with persistent state.
