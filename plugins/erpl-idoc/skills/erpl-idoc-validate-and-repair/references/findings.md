# sap_idoc_validate — every finding

`sap_idoc_validate(rel, structure, dict [, encoding := …])` returns one row per problem:
`filename, document_key, segnum, segnam, field_name, rule, severity, message`, ordered by file, IDoc, SEGNUM and
rule. No rows means the IDocs are sound against the type's syntax. All rules are severity `error` except
`no_data_records` (`warning`). The 18 rules below are all the validator emits (source:
`src/idoc_validate.cpp`; tests: `test/sql/idoc_validate*.test`).

Which columns a finding fills:
- segment rules: `segnum` and `segnam` of the offending segment (`mandatory_missing`: `segnam` of the missing
  child, `segnum` NULL);
- value rules: also `field_name`;
- envelope rules about the IDoc as a whole (type mismatches, control-record counts): `segnum` and `segnam`
  NULL;
- `filename`: the file of an IDoc file or glob; NULL for a table without a `filename` column. `document_key`
  restarts in every file: an IDoc is `(filename, document_key)`.

## Structure rules (against the segment tree)

| Rule | Message | Means | Usual cause | Fix |
|---|---|---|---|---|
| `unknown_segment` | `segment E1NOSUCH is not in the structure` | the segment name is not in this type's tree | wrong structure file (another basic type, a missing extension `cimtyp`), a typo in `segnam`, a folder of mixed types validated against one type | validate against the IDoc's own type (`idoctyp`/`cimtyp` from `sap_idoc_read_control`); fetch the extension's structure; correct `segnam` |
| `wrong_parent` | `PSGNUM 0 is no segment, the parent must be E1SBO_CRE` · `PSGNUM 3 is E1BPSBONEW, the parent must be E1SBO_CRE` · `PSGNUM 1, but E1SBO_CRE has no parent` | PSGNUM does not point at the segment the tree requires | hand-set PSGNUM, segments reordered or merged from several IDocs | renumber with `sap_idoc_number` (SKILL.md, repair recipe) |
| `wrong_hlevel` | `HLEVEL 1, the structure says 2` | the level does not match the tree | hand-set HLEVEL, a file from another release | renumber with `sap_idoc_number` |
| `too_many` | `2 x E1BPSBONEW under one E1SBO_CRE, at most 1` · `2 x E1SBO_CRE in one IDoc, at most 1` | more occurrences under one parent instance (or in the IDoc, for a top-level segment) than `occmax` | two business records in one IDoc (two passengers in a FLIGHTBOOKING), a join fan-out duplicating segments | one IDoc per business record, or de-duplicate; `segnum` is the last offending occurrence |
| `mandatory_missing` | `mandatory segment E1WPB06 is missing under E1WPB01 #1` · `mandatory segment X is missing` (top level) | a mandatory child is absent (fewer than `max(occmin, 1)`), checked per parent *instance* | a filter or join dropped rows (a receipt without its payment); the mapping never produces it | build the segment; for a group, every instance of the parent needs it |
| `segnum_not_canonical` | `SEGNUM 5 at position 2` | SEGNUM is not 1, 2, 3 … in record order | a segment removed or inserted, records out of order | renumber with `sap_idoc_number`. Often a knock-on of the real problem: fix the first finding first |

Occurrences and mandatory segments are SAP's own (`occmax`, `mandatory` from `IDOCTYPE_READ_COMPLETE`, as
`sap_idoc_structure` reads them). A group repeats as often as its definition allows: 500 line items in a WPUBON01
receipt are fine, 501 are `too_many`.

## Envelope rules (control record vs. data records)

| Rule | Message | Means | Usual cause | Fix |
|---|---|---|---|---|
| `docnum_mismatch` | `DOCNUM 0000000000000009, the control record says 0000000000000008` · `DOCNUM 0000000000000005, the control record's is blank` | a data record's DOCNUM differs from its control record's (leading zeros ignored) | records of different IDocs under one `document_key`; DOCNUM set on data records but not on the control record | for an inbound IDoc leave both empty / `0` (SAP numbers it); otherwise copy the control record's DOCNUM to every data record |
| `mandt_mismatch` | `MANDT 800, the control record says 001` | a data record's client differs from the control record's | data records built with another client | one client throughout: `mandt` of `sap_idoc_encode_control` = 2nd argument of `sap_idoc_encode_data_record` |
| `idoctyp_mismatch` | `IDOCTYP ORDERS05, the structure is for FLIGHTBOOKING_CREATEFROMDAT01` | the control record's basic type is not the structure's | the wrong structure; a mixed folder | validate each type against its own structure (SKILL.md, folder recipe); the IDoc's other findings are then noise |
| `cimtyp_mismatch` | `CIMTYP ZORDERS05X, the structure is for ` (blank = no extension) | the extension type differs from the structure's | an IDoc with an extension validated against the basic type's structure, or the reverse | read the structure with the extension (`cimtyp` of `sap_idoc_params`) |
| `no_control_record` | `the document has no control record` | data records without a `C` record | control rows filtered away; a file whose start is missing | add the control record (`sap_idoc_encode_control`) |
| `duplicate_control_record` | `2 control records; an IDoc has exactly one` | more than one control record for one `document_key` | a join fan-out on the control rows; two IDocs given the same `document_key` | keep one control record per IDoc (`QUALIFY row_number() … = 1`) or give each IDoc its own `document_key` |
| `no_data_records` (**warning**) | `the IDoc has a control record but no segments` | an IDoc with only a control record | an empty batch; a filter that dropped every segment | usually drop the IDoc |

