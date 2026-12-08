# 3 · Building IDocs

Turning business rows into IDocs takes four steps, all SQL and all offline:

1. one row per **segment**, its fields as typed values: `sap_idoc_encode_segment`;
2. the segment **numbers**, the parent links and levels from the tree: `sap_idoc_number`;
3. a **control record** per IDoc and a data record per segment: `sap_idoc_encode_control`,
   `sap_idoc_encode_data_record`;
4. a **check** against the type's syntax, then a file: `sap_idoc_validate`, `COPY … (FORMAT sap_idoc)`.

The business rows here are flight bookings. When they come from a partner's file, read every column
as text (`read_csv(…, all_varchar = true)`) and convert deliberately: a customer number or a postal
code that `read_csv` guesses to be a number loses its leading zeros, and SAP gets a wrong value.

```sql
CREATE TABLE bookings AS SELECT * FROM (VALUES
  (1, 'LH', 400, DATE '2030-12-15', 42, 'Y', 55, 'Anna Müller'),
  (2, 'LH', 400, DATE '2030-12-15', 42, 'C', 55, 'Jörg Weiß')
) t(booking_id, airline, connid, fldate, customer, class, agency, passenger);
```

## 1. Segments from typed values

`sap_idoc_encode_segment(segnam, values, dict)` matches the struct's fields to the dictionary by
name:
- a `DATE` becomes `YYYYMMDD`;
- NUMC is zero-padded;
- DEC/CURR/QUAN are written the way SAP writes them;
- text is placed by character, so an umlaut takes one position, as in a Unicode SAP.

