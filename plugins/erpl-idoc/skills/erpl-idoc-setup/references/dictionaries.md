# Segment dictionaries and segment trees — reference

Two tables describe an IDoc type. Both are plain relations: a CSV, Parquet or JSON file, or a table or view.

| | Says | Used by |
|---|---|---|
| segment dictionary | each segment's fields: name, offset, width, SAP type, decimals, mandatory | `sap_idoc_read_segment`, `sap_idoc_read_fields`, `sap_idoc_decode*`, `sap_idoc_encode_segment`, `sap_idoc_to_xml`, `sap_idoc_xml_to_records`, value rules of `sap_idoc_validate`, `COPY … (dict …)` |
| segment tree | each segment's parent, level, occurrences, mandatory flag | `sap_idoc_number`, structure rules of `sap_idoc_validate` |

## Dictionary schema

| Column | Required | Meaning |
|---|---|---|
| `segnam` | yes | segment type (`E1BPSBONEW`), the lookup key; files hold it upper case |
| `field_pos` | yes | order of the field in the segment |
| `field_name` | yes | field name; `sap_idoc_read_segment` returns it lower-case as a column |
| `offset` | yes | 0-based start inside the 1000-character `SDATA` |
| `length` | yes | width in characters |
| `datatype` | yes for typing | ABAP type: `CHAR`, `NUMC`, `DATS`, `TIMS`, `DEC`, `CURR`, `QUAN`, `CUKY`, `UNIT`, `LANG`, … |
| `idoctyp`, `cimtyp`, `release`, `segdef` | informational | basic type, extension, release, segment definition (`E2BPSBONEW000`) |
| `data_element`, `description` | optional | DDIC data element and short text |
| `mandatory` | optional | the segment's mandatory flag, repeated on each of its fields |
| `decimals` | optional | decimal places of DEC/CURR/QUAN; without it they stay `VARCHAR` |

`offset` is a reserved word in DuckDB: quote it (`"offset"`) in your own SQL.

```sql
SELECT segnam, count(*) AS fields, max("offset" + length) AS sdata_used
FROM 'flight.dict.csv' GROUP BY segnam ORDER BY segnam;

SELECT segnam, field_name, datatype, length, decimals
FROM 'billing.dict.csv' WHERE datatype = 'DEC' AND decimals > 0 LIMIT 4;
```

## Typed mapping (`typed := true`)

| `datatype` | Column type |
|---|---|
| `DATS` | `DATE`; blank and `00000000` → NULL; year `0000` invalid |
| `TIMS` | `TIME`; blank → NULL; `000000` is midnight, `240000` invalid |
| `DEC`, `CURR`, `QUAN` | `DECIMAL(max(length, decimals+1), decimals)` when `decimals` is set; else `VARCHAR`; wider than 38 digits stays `VARCHAR` |
| `NUMC`, `CHAR`, everything else | `VARCHAR` (NUMC keeps leading zeros) |

DECIMAL text: explicit point (`1234.50`), optional sign, SAP's trailing minus (`5.000-`); no implied point (`5`
is `5.00`); exponents, thousands separators and extra fractional digits are invalid. An invalid value stops
the query naming field, value, segment, document and file; `strict := false` reads it as NULL.

## Segment tree schema

| Column | Meaning |
|---|---|
| `segnam` | segment type |
| `parseg` | parent segment; empty (or NULL from CSV) at the top level |
| `hlevel` | depth, 1 at the top; must be the parent's + 1 |
| `occmin`, `occmax` | how often under one instance of the parent; for a group head, how often the group repeats |
| `mandatory` | whether it (or its group) must occur |
| `nr` | SAP's order of the segments |
| `idoctyp`, `cimtyp` | basic type and extension; `sap_idoc_validate` needs both and compares them with each control record |
| `release`, `segdef` | informational |

```sql
SELECT repeat('  ', hlevel - 1) || segnam AS segment, coalesce(parseg, '') AS parseg, occmin, occmax, mandatory
FROM 'flight.structure.csv' ORDER BY nr;
```

`occmax` values like `999999999` mean "unbounded". For WPUBON01 a receipt (`E1WPB01`) may repeat freely, its
lines (`E1WPB02`) up to 500 times per receipt, and a payment (`E1WPB06`) is mandatory:

```sql
SELECT segnam, parseg, occmin, occmax, mandatory FROM 'pos.structure.csv'
WHERE segnam IN ('E1WPB01', 'E1WPB02', 'E1WPB06') ORDER BY nr;
```

## Adding a customer segment to a standard type

A Z-segment under a standard segment, without SAP: extend both relations with views. In SAP this would be an
extension type (`CIMTYP`); set `cimtyp` in the tree to the control record's `CIMTYP` when the files carry one.

