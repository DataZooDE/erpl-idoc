---
name: erpl-idoc-setup
description: >
  Setting up erpl_idoc and the files every typed IDoc operation needs: INSTALL erpl_idoc FROM community, which
  sap_idoc_* function serves which task, the file-vs-table argument rule (.csv/.parquet/.json/.idoc/glob/'./path'
  are files, anything else a table or view), segment dictionaries and segment trees from SAP
  (sap_idoc_dictionary(sap_idoc_params(idoctyp, cimtyp := …)), sap_idoc_structure) or by hand
  (sap_idoc_dict_offsets), checking them with sap_idoc_dict_validate and sap_idoc_structure_validate,
  sap_idoc_dict_from_fields, and when erpl_rfc plus a sap_rfc secret are needed. Use when someone starts with
  IDocs in DuckDB, asks "where do the field names come from", has an IDoc type or a Z-extension without a
  dictionary, or gets "dictionary has no fields for segment", "is not a file path, a valid table/view name",
  "No extension found that is capable of reading the file", "Referenced column idoctyp not found" or
  "Table Function with name sap_rfc_invoke does not exist". For reading files use erpl-idoc-read-files;
  for building IDocs erpl-idoc-build-outbound; for sending erpl-idoc-send-and-monitor.
user-invocable: false
---

# erpl-idoc — Setup, Routing and Dictionaries Cheat Sheet

`erpl_idoc` reads, builds, validates and converts SAP IDoc files offline, in SQL. Only sending, monitoring
and fetching a type's dictionary from SAP need a live system, through the separate `erpl_rfc` extension.
Almost everything typed needs two small tables per IDoc type, the **segment dictionary** (fields) and the
**segment tree** (parents, levels, occurrences): get them once, keep them as files.

## Critical gotchas

1. **Two extensions, two sources.** `INSTALL erpl_idoc FROM community` is all that reading, building,
   validating and converting need. Dictionaries from SAP, sending and monitoring also need `erpl`
   from `https://get.erpl.io` (unsigned, so `duckdb -unsigned`) and a `sap_rfc` secret. Without it,
   `sap_idoc_dictionary` fails with "Table Function with name sap_rfc_invoke does not exist".
2. **An argument is a file or a table by its spelling.** A dictionary, a segment tree or a records relation
   is a **file** when it ends in `.csv`, `.csv.gz`, `.tsv`, `.parquet` or `.json` (any case) or, for records,
   `.idoc`, `.txt`, `.dat`, a glob, or any path with a directory. Anything else is a **table or view name**.
   A records argument that starts with `(` or ends with `)` is a **query**, checked first, so
   `'(SELECT * FROM sap_idoc_read_raw(''inbox/po.idoc''))'` works although it holds a `/`.
   So a partner's `po.edi` passed to `sap_idoc_validate` is looked up as something else and fails; write
   `'./po.edi'`. The readers (`sap_idoc_read*`) take any path.
3. **The dictionary is per IDoc type, release and extension.** A segment the dictionary does not know makes
   `sap_idoc_read_segment` fail ("dictionary has no fields for segment"), `sap_idoc_read_fields` return it as
   one row with `field_name` NULL, and `sap_idoc_to_xml` refuse it. An extended type (`CIMTYP`) needs the
   dictionary read with `cimtyp :=`, which adds the customer segments.
4. **`decimals` is what makes amounts `DECIMAL`.** `typed := true` turns DEC/CURR/QUAN into `DECIMAL` only
   when the dictionary has `decimals` for the field; otherwise it stays `VARCHAR`. A dictionary from
   `sap_idoc_dictionary` fills it from the domain; a hand-made one must set it.
5. **A hand-made segment tree needs `idoctyp` and `cimtyp` for validation.** `sap_idoc_number` needs only
   `segnam, parseg, hlevel` (plus `occmin, occmax, mandatory, nr`), but `sap_idoc_validate` compares the
   tree's `idoctyp`/`cimtyp` with every control record (`idoctyp_mismatch`, `cimtyp_mismatch`) and fails to
   bind without them. Use `''` as `cimtyp` for a basic type.
6. **CSV reads an empty `parseg` as NULL.** Top-level segments then carry NULL instead of `''`; the functions
   cope, but compare trees with `coalesce(parseg, '')`.
