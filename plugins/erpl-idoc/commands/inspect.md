---
description: Inspect an IDoc file, glob or folder — framing, code page, IDoc types and counts, partners, a segment sample, typed fields with a dictionary — and flag what looks wrong
argument-hint: "<file|glob> [dictionary]"
---

Inspect these IDoc files: $ARGUMENTS

Use the `erpl-idoc-read-files` skill (readers, archives), `erpl-idoc-formats-and-code-pages` (framing, encoding,
IDoc-XML) and `erpl-idoc-setup` (dictionaries).

**How to run SQL.** Use the DuckDB CLI the user works with (ask if unclear) with `-unsigned`, and feed a script
through stdin (`duckdb -unsigned <<'SQL' … SQL`). Never put several statements into one `duckdb -c` string. Start
every script with `LOAD erpl_idoc;` (once per host before that: `INSTALL erpl_idoc FROM community;`; skip both
for a development build with the extension linked in). This command reads files only; it needs no SAP
connection. Never print secrets. Put the user's path in place of `<path>` and their dictionary in place of
`<dict>`; a glob or a list (`['a.idoc', 'b.idoc']`) works wherever `<path>` stands, except for IDoc-XML (one file).

1. The bytes, per file: `SELECT regexp_extract(filename, '[^/]+$') AS file, size, hex(content[1:3]) AS head,
   CASE WHEN regexp_matches(hex(content[1:1200]), '^(..)*0D0A') THEN 'crlf' WHEN regexp_matches(hex(content[1:1200]),
   '^(..)*0A') THEN 'lf' ELSE 'fixed' END AS framing FROM read_blob('<path>');`. `head` `454449` (`EDI`) is a flat
   IDoc, `3C` (`<`) IDoc-XML (continue with `sap_idoc_read_xml('<path>')` and `sap_idoc_read_control`, one file at
   a time), `EFBBBF` a UTF-8 byte-order mark (skipped by the readers). `lf`/`crlf` files with short lines come
   from SAP's file port.
2. Code page: `SELECT count(*) FROM sap_idoc_read('<path>');`. The error `IDoc text is not valid UTF-8` means a
   single-byte file: `encoding := 'latin-1'` for a non-Unicode SAP, `'cp1252'` for Windows tools (bytes
   0x80-0x9F are `€`, `Ÿ` …). Use that `encoding` in every later step and check one known name.
   A reader error naming a file and a byte (the file ends inside a record, or a record is misaligned) means a
   damaged file: count the readable records with `lenient := true` and hand over to `/erpl-idoc:validate`.
3. Types and counts: `SELECT idoctyp, cimtyp, mestyp, count(*) AS idocs, count(DISTINCT filename) AS files,
   min(credat) AS first, max(credat) AS last FROM sap_idoc_read_control('<path>', filename := true) GROUP BY ALL
   ORDER BY idocs DESC;`
4. Partners and envelope: `SELECT sndprt || ':' || sndprn AS sender, sndpor, rcvprt || ':' || rcvprn AS receiver,
   rcvpor, direct, status, count(*) AS idocs, count(*) FILTER (WHERE arckey <> '') AS with_arckey FROM
   sap_idoc_read_control('<path>', filename := true) GROUP BY ALL;`. `status` in a file is the sender's status
   (for example 30 or 03 from SAP's outbound side), not a receiver's verdict.
5. A segment sample: `SELECT segnam, count(*) AS records, any_value(left(sdata, 60)) AS sample FROM
   sap_idoc_read('<path>', filename := true) GROUP BY segnam ORDER BY min(segnum);`. Large folder: put
   `LIMIT` on a single file first.
6. With a dictionary only: named fields, `SELECT segnam, field_name, value FROM sap_idoc_read_fields('<path>',
   '<dict>') WHERE value <> '' LIMIT 40;`, and the segments it does not describe: `SELECT DISTINCT segnam FROM
   sap_idoc_read('<path>') EXCEPT SELECT segnam FROM '<dict>';`. For one segment typed, `SELECT * FROM
   sap_idoc_read_segment('<path>', '<segment>', '<dict>', typed := true, strict := false) LIMIT 20;` and count the
   NULL dates or amounts that `strict := false` produced. Check that the dictionary's `idoctyp` matches step 3.
7. Report a table — what, finding, next step — covering framing, code page, types and counts, partners, segments,
   fields. List as suspicious: several IDoc types or senders in one file, a reader error or a needed
   `lenient`, a single-byte code page, an empty `arckey`, segments the dictionary does not know, NULLs from
   `strict := false`, an IDoc type the dictionary is not for, sender = receiver or `direct` 1 (outbound) in
   what should be inbound files, and SDATA that starts with its own segment name (placeholder or test data,
   not business values). For anything suspicious offer
   `/erpl-idoc:validate <path> <structure> <dict>`; for a missing dictionary point to `erpl-idoc-setup`.