## Value rules (against the dictionary)

Checked for every segment the dictionary describes, for non-blank fields only: a blank field is never a finding.
CHAR fields are not checked.

| Rule | Message | Means | Fix |
|---|---|---|---|
| `numc_invalid` | `'04X0' is not a NUMC value (digits across the whole field)` | a NUMC field holds something other than digits across its whole width; a blank inside counts (`'04  '`: a cut line) | NUMC is zero-padded digits; `sap_idoc_encode_segment` writes it from an integer or digit text |
| `dats_invalid` | `'20260231' is not a date (YYYYMMDD)` | DATS is not a real `YYYYMMDD` date (`00000000` is allowed) | pass a `DATE` to the encoder |
| `tims_invalid` | `'256000' is not a time (HHMMSS)` | TIMS is not a real `HHMMSS` time | pass a `TIME` to the encoder |
| `dec_invalid` | `'1.234,50' is not a number: SAP writes a decimal point and no thousands separators` · `'12.123456' has more than 4 decimals` · `'12.5x' is not a number` | DEC/CURR/QUAN text is not SAP's number format, or has more fractional digits than the dictionary's `decimals` | pass a `DECIMAL`; never a locale-formatted string |
| `data_outside_fields` | `non-blank characters at SDATA position 11 outside every field` | SDATA has text where the dictionary has no field (a gap, or past the last field); once per segment, at the first such position | rebuild with `sap_idoc_encode_segment`; check that the dictionary is the sender's release |

Business rules ("does flight LH 0400 exist?", "is the customer blocked?") are not the validator's: SAP answers
them with status 51 after sending, or you check them beforehand with your own SQL joins.

## Every rule, reproduced on the fixtures

FLIGHTBOOKING_CREATEFROMDAT01: a damaged copy of `flight.idoc` per `document_key`.

```sql
SET VARIABLE ctl = (SELECT raw_record FROM sap_idoc_read_raw('flight.idoc') WHERE record_type = 'C');
SET VARIABLE booking = (SELECT sdata FROM sap_idoc_read('flight.idoc') WHERE segnam = 'E1BPSBONEW');
-- flight.idoc's DOCNUM is 8, its client 001
CREATE OR REPLACE MACRO seg(segnam, segnum, psgnum, hlevel, sdata) AS
  sap_idoc_encode_data_record(segnam, '001', 8, segnum, psgnum, hlevel, sdata);
CREATE OR REPLACE MACRO head() AS seg('E1SBO_CRE', 1, 0, 1, '');
CREATE OR REPLACE MACRO booking(segnum) AS seg('E1BPSBONEW', segnum, 1, 2, getvariable('booking'));

CREATE OR REPLACE TABLE damaged AS
SELECT * FROM (VALUES
  (1, 0, 'C', getvariable('ctl')), (1, 1, 'D', head()), (1, 2, 'D', booking(2)),
  (1, 3, 'D', seg('E1NOSUCH', 3, 1, 2, '')),                                              -- unknown_segment
  (2, 0, 'C', getvariable('ctl')), (2, 1, 'D', head()),
  (2, 2, 'D', seg('E1BPSBONEW', 2, 0, 2, getvariable('booking'))),                        -- wrong_parent
  (3, 0, 'C', getvariable('ctl')), (3, 1, 'D', head()),
  (3, 2, 'D', seg('E1BPSBONEW', 2, 1, 1, getvariable('booking'))),                        -- wrong_hlevel
  (4, 0, 'C', getvariable('ctl')), (4, 1, 'D', head()), (4, 2, 'D', booking(2)),
  (4, 3, 'D', booking(3)),                                                                 -- too_many
  (5, 0, 'C', getvariable('ctl')), (5, 1, 'D', head()), (5, 2, 'D', booking(5)),         -- segnum_not_canonical
  (6, 0, 'C', getvariable('ctl')), (6, 1, 'D', head()),
  (6, 2, 'D', sap_idoc_encode_data_record('E1BPSBONEW', '001', 9, 2, 1, 2, getvariable('booking'))),  -- docnum_mismatch
  (7, 0, 'C', getvariable('ctl')), (7, 1, 'D', head()),
  (7, 2, 'D', sap_idoc_encode_data_record('E1BPSBONEW', '800', 8, 2, 1, 2, getvariable('booking'))),  -- mandt_mismatch
  (8, 0, 'C', sap_idoc_encode_control({tabnam: 'EDI_DC40', mandt: '001', docnum: '8', direct: '2',
                                       idoctyp: 'ORDERS05', cimtyp: 'ZORDERS05X'})),     -- idoctyp_ / cimtyp_mismatch
  (8, 1, 'D', head()), (8, 2, 'D', booking(2)),
  (9, 1, 'D', head()), (9, 2, 'D', booking(2)),                                            -- no_control_record
  (10, 0, 'C', getvariable('ctl')), (10, 1, 'C', getvariable('ctl')),
  (10, 2, 'D', head()), (10, 3, 'D', booking(2)),                                          -- duplicate_control_record
  (11, 0, 'C', getvariable('ctl')),                                                        -- no_data_records
  (12, 0, 'C', getvariable('ctl')), (12, 1, 'D', head()),
  (12, 2, 'D', seg('E1BPSBONEW', 2, 1, 2, 'LH 04X0' || getvariable('booking')[8:])),     -- numc_invalid
  (13, 0, 'C', getvariable('ctl')), (13, 1, 'D', head()),
  (13, 2, 'D', seg('E1BPSBONEW', 2, 1, 2, 'LH 040020260231' || getvariable('booking')[16:])),  -- dats_invalid
  (14, 0, 'C', getvariable('ctl')), (14, 1, 'D', seg('E1SBO_CRE', 1, 0, 1, '          stray')),  -- data_outside_fields
  (14, 2, 'D', booking(2))
) t(document_key, record_index, record_type, raw_record);

SELECT document_key, segnum, segnam, field_name, rule, severity, message
FROM sap_idoc_validate('damaged', 'flight.structure.csv', 'flight.dict.csv');
```

