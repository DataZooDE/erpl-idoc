# 5 · Files and formats

## Framing

An IDoc file is laid out in one of three ways. The readers detect which:

| Framing | What it is | Written by |
|---|---|---|
| fixed | records back to back: 524 bytes for the control record, 1063 per data record | classic file ports, many middleware tools |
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

Choose the code page for the file's producer. Reading single-byte text as `'utf-8'` (the
default) or `'ascii'` stops the query with a hint. `'latin-1'` and `'cp1252'`, though, accept every
byte, so reading with the wrong one of those gives wrong characters, not an error: `Müller` from a
UTF-8 file read as latin-1 comes out `MÃ¼ller`. Check one known name when you settle on a code page
for a partner's files.

One case cannot be told apart: a line of exactly 1063 bytes with multi-byte characters in it is
read as a line in byte widths, so the fields after the first umlaut shift. That happens only when
the characters missing from a short segment are made up exactly by multi-byte ones; check a known
field when a partner's file port writes UTF-8.

A UTF-8 byte-order mark (BOM) at the start of a file, as some Windows tools write, is skipped.
So are blank lines in a file with one record per line.

## IDoc-XML

```sql
SELECT left(xml, 60) AS xml_start FROM sap_idoc_to_xml('flight.idoc', 'flight.dict.csv');
```

`sap_idoc_xml_to_records(xml_path, dict)` goes the other way, to records that `COPY … (FORMAT
sap_idoc)` writes as a flat file. `sap_idoc_read_xml(path)` reads an XML IDoc generically, without
a dictionary.

## Many files, archives, remote stores

Every flat-file reader takes a path, a glob, or a list of globs, and reads in parallel in constant
memory: one thread per file, and several for a large file (see `erpl_idoc_split_size` in the
[README](../../README.md#reading)). `filename := true` adds the source. `document_key` numbers the IDocs
within each file, so join on `(filename, document_key)`:

```sql
SELECT regexp_extract(c.filename, '[^/]+$') AS file, c.document_key, c.idoctyp, count(*) AS segments
FROM sap_idoc_read_control('inbox/*.idoc', filename := true) c
JOIN sap_idoc_read('inbox/*.idoc', filename := true) s USING (filename, document_key)
GROUP BY ALL ORDER BY file;
```

The readers keep the order of the files and of their records, so a `COPY` or `CREATE TABLE AS`
keeps it too (unless `SET preserve_insertion_order = false`). A query with joins or aggregates
needs its own `ORDER BY`.

Remote stores work through DuckDB's filesystems. Load `httpfs` (or the Azure or GCS extension)
and create a secret:

```sql
SELECT count(*) FROM sap_idoc_read_control('s3://my-bucket/idocs/2026/*.idoc');
```

## Damaged files

A damaged **fixed-width** file stops the query with an error naming the file and the byte where
the damage is: the file ends inside a record (truncated), or a record is neither a control record
nor a data record (a byte missing or extra before it, so everything after would be read shifted).
`lenient := true` instead reads the records up to the damage:

```sql
SELECT count(*) AS complete_records FROM sap_idoc_read_raw('truncated.idoc', lenient := true);
```

What `lenient` cannot do:
- **Tell you that the last IDoc lost segments.** An IDoc cut after a complete record comes back
  looking whole. Compare the record count with what the sender reported.
- **Recover the records after a byte missing or added mid-file.** Everything after the damage is
  shifted; `lenient` stops there, so the IDocs after it are not read at all.
- **Recognise a cut final line in a line-framed file.** The file port's short lines are padded to
  a full record, so a final line cut in the middle, with no line break after it, reads like a short
  record: its missing fields come back blank. A file the sender wrote completely ends in a line
  break.

With `typed := true`, a date, time or decimal that isn't what the dictionary says (`20300231`,
`12.5x`) stops the query, naming the file, the segment and the field. `strict := false` reads such
values as NULL instead. NUMC fields are read as text, so letters in a NUMC field are not an error
when reading: `sap_idoc_validate` reports them (`numc_invalid`).

## Byte for byte

`sap_idoc_read_raw` returns each record's exact bytes, and `COPY (SELECT raw_record …) TO …
(FORMAT sap_idoc)` writes them back. A fixed-width file read and written again is identical, byte
for byte. A line-framed file needs the same `framing` on the way out, and a file port's
segment-length lines also the `dict`, to come back identical.
