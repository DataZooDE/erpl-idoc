# 2 · Dictionaries and segment trees

Two tables describe an IDoc type, and every typed operation uses them:

| | What it says | Used by |
|---|---|---|
| **segment dictionary** | each segment's fields: name, offset, length, SAP data type, decimals, mandatory | reading named or typed fields, encoding, decoding, validating values |
| **segment tree** | each segment's parent, level, how often it may occur, whether it is mandatory | numbering, validating the structure |

Both come from SAP once (see [From SAP](#from-sap) at the end) and are then plain files. Nothing
that reads, builds or checks IDocs needs SAP after that. The examples below use the files of two
types: FLIGHTBOOKING_CREATEFROMDAT01 and WPUBON01 (POS receipts).

## The segment tree

```sql
SELECT repeat('  ', hlevel - 1) || segnam AS segment, parseg, mandatory, occmin, occmax
FROM 'pos.structure.csv' ORDER BY nr;
```

For WPUBON01 (POS receipts), a receipt (`E1WPB01`) may occur any number of times per IDoc, its
lines (`E1WPB02`) up to 500 times per receipt, and a payment (`E1WPB06`) is mandatory. These are
the values SAP's own IDoc syntax check uses.

## The dictionary

```sql
SELECT segnam, field_name, "offset", length, datatype, decimals
FROM 'flight.dict.csv' WHERE segnam = 'E1BPSBONEW' ORDER BY field_pos;
```

A dictionary can be CSV, Parquet or JSON, or a table. Any relation with these columns works.

## Without SAP: write one by hand

For a segment you know from documentation, list the fields in order with their lengths.
`sap_idoc_dict_offsets` computes the offsets:

```sql
CREATE TABLE my_fields AS SELECT * FROM (VALUES
  ('ZORDER', 1, 'ORDERNO', 10, 'CHAR'),
  ('ZORDER', 2, 'ORDERDATE', 8, 'DATS'),
  ('ZORDER', 3, 'AMOUNT', 15, 'DEC')
) t(segnam, field_pos, field_name, length, datatype);

SELECT segnam, field_name, "offset", length FROM sap_idoc_dict_offsets('my_fields');
```

`sap_idoc_dict_validate` and `sap_idoc_structure_validate` report structural problems: overlapping
fields, fields past `SDATA`, unknown parents, cycles. An empty result means sound:

```sql
SELECT count(*) AS problems FROM sap_idoc_dict_validate('flight.dict.csv');
```

## From SAP

With `erpl_rfc` loaded and a secret for the system, the two table macros call SAP's
`IDOCTYPE_READ_COMPLETE`. Persist the result:

```sql
COPY (SELECT * FROM sap_idoc_dictionary(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01')))
  TO 'flight.dict.parquet';
COPY (SELECT * FROM sap_idoc_structure(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01')))
  TO 'flight.structure.parquet';
```

An extended type (one with customer segments) is `sap_idoc_params('BASIC_TYPE', cimtyp :=
'ZEXTENSION')`. The dictionary then holds the customer segments too, and the tree shows where they
hang.

## Next

[3 · Building IDocs](03-building-idocs.md).