7. **`sap_idoc_dict_from_fields` is a reshaper, not a full dictionary.** It turns a raw
   `IDOCTYPE_READ_COMPLETE` field list into dictionary rows with `mandatory = false`, no `segdef` and no
   `decimals`. Prefer `sap_idoc_dictionary`, which adds all three.
8. **The SAP-side macros take constants.** `sap_idoc_params(...)` and `sap_idoc_sap_filter(...)` must fold to a
   constant when the query is bound: literals or `getvariable(...)`, not a column or subquery.

## Install and check

```text
INSTALL erpl_idoc FROM community;
LOAD erpl_idoc;
-- only for dictionaries from SAP, sending and monitoring (see erpl's erpl-setup skill):
INSTALL erpl FROM 'https://get.erpl.io';   -- needs duckdb -unsigned
LOAD erpl;
CREATE SECRET my_sap (TYPE sap_rfc, ASHOST 'sap.example.com', SYSNR '00', CLIENT '100',
                      USER 'RFC_USER', PASSWD '...', LANG 'EN');
```

erpl_idoc is built for DuckDB v2.0.1 and v1.5.6. For the `erpl` install, secrets and logon errors, use
erpl's `erpl-setup` skill (`/plugin marketplace add DataZooDE/erpl` → `/plugin install erpl@erpl`).

```sql
SELECT sap_idoc_version('loaded') AS ok;
SELECT function_name, description FROM duckdb_functions()
WHERE function_name LIKE 'sap_idoc_%' ORDER BY function_name;
SELECT name, value FROM duckdb_settings() WHERE name LIKE 'erpl_idoc_%';
```

## Which function for which task

| Task ("the user says…") | Function(s) | Skill |
|---|---|---|
| "What is in this file / folder?" | `sap_idoc_read_control`, `sap_idoc_read`, `sap_idoc_read_segment`, `sap_idoc_read_fields` | `erpl-idoc-read-files` |
| Records already in a table (queue, SAP, built in SQL) | `sap_idoc_decode_fields`, `sap_idoc_decode`, `sap_idoc_control_fields` | `erpl-idoc-read-files` |
| "Turn this CSV / these rows into IDocs" | `sap_idoc_encode_segment`, `sap_idoc_number`, `sap_idoc_encode_data_record`, `sap_idoc_encode_control`, `COPY … (FORMAT sap_idoc)` | `erpl-idoc-build-outbound` |
| "SAP rejected it / status 51 / is it sound?" | `sap_idoc_validate`, `lenient := true` | `erpl-idoc-validate-and-repair` |
| Flat ⇄ IDoc-XML, umlauts, latin-1, Windows files | `sap_idoc_to_xml`, `sap_idoc_xml_to_records`, `sap_idoc_read_xml`, `encoding :=` | `erpl-idoc-formats-and-code-pages` |
| Send into SAP exactly once, read status back | `sap_idoc_send_records`, `sap_idoc_sap_control`, `sap_idoc_sap_status`, `sap_idoc_sap_records` | `erpl-idoc-send-and-monitor` |
| Nightly folder job, volume, memory | settings `erpl_idoc_split_size`, `erpl_idoc_copy_sort_memory` | `erpl-idoc-pipelines` |
| Field names and types of a type | `sap_idoc_dictionary`, `sap_idoc_structure`, `sap_idoc_dict_offsets` | this skill |

## Look at a dictionary and a segment tree

```sql
-- the segment tree, indented as WE30 shows it
SELECT repeat('  ', hlevel - 1) || segnam AS segment, parseg, mandatory, occmin, occmax
FROM 'pos.structure.csv' ORDER BY nr;

-- one segment's fields: name, 0-based offset into SDATA, width, SAP type
SELECT field_name, "offset", length, datatype, decimals
FROM 'flight.dict.csv' WHERE segnam = 'E1BPSBONEW' ORDER BY field_pos;

-- does the dictionary describe every segment in the file? (no rows = yes)
SELECT DISTINCT segnam FROM sap_idoc_read('flight.idoc')
EXCEPT SELECT segnam FROM 'flight.dict.csv';
```

The dictionary columns are `idoctyp, cimtyp, release, segnam, segdef, field_pos, field_name, offset, length,
datatype` plus the optional `data_element, description, mandatory, decimals`; names are case-insensitive and
`segnam` is the lookup key. CSV, Parquet, JSON or any table or view works. Full schemas, the typed mapping and
more recipes are in [references/dictionaries.md](references/dictionaries.md).