A value that is too long, has too many decimals, or names an unknown field is an error, never
silently cut. `sap_idoc_encode_segment_error` takes the same arguments and returns that error as
text, or NULL when the row encodes: keep the rows where it is NULL and send the others back with
their reason, instead of one bad value stopping the batch. A `BOOLEAN` goes into a CHAR(1) flag
as `X` or blank; the README has [every conversion](../../README.md#writing-and-building).

```sql
CREATE TABLE segments AS
SELECT booking_id AS document_key, 1 AS ord, 'E1SBO_CRE' AS segnam,
       sap_idoc_encode_segment('E1SBO_CRE', {test_run: ''}, 'flight.dict.csv') AS sdata
FROM bookings
UNION ALL
SELECT booking_id, 2, 'E1BPSBONEW',
       sap_idoc_encode_segment('E1BPSBONEW', {airlineid: airline, connectid: connid, flightdate: fldate,
                               customerid: customer, class: class, agencynum: agency, passname: passenger},
                               'flight.dict.csv')
FROM bookings;
```

`document_key` says which IDoc a segment belongs to, and `ord` gives its position in the IDoc.
`ord` must be unique within an IDoc: when a segment repeats (several passengers, several line
items), number its rows, e.g. `10 * row_number() OVER (…)`.

Fields that SAP keeps as **text** (`CHAR`), such as the amounts of POS receipts, take whatever text
you pass. Format numbers yourself (`printf('%.2f', amount)`) or pass a `DECIMAL`: the encoder
refuses a DOUBLE for a text field, whose text would carry float noise (`0.30000000000000004`). It
refuses a line break or another control character in a text value too: in a file with one record
per line it would split the record.

## 2. Numbers from the segment tree

`sap_idoc_number` takes the **name** of a table with `document_key`, `ord` and `segnam`, and adds
`segnum`, `psgnum` and `hlevel` from the segment tree:

```sql
CREATE TABLE numbered AS SELECT * FROM sap_idoc_number('segments', 'flight.structure.csv');
SELECT document_key, segnam, segnum, psgnum, hlevel FROM numbered ORDER BY document_key, segnum;
```

## 3. Records

The control record has 36 fields in a fixed order; `sap_idoc_encode_control` takes them as a list.
Only a few matter for inbound processing, and a macro with those as parameters keeps the list
readable. The positions are the columns of `sap_idoc_read_control`, in order:

```sql
CREATE MACRO control_record(idoctyp, mestyp, sender, receiver, arckey) AS
  sap_idoc_encode_control([
    'EDI_DC40', '001',            -- TABNAM, MANDT (the client)
    '', '', '',                   -- DOCNUM (empty: SAP numbers an inbound IDoc), DOCREL, STATUS
    '2', '', '', '',              -- DIRECT (2 = inbound), OUTMOD, EXPRSS, TEST
    idoctyp, '', mestyp,          -- IDOCTYP, CIMTYP (an extension), MESTYP
    '', '', '', '', '',           -- MESCOD, MESFCT, STD, STDVRS, STDMES
    'SAPA4H', 'LS', '', sender,   -- SNDPOR (sender port), SNDPRT (partner type), SNDPFC, SNDPRN (partner)
    '', '',                       -- SNDSAD, SNDLAD
    'SAPA4H', 'LS', '', receiver, -- RCVPOR, RCVPRT, RCVPFC, RCVPRN
    '', '',                       -- RCVSAD, RCVLAD
    '', '',                       -- CREDAT (YYYYMMDD), CRETIM (HHMMSS)
    '', '', '',                   -- REFINT, REFGRP, REFMES
    arckey, ''                    -- ARCKEY (your key for this IDoc), SERIAL
  ]);

CREATE TABLE outbound AS
SELECT booking_id AS document_key, 0 AS record_index, 'C' AS record_type,
       control_record('FLIGHTBOOKING_CREATEFROMDAT01', 'FLIGHTBOOKING_CREATEFROMDAT',
                      'A4HCLNT001', 'A4HCLNT001', 'BOOKING-' || booking_id) AS raw_record
FROM bookings
UNION ALL
SELECT document_key, segnum, 'D', sap_idoc_encode_data_record(segnam, '001', 0, segnum, psgnum, hlevel, sdata)
FROM numbered;
```

`outbound` has the shape `sap_idoc_read_raw` returns, `document_key, record_index, record_type,
raw_record`. So the functions that take a records table take it like a file:
`sap_idoc_decode_fields('outbound', dict)` shows the fields you built, `sap_idoc_validate`,
`sap_idoc_number` and `sap_idoc_send_records` take its name too. The file readers
(`sap_idoc_read*`) read files only; write the table with `COPY` first. The data records carry
DOCNUM `0` for the same reason the control record's is empty: SAP assigns the number. `ARCKEY`
carries your own key instead; [guide 4](04-sending-and-monitoring.md) finds the IDoc in SAP by it.

## 4. Check, then write

`sap_idoc_validate` reports one row per problem, each with its rule. The structure rules are
unknown segments, wrong parent or level, too many occurrences, and missing mandatory segments. The
value rules are NUMC, dates, times and decimals that aren't what the dictionary says. No rows
means the IDocs are sound:

```sql
SELECT * FROM sap_idoc_validate('outbound', 'flight.structure.csv', 'flight.dict.csv');
```

A second passenger in the same IDoc is something the type doesn't allow. The validator reports it
as `too_many`:

```sql
CREATE TABLE two_passengers AS
SELECT * FROM outbound WHERE document_key = 1
UNION ALL
SELECT 1, 3, 'D', sap_idoc_encode_data_record('E1BPSBONEW', '001', 0, 3, 1, 2,
                    (SELECT sdata FROM segments WHERE document_key = 2 AND segnam = 'E1BPSBONEW'));

SELECT segnam, rule, message FROM sap_idoc_validate('two_passengers', 'flight.structure.csv', 'flight.dict.csv');
```

`sap_idoc_validate` also takes a glob or a LIST of files. `document_key` restarts in every file, so
each finding names its `filename` too.

Finally the file. A file for SAP's inbound file port, as a Unicode SAP reads it, has one record per
line, each data record as long as its segment, in UTF-8:

```sql
COPY (SELECT raw_record FROM outbound ORDER BY document_key, record_index)
  TO 'bookings.idoc' (FORMAT sap_idoc, framing 'lf', dict 'flight.dict.csv');
```

Without `framing` and `dict`, COPY writes the classic fixed-width file: 524 and 1063 bytes per
record, no line breaks. That file can only hold single-byte text: a record with an umlaut is
longer in bytes than in characters, and COPY says so rather than writing a file SAP would misread.

Read it back:

```sql
SELECT passname, flightdate FROM sap_idoc_read_segment('bookings.idoc', 'E1BPSBONEW', 'flight.dict.csv', typed := true);
```

## Next

[4 · Sending and monitoring](04-sending-and-monitoring.md). For a complete scenario with a
partner's CSV, code lists and rejections, see [examples/02_order_intake](../../examples/02_order_intake/).
