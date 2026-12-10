---
name: erpl-idoc-validate-and-repair
description: >
  Checking IDocs against their type's syntax and fixing what is wrong: sap_idoc_validate(rel, structure, dict
  [, encoding]) on a file, glob, LIST or records table, its findings (unknown_segment, wrong_parent,
  wrong_hlevel, too_many, mandatory_missing, segnum_not_canonical, docnum_mismatch, mandt_mismatch,
  idoctyp_mismatch, cimtyp_mismatch, no_control_record, duplicate_control_record, no_data_records,
  numc_invalid, dats_invalid, tims_invalid, dec_invalid, data_outside_fields), damaged files (truncated,
  misaligned, BOM) with sap_idoc_read_raw(…, lenient := true), typed reads with strict := false, and repair by
  rewrite (sap_idoc_data_fields, sap_idoc_number, sap_idoc_decode + sap_idoc_encode_segment). Use when "SAP
  rejected our ORDERS05 file", an IDoc went to status 51, 56 or 60, someone asks "is this IDoc file sound?",
  before sending a batch, or on "the file ends inside record", "is not a NUMC value", "too_many",
  "mandatory segment … is missing". For building IDocs from scratch use erpl-idoc-build-outbound; for SAP's own
  status messages and resending use erpl-idoc-send-and-monitor.
user-invocable: false
---

# erpl-idoc — Validating and Repairing IDocs Cheat Sheet

`sap_idoc_validate` checks IDocs offline against the segment tree and the dictionary of their type, the checks
SAP's inbound syntax check makes, and returns one row per problem; **no rows means sound**. It reads files one
IDoc at a time in constant memory. Every rule, its message, cause and fix is in
[references/findings.md](references/findings.md), with a query that reproduces each one.

## Critical gotchas

1. **Validate against the IDoc's own type.** A structure for another basic type (or without the extension
   `cimtyp`) turns every segment into `unknown_segment` plus an `idoctyp_mismatch`/`cimtyp_mismatch` per IDoc.
   In a mixed folder, group the files by `idoctyp` first (recipe 2).
2. **A damaged file is not a finding — it stops the query.** A file that ends inside a record, or has a byte
   missing or extra, fails with `<file>: the file ends inside record #N (byte B)…`, for the whole glob. Triage
   such files first (recipe 4), or validate file by file.
3. **An IDoc is `(filename, document_key)`.** `document_key` restarts in every file; `filename` is NULL for a
   table without a `filename` column.
4. **Fix the first finding of an IDoc first.** One missing or extra segment also shifts the numbering, so
   `segnum_not_canonical` (and `wrong_parent`) follow on the segments after it. Order by `segnum`.