## A dictionary and tree by hand (no SAP)

List the fields in order with their widths; `sap_idoc_dict_offsets` computes the offsets.

```sql
CREATE TABLE my_fields AS SELECT * FROM (VALUES
  ('ZORDER',   1, 'ORDERNO',   10, 'CHAR'),
  ('ZORDER',   2, 'ORDERDATE',  8, 'DATS'),
  ('ZORDER',   3, 'AMOUNT',    15, 'DEC'),
  ('ZORDITEM', 1, 'MATNR',     18, 'CHAR'),
  ('ZORDITEM', 2, 'QTY',       13, 'QUAN')
) t(segnam, field_pos, field_name, length, datatype);

-- keep the offsets, and give the amounts their decimals (gotcha 4)
CREATE TABLE my_dict AS
SELECT *, CASE field_name WHEN 'AMOUNT' THEN 2 WHEN 'QTY' THEN 3 END AS decimals
FROM sap_idoc_dict_offsets('my_fields');

CREATE TABLE my_tree AS SELECT * FROM (VALUES
  ('ZORDERS01', '', 1, 'ZORDER',   '',       1, 1, 1,   true),
  ('ZORDERS01', '', 2, 'ZORDITEM', 'ZORDER', 2, 1, 999, true)
) t(idoctyp, cimtyp, nr, segnam, parseg, hlevel, occmin, occmax, mandatory);

-- both checks return no rows when sound
SELECT * FROM sap_idoc_dict_validate('my_dict');
SELECT * FROM sap_idoc_structure_validate('my_tree');
```

`sap_idoc_dict_validate` reports `offset<0 or length<=0`, `field exceeds SDATA(1000)`, `overlaps the previous
field` and `duplicate field_pos in segment`; `sap_idoc_structure_validate` reports `duplicate segment`,
`unknown parent`, `occmin > occmax`, `hlevel is not the parent's + 1` and `parent cycle`. Persist with
`COPY my_dict TO 'zorders01.dict.parquet'`.

## When it fails

| Error / symptom | Cause | Fix |
|---|---|---|
| `dictionary has no fields for segment 'X'` | wrong type's dictionary, or an extension segment missing | dictionary for the file's `idoctyp`/`cimtyp` (gotcha 3) |
| `dictionary 'x' is not a file path, a valid table/view name, …` | a name that is neither (spaces, `;`) | a file with a known extension, or a table name |
| `No extension found that is capable of reading the file "po.edi"` | records argument without a known extension or directory | `'./po.edi'` (gotcha 2) |
| `Catalog Error: Table with name … does not exist` | meant a file, but the extension is unknown or mistyped | check the spelling; use a known extension |
| `No files found that match the pattern` | the file does not exist (paths are case-sensitive on Linux) | check the path relative to DuckDB's working directory |
| `cannot read the structure: … "idoctyp" not found` | hand-made tree without `idoctyp`/`cimtyp` | add both columns (gotcha 5) |
| typed amounts come back `VARCHAR` | `decimals` missing in the dictionary | fill `decimals`, or read the dictionary from SAP |
| `Table Function with name sap_rfc_invoke does not exist!` | `erpl` not loaded | install and `LOAD erpl`, create a secret |
| An error from SAP's `IDOCTYPE_READ_COMPLETE` | type or extension name unknown on that system | check the names in WE30 / WE31 there |

## From SAP (live)

With `erpl` loaded and a secret, read the two tables once and keep them as Parquet; nothing after that needs
SAP. An extended type is `sap_idoc_params('BASIC_TYPE', cimtyp := 'ZEXTENSION')`.

```sql
COPY (SELECT * FROM sap_idoc_dictionary(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01')))
  TO 'flight.dict.parquet';
COPY (SELECT * FROM sap_idoc_structure(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01')))
  TO 'flight.structure.parquet';
SELECT count(*) AS problems FROM sap_idoc_dict_validate('flight.dict.parquet');
```

Re-read after an SAP upgrade or a change to the extension, and compare with the kept file (drift check in the
reference).

## Related

- `erpl-idoc-read-files`: read files with the dictionary.
- `erpl-idoc-build-outbound`: encode, number and write IDocs with dictionary and tree.
- `erpl-idoc-validate-and-repair`: validate IDocs against the tree.
- `erpl-idoc-send-and-monitor`: the live side.
- erpl's `erpl-setup` and `erpl-rfc-functions` for the RFC connection itself.