```sql
CREATE TABLE z1_fields AS SELECT * FROM (VALUES
  ('Z1BOOKX', 1, 'LOYALTY_ID', 12, 'CHAR'),
  ('Z1BOOKX', 2, 'POINTS',      9, 'NUMC')
) t(segnam, field_pos, field_name, length, datatype);

CREATE VIEW flight_ext_dict AS
SELECT segnam, field_pos, field_name, "offset", length, datatype, decimals FROM 'flight.dict.csv'
UNION ALL
SELECT segnam, field_pos, field_name, "offset", length, datatype, NULL FROM sap_idoc_dict_offsets('z1_fields');

CREATE VIEW flight_ext_tree AS
SELECT idoctyp, coalesce(cimtyp, '') AS cimtyp, nr, segnam, coalesce(parseg, '') AS parseg,
       hlevel, occmin, occmax, mandatory
FROM 'flight.structure.csv'
UNION ALL
SELECT 'FLIGHTBOOKING_CREATEFROMDAT01', '', 5, 'Z1BOOKX', 'E1BPSBONEW', 3, 1, 1, false;

SELECT count(*) AS dict_problems FROM sap_idoc_dict_validate('flight_ext_dict');
SELECT count(*) AS tree_problems FROM sap_idoc_structure_validate('flight_ext_tree');
SELECT count(*) AS findings FROM sap_idoc_validate('flight.idoc', 'flight_ext_tree', 'flight_ext_dict');
```

## Problems the two validators report

| `sap_idoc_dict_validate` `problem` | Meaning |
|---|---|
| `offset<0 or length<=0` | impossible field |
| `field exceeds SDATA(1000)` | `offset + length > 1000` |
| `overlaps the previous field` | offsets wrong, often a hand-typed offset or a missing field |
| `duplicate field_pos in segment` | two fields in one position |

| `sap_idoc_structure_validate` `problem` | Meaning |
|---|---|
| `duplicate segment` | a segment listed twice |
| `unknown parent` | `parseg` names a segment not in the tree |
| `occmin > occmax` | impossible occurrence |
| `hlevel is not the parent's + 1` | level does not follow the parent |
| `parent cycle` | a segment is its own ancestor |

```sql
CREATE TABLE bad_dict AS SELECT * FROM (VALUES
  ('ZX', 1, 'A', 0, 10, 'CHAR'), ('ZX', 2, 'B', 5, 10, 'CHAR'), ('ZX', 3, 'C', 995, 10, 'CHAR')
) t(segnam, field_pos, field_name, "offset", length, datatype);
SELECT segnam, field_name, problem FROM sap_idoc_dict_validate('bad_dict');
```

## `sap_idoc_dict_from_fields`

Reshapes an `IDOCTYPE_READ_COMPLETE` `PT_FIELDS` list (from `sap_rfc_invoke` or another tool's export) into
dictionary rows. It sets `mandatory` to false and leaves `segdef` NULL; it has no `decimals` column.

```sql
SELECT UNNEST(sap_idoc_dict_from_fields(
  [{SEGMENTTYP: 'E1MARAM', FIELD_POS: '1', FIELDNAME: 'MATNR', BYTE_FIRST: '0', EXTLEN: '18',
    DATATYPE: 'CHAR', ROLLNAME: 'MATNR', DESCRP: 'Material number'}],
  'MATMAS05', '', '620'), recursive := true);
```

## From SAP and drift check (live)

`sap_idoc_dictionary` and `sap_idoc_structure` call `IDOCTYPE_READ_COMPLETE` through erpl_rfc;
`sap_idoc_dictionary` also reads each DEC/CURR/QUAN domain's decimals from `DD01L`. `sap_idoc_params(idoctyp,
cimtyp := '', version := '4')` builds the call's parameters.

```sql
COPY (SELECT * FROM sap_idoc_dictionary(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01'))) TO 'flight.dict.parquet';
COPY (SELECT * FROM sap_idoc_structure(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01'))) TO 'flight.structure.parquet';

-- what SAP says today against the kept file, both directions (no rows = no drift)
CREATE OR REPLACE TABLE dict_sap AS
SELECT segnam, field_name, "offset", length, datatype, decimals, mandatory
FROM sap_idoc_dictionary(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01'));
CREATE OR REPLACE TABLE dict_file AS
SELECT segnam, field_name, "offset", length, datatype, decimals, mandatory FROM 'flight.dict.csv';
(FROM dict_sap EXCEPT ALL FROM dict_file) UNION ALL (FROM dict_file EXCEPT ALL FROM dict_sap);
```