5. **Validate first, whatever the status.** A bad value (a date like `20261315`, a NUMC with letters) often
   reaches SAP's application and comes back as status **51**, not 60; the validator finds it
   (`dats_invalid`, `numc_invalid`). What it cannot check is business existence ("does this
   customer/flight exist?"): when the file validates clean and SAP still says 51, read SAP's message.
   56 is a missing partner profile (WE20), not a file problem.
6. **`no_data_records` is the only `warning`**; every other rule is an `error`.
7. **Blank fields and CHAR fields are never findings.** Value rules check non-blank NUMC/DATS/TIMS/DEC/CURR/QUAN
   only. Readers do not check NUMC at all (it stays text): letters there show up only here, as `numc_invalid`.
8. **`lenient := true` cannot see lost segments.** An IDoc cut after a complete record reads as whole, and the
   records after a byte missing mid-file are not read at all. Compare counts with what the sender reported.
9. **A table of records is grouped per IDoc first**, holding the table once more in memory; files stream.
   IDoc-XML is validated through its records (`sap_idoc_xml_to_records`).
10. **Repair is a rewrite.** There is no in-place edit: read the records, fix them in SQL, re-encode, validate
    again, `COPY` a new file. Keep the original.

## Recipe 1 — is this file sound?

```sql
SELECT segnam, rule, message FROM sap_idoc_validate('flight.idoc', 'flight.structure.csv', 'flight.dict.csv');
```

No rows: sound. For a big file or a batch, summarise first, then drill into one rule:

```sql
SELECT rule, severity, count(*) AS findings, count(DISTINCT (filename, document_key)) AS idocs,
       any_value(message) AS example
FROM sap_idoc_validate('billing.idoc', 'billing.structure.csv', 'billing.dict.csv')
GROUP BY ALL ORDER BY findings DESC;
```

(`billing.idoc` holds placeholder text in its fields, hence the `numc_invalid` findings.)

## Recipe 2 — a folder of mixed IDoc types

Inventory by type, then validate each type's files against its own structure. `sap_idoc_validate` takes a LIST
of paths; a variable makes it a constant:

```sql
SELECT idoctyp, cimtyp, count(*) AS idocs, count(DISTINCT filename) AS files
FROM sap_idoc_read_control('inbox/*.idoc', filename := true) GROUP BY ALL ORDER BY idoctyp;

SET VARIABLE pos_files = (SELECT list(DISTINCT filename) FROM sap_idoc_read_control('inbox/*.idoc', filename := true)
                          WHERE idoctyp = 'WPUBON01');
SELECT regexp_extract(filename, '[^/]+$') AS file, document_key, segnum, segnam, rule, message
FROM sap_idoc_validate(getvariable('pos_files'), 'pos.structure.csv', 'pos.dict.csv');
```

A type without a dictionary and structure on disk: fetch them once from SAP (`sap_idoc_dictionary`,
`sap_idoc_structure`; see erpl-idoc-setup).

## Recipe 3 — records in a table, or IDoc-XML

A records table (`document_key, record_index, record_type, raw_record`: built in SQL, read with
`sap_idoc_read_raw`, pulled from SAP) is validated by name. A `filename` column keeps files apart:

```sql
CREATE OR REPLACE TABLE recs AS SELECT * FROM sap_idoc_xml_to_records('flight.xml', 'flight.dict.csv');
SELECT * FROM sap_idoc_validate('recs', 'flight.structure.csv', 'flight.dict.csv');
```

## Recipe 4 — damaged files

A UTF-8 byte order mark and blank lines in a line-framed file are skipped silently. A truncated or misaligned
file stops every reader and `sap_idoc_validate`:

```text
Invalid Input Error: truncated.idoc: the file ends inside record #1 (byte 524): it is truncated, or a byte is
missing or extra before it (a byte order mark, CR line ends, blanks trimmed by an editor), or it has another framing
```

`lenient := true` reads the complete records up to the damage. For **fixed-width** files, bytes read versus
file size sorts a folder into sound and damaged without stopping (a line-framed file has line breaks and
padded short lines, so the sizes differ anyway: validate those one by one):

```sql
SELECT regexp_extract(b.filename, '[^/]+$') AS file, b.size AS file_bytes,
       coalesce(g.bytes_read, 0) AS bytes_read, coalesce(g.records, 0) AS complete_records,
       b.size <> coalesce(g.bytes_read, 0) AS damaged
FROM read_blob(['flight.idoc', 'truncated.idoc']) b
LEFT JOIN (SELECT filename, count(*) AS records, sum(octet_length(raw_record)) AS bytes_read
           FROM sap_idoc_read_raw(['flight.idoc', 'truncated.idoc'], lenient := true, filename := true)
           GROUP BY filename) g USING (filename);

SELECT record_type, octet_length(raw_record) AS bytes FROM sap_idoc_read_raw('truncated.idoc', lenient := true);
```

Then validate only the sound files, and ask the sender to resend the damaged ones: what `lenient` returns is
the part before the damage, and the last IDoc in it may be incomplete without any sign of it.

## Recipe 5 — repair by rewrite

Envelope and numbering problems (`duplicate_control_record`, `docnum_mismatch`, `mandt_mismatch`,
`wrong_parent`, `wrong_hlevel`, `segnum_not_canonical`) are fixed by rebuilding the IDoc from its segments: one
control record, segments in order, numbers from the tree, client and DOCNUM from the control record.

```sql
-- a file as a partner's tool produced it: the control record twice, the booking misnumbered
CREATE OR REPLACE TABLE messy AS
SELECT document_key, record_index, record_type,
       CASE WHEN sap_idoc_data_fields(raw_record).segnam = 'E1BPSBONEW'   -- client 800, SEGNUM 7, PSGNUM 3, HLEVEL 1
            THEN sap_idoc_encode_data_record('E1BPSBONEW', '800', 8, 7, 3, 1, sap_idoc_data_fields(raw_record).sdata)
            ELSE raw_record END AS raw_record
FROM sap_idoc_read_raw('flight.idoc')
UNION ALL
SELECT document_key, 5, record_type, raw_record FROM sap_idoc_read_raw('flight.idoc') WHERE record_type = 'C';

SELECT rule, count(*) AS n FROM sap_idoc_validate('messy', 'flight.structure.csv', 'flight.dict.csv') GROUP BY ALL;

CREATE OR REPLACE TABLE ctl AS
SELECT document_key, raw_record, sap_idoc_control_fields(raw_record) AS c FROM messy WHERE record_type = 'C'
QUALIFY row_number() OVER (PARTITION BY document_key ORDER BY record_index) = 1;

CREATE OR REPLACE TABLE segs AS
SELECT document_key, record_index AS ord, f.segnam, f.sdata
FROM (SELECT document_key, record_index, sap_idoc_data_fields(raw_record) AS f FROM messy WHERE record_type = 'D');

CREATE OR REPLACE TABLE repaired AS
SELECT document_key, 0 AS record_index, 'C' AS record_type, raw_record FROM ctl
UNION ALL
SELECT n.document_key, n.segnum, 'D',
       sap_idoc_encode_data_record(n.segnam, c.c.mandt, coalesce(TRY_CAST(c.c.docnum AS BIGINT), 0),
                                   n.segnum, n.psgnum, n.hlevel, n.sdata)
FROM sap_idoc_number('segs', 'flight.structure.csv') n JOIN ctl c USING (document_key);

SELECT count(*) AS findings FROM sap_idoc_validate('repaired', 'flight.structure.csv', 'flight.dict.csv');
COPY (SELECT raw_record FROM repaired ORDER BY document_key, record_index) TO 'flight_repaired.idoc' (FORMAT sap_idoc);
```

**Value** findings are fixed field by field. A file with an impossible flight date and a letter in the
flight number:

```sql
CREATE OR REPLACE TABLE bad_value AS
SELECT document_key, record_index, record_type,
       CASE WHEN sap_idoc_data_fields(raw_record).segnam = 'E1BPSBONEW'
            THEN sap_idoc_encode_data_record('E1BPSBONEW', '001', 8, 2, 1, 2,
                   'LH 04X020260231' || sap_idoc_data_fields(raw_record).sdata[16:])
            ELSE raw_record END AS raw_record
FROM sap_idoc_read_raw('flight.idoc');
COPY (SELECT raw_record FROM bad_value ORDER BY document_key, record_index) TO 'flight_bad.idoc' (FORMAT sap_idoc);

SELECT segnam, field_name, rule, message FROM sap_idoc_validate('flight_bad.idoc', 'flight.structure.csv', 'flight.dict.csv');
```

A typed read (`typed := true`) of such a file stops at the bad date, naming file, segment and field;
`strict := false` reads it as NULL instead, to list the affected IDocs. (NUMC stays text in readers: only
the validator sees `04X0`.)

```sql
SELECT document_key, connectid, flightdate, passname
FROM sap_idoc_read_segment('flight_bad.idoc', 'E1BPSBONEW', 'flight.dict.csv', typed := true, strict := false)
WHERE flightdate IS NULL;
```

The fix: decode the segment to a STRUCT, replace the fields, encode it again. The encoder refuses anything
SAP would refuse, so a fix that is still wrong fails loudly. Afterwards compare the fixed file with the
original byte by byte (`cmp -l rejected.idoc fixed.idoc` lists only the bytes you meant to change) (`struct_update` needs DuckDB 1.5; on older
versions spell the STRUCT out):

```sql
CREATE OR REPLACE TABLE fixed_values AS
SELECT document_key, record_index, record_type,
       CASE WHEN f.segnam = 'E1BPSBONEW'
            THEN sap_idoc_encode_data_record(f.segnam, f.mandt, f.docnum::BIGINT, f.segnum::INTEGER,
                   f.psgnum::INTEGER, f.hlevel::INTEGER,
                   sap_idoc_encode_segment('E1BPSBONEW',
                     struct_update(sap_idoc_decode('E1BPSBONEW', f.sdata, 'flight.dict.csv'),
                                   connectid := '0400', flightdate := DATE '2026-02-28'),   -- as the partner confirms
                     'flight.dict.csv'))
            ELSE raw_record END AS raw_record
FROM (SELECT *, sap_idoc_data_fields(raw_record) AS f FROM sap_idoc_read_raw('flight_bad.idoc'));

SELECT count(*) AS findings FROM sap_idoc_validate('fixed_values', 'flight.structure.csv', 'flight.dict.csv');
```

Structure findings about content (`too_many`, `mandatory_missing`, `unknown_segment`) need a decision: split
the IDoc, build the missing segment, or drop the stray one — then renumber as above.

## When it fails

| Error text / symptom | Cause | Fix |
|---|---|---|
| `<file>: the file ends inside record #N (byte B) …` | truncated, a byte missing/extra, CR line ends, wrong framing | recipe 4; `lenient := true`; ask for a resend |
| Every segment `unknown_segment` + `idoctyp_mismatch` | wrong structure for this type | recipe 2: per `idoctyp` |
| Only `cimtyp_mismatch` + the Z-segments `unknown_segment` | the extension's structure is missing | read the structure with `cimtyp` (erpl-idoc-setup) |
| `segnum_not_canonical` on many segments | one segment missing or extra earlier | fix the first finding, renumber with `sap_idoc_number` |
| `docnum_mismatch … the control record's is blank` | DOCNUM on data records only | `0` on data records for inbound IDocs |
| `sap_idoc_validate: cannot read the structure: …` | path wrong or not a structure | check the file; `sap_idoc_structure_validate` |
| `sap_idoc_validate: rel, structure and dict must not be NULL` | unset variable | `SET VARIABLE` before the query |
| Validates clean, SAP still says 51 | an application check | read SAP's message (erpl-idoc-send-and-monitor) |
| Validates clean, SAP says 56 | no partner profile for the sender | WE20 in SAP; not a file problem |

## Recipe 6 — what SAP stored for a failed IDoc (live)

Needs erpl_rfc and a `sap_rfc` secret: see erpl's `erpl-setup` (`/plugin marketplace add DataZooDE/erpl` →
`/plugin install erpl@erpl`). SAP's message says why; the stored records validate offline like a file:

```sql
SET VARIABLE failed = '4711';   -- the DOCNUM SAP gave the IDoc
SELECT countr, status, message
FROM sap_idoc_sap_status(sap_idoc_sap_filter(docnum_from := getvariable('failed'), docnum_to := getvariable('failed')));

CREATE OR REPLACE TABLE stored AS
SELECT * FROM sap_idoc_sap_records(sap_idoc_sap_filter(docnum_from := getvariable('failed'),
                                                       docnum_to := getvariable('failed')));
SELECT segnam, rule, message FROM sap_idoc_validate('stored', 'flight.structure.csv', 'flight.dict.csv');
```

## Related

- erpl-idoc-build-outbound — building IDocs that validate the first time.
- erpl-idoc-read-files — reading, searching and exporting files, large files.
- erpl-idoc-formats-and-code-pages — `encoding`, IDoc-XML, files from non-Unicode SAP.
- erpl-idoc-send-and-monitor — sending, SAP status codes and messages, resending a fixed IDoc.
- erpl-idoc-pipelines — validation as a step of a scheduled inbound job.
- `/erpl-idoc:validate` — validate a file or folder from the prompt.
