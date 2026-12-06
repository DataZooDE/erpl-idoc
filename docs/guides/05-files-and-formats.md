# 5 · Files and formats

## Framing

An IDoc file is laid out in one of three ways. The readers detect which:

| Framing | What it is | Written by |
|---|---|---|
| fixed | records back to back: 524 characters for the control record, 1063 per data record | classic file ports, many middleware tools |
| `lf` / `crlf` | one record per line | SAP's file port (`TRANSFER … LENGTH SEGLEN + 63`), so a data record is only as long as its segment |
| IDoc-XML | `<IDOC BEGIN="1">…` | XML ports, B2B gateways |

```sql
SELECT segnam, length(sdata) AS sdata_chars FROM sap_idoc_read('sap_port_utf8.idoc');
```

A short line from a file port is padded to the full record, which is what the missing tail of
`SDATA` is. `framing := 'fixed' | 'lf' | 'crlf'` overrides the detection.

## Code pages

`encoding` says how bytes become characters: `'utf-8'` (the default), `'latin-1'`, `'cp1252'` or
`'ascii'`.

```sql
SELECT passname FROM sap_idoc_read_segment('flight_latin1.idoc', 'E1BPSBONEW', 'flight.dict.csv', encoding := 'cp1252');
```

- **A non-Unicode SAP**, or a file port with a single-byte code page, writes one byte per
  character: use `'latin-1'`. That is how SAP itself reads such bytes, so `0x80` is a control
  character, not `€`.
- **Windows tools** write cp1252, where `0x80`–`0x9F` are `€ ‚ „ … ‹ Ÿ` and the like.
- **A Unicode SAP's file port** writes UTF-8, one record per line, with widths counted in
  characters: an umlaut is two bytes but one position. Such lines are sliced by character, so the
  fields after an umlaut stay in place.

Reading with the wrong code page stops the query with a hint, rather than returning garbled text.

## IDoc-XML

```sql
SELECT left(xml, 60) AS xml_start FROM sap_idoc_to_xml('flight.idoc', 'flight.dict.csv');
```

`sap_idoc_xml_to_records(xml_path, dict)` goes the other way, to records that `COPY … (FORMAT
sap_idoc)` writes as a flat file. `sap_idoc_read_xml(path)` reads an XML IDoc generically, without
a dictionary.

## Many files, archives, remote stores

Every flat-file reader takes a path, a glob, or a list of globs, and reads in parallel, one thread
per file, in constant memory. `filename := true` adds the source. `document_key` numbers the IDocs
within each file, so join on `(filename, document_key)`:

```sql
SELECT regexp_extract(c.filename, '[^/]+$') AS file, c.document_key, c.idoctyp, count(*) AS segments
FROM sap_idoc_read_control('inbox/*.idoc', filename := true) c
JOIN sap_idoc_read('inbox/*.idoc', filename := true) s USING (filename, document_key)
GROUP BY ALL ORDER BY file;
```

Rows across files come in no particular order, as with `read_csv`. Add `ORDER BY` where order
matters.

Remote stores work through DuckDB's filesystems. Load `httpfs` (or the Azure or GCS extension)
and create a secret:

```sql
SELECT count(*) FROM sap_idoc_read_control('s3://my-bucket/idocs/2026/*.idoc');
```

## Damaged files

`lenient := true` reads the complete records of a truncated file and stops at the broken one,
instead of failing:

```sql
SELECT count(*) AS readable_records FROM sap_idoc_read_raw('flight.idoc', lenient := true);
```

With `typed := true`, a value that isn't what the dictionary says (a date `20301399`, letters in
NUMC) stops the query, naming the file, the segment and the field. `strict := false` reads such
values as NULL instead.

## Byte for byte

`sap_idoc_read_raw` returns each record's exact bytes, and `COPY (SELECT raw_record …) TO …
(FORMAT sap_idoc)` writes them back. A file read and written again is identical, byte for byte.
