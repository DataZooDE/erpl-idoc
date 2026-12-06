# 1 · Getting started

erpl_idoc reads and writes SAP IDoc files from SQL in DuckDB. With `erpl_rfc` loaded as well, it
also sends IDocs into SAP and reads back what SAP made of them. This guide reads a file.
[Guide 2](02-dictionaries.md) explains where field names come from, [3](03-building-idocs.md)
builds IDocs, [4](04-sending-and-monitoring.md) sends them, and [5](05-files-and-formats.md)
covers framing, code pages, XML and archives.

## Install and load

```text
INSTALL erpl_idoc FROM community;
LOAD erpl_idoc;
```

## What an IDoc file is

An IDoc is one business document: a booking, an order, an invoice, a day of POS receipts. In a
file it is a **control record** (`EDI_DC40`, 524 characters: sender, receiver, IDoc type, message
type, dates) followed by one **data record** per segment (`EDI_DD40`, 1063 characters). A data
record is a 63-character header (segment name, number, parent number, level) and the segment's
payload, `SDATA`: 1000 characters of fixed-width fields.

## Read the control record

```sql
SELECT docnum, idoctyp, mestyp, sndprn, rcvprn, credat
FROM sap_idoc_read_control('flight.idoc');
```

## Read the segments

No dictionary is needed to see the segments and their tree:

```sql
SELECT segnum, segnam, psgnum, hlevel, left(sdata, 30) AS sdata_start
FROM sap_idoc_read('flight.idoc');
```

`psgnum` is the number of the parent segment and `hlevel` the depth. Together they form the
segment tree.

## Named fields

Which characters of `SDATA` are which field is the IDoc type's **segment dictionary**, a table with
one row per field (`segnam, field_name, offset, length, datatype, …`). With it, a segment type
reads like a table:

```sql
SELECT airlineid, connectid, flightdate, class, passname
FROM sap_idoc_read_segment('flight.idoc', 'E1BPSBONEW', 'flight.dict.csv');
```

`typed := true` maps SAP's types to SQL's: DATS becomes `DATE`, TIMS `TIME`, and DEC, CURR and QUAN
`DECIMAL`.

```sql
SELECT flightdate, typeof(flightdate) AS type
FROM sap_idoc_read_segment('flight.idoc', 'E1BPSBONEW', 'flight.dict.csv', typed := true);
```

Every field of every segment, one row each, which is handy for search, diffs and audits:

```sql
SELECT segnam, field_name, value
FROM sap_idoc_read_fields('flight.idoc', 'flight.dict.csv')
WHERE value <> '';
```

## Many files

Every flat-file reader takes a path, a glob, or a list. `filename := true` adds the source file:

```sql
SELECT regexp_extract(filename, '[^/]+$') AS file, idoctyp, mestyp
FROM sap_idoc_read_control('inbox/*.idoc', filename := true)
ORDER BY file;
```

## Next

- [2 · Dictionaries and segment trees](02-dictionaries.md): where the field names come from.
- [examples/](../../examples/): complete, self-checking scenarios.