WPUBON01: a receipt that lost its payment and carries an impossible time. The gap the missing segment leaves
shows as `segnum_not_canonical` on the segment after it too: a knock-on, gone once the payment is back.

```sql
CREATE OR REPLACE TABLE pos_damaged AS
SELECT document_key, record_index, record_type,
       CASE WHEN f.segnam = 'E1WPB01'                       -- VORGZEIT is SDATA positions 39-44
            THEN sap_idoc_encode_data_record(f.segnam, f.mandt, f.docnum::BIGINT, f.segnum::INTEGER,
                   f.psgnum::INTEGER, f.hlevel::INTEGER, left(f.sdata, 38) || '256000' || f.sdata[45:])
            ELSE raw_record END AS raw_record
FROM (SELECT *, sap_idoc_data_fields(raw_record) AS f FROM sap_idoc_read_raw('pos.idoc'))
WHERE f.segnam IS DISTINCT FROM 'E1WPB06';                  -- the control record's segnam is NULL

SELECT segnum, segnam, field_name, rule, message FROM sap_idoc_validate('pos_damaged', 'pos.structure.csv', 'pos.dict.csv');
```

ACC_BILLING02: amounts in a locale format and with too many decimals (`AMT_DOCCUR`, DEC with 4 decimals, at
SDATA offset 20).

```sql
CREATE OR REPLACE TABLE amounts AS
SELECT * FROM (VALUES
  (1, 0, 'C', sap_idoc_encode_control({tabnam: 'EDI_DC40', mandt: '001', direct: '2', idoctyp: 'ACC_BILLING02'})),
  (1, 1, 'D', sap_idoc_encode_data_record('E1BPACCR01', '001', 0, 1, 0, 2, repeat(' ', 20) || '1.234,50')),
  (2, 0, 'C', sap_idoc_encode_control({tabnam: 'EDI_DC40', mandt: '001', direct: '2', idoctyp: 'ACC_BILLING02'})),
  (2, 1, 'D', sap_idoc_encode_data_record('E1BPACCR01', '001', 0, 1, 0, 2, repeat(' ', 20) || '12.123456'))
) t(document_key, record_index, record_type, raw_record);

SELECT document_key, segnam, field_name, rule, message FROM sap_idoc_validate('amounts', 'billing.structure.csv', 'billing.dict.csv');
```

## Not findings: errors that stop the query

| Error | Meaning |
|---|---|
| `<file>: the file ends inside record #N (byte B): it is truncated, or a byte is missing or extra before it …` | the file cannot be read as records: triage it first (SKILL.md, damaged files) |
| `sap_idoc_validate: rel, structure and dict must not be NULL` | a NULL argument, e.g. an unset `getvariable` |
| `sap_idoc_validate: cannot read the structure: …` / `… the dictionary: …` | the structure or dictionary file/table is missing or has the wrong columns |
| `sap_idoc: no files match the pattern …` | the glob matched nothing |
