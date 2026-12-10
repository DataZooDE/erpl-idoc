---
description: Validate IDoc files against the type's segment tree and dictionary, group the findings by rule, and say how to fix each before SAP rejects the IDocs
argument-hint: "<file|glob> <segment tree> <dictionary>"
---

Validate these IDocs: $ARGUMENTS

Use the `erpl-idoc-validate-and-repair` skill (every rule, its cause and its fix; damaged files; repair by
rewrite) and `erpl-idoc-setup` when the segment tree or dictionary is missing or doubtful.

**How to run SQL.** Use the DuckDB CLI the user works with (ask if unclear) with `-unsigned`, and feed a script
through stdin (`duckdb -unsigned <<'SQL' … SQL`). Never put several statements into one `duckdb -c` string. Start
every script with `LOAD erpl_idoc;` (once per host before that: `INSTALL erpl_idoc FROM community;`; skip both
for a development build with the extension linked in). Validation is offline; it needs no SAP connection. Never
print secrets. Put the user's arguments in place of `<path>`, `<structure>` and `<dict>`. Missing tree or
dictionary: ask for them; with SAP access they come from `sap_idoc_structure` / `sap_idoc_dictionary`
(`erpl-idoc-setup`).

1. The inputs are sound: `SELECT * FROM sap_idoc_dict_validate('<dict>');` and `SELECT * FROM
   sap_idoc_structure_validate('<structure>');` must return no rows. Then the type: `SELECT DISTINCT idoctyp,
   cimtyp FROM sap_idoc_read_control('<path>');` against `SELECT DISTINCT idoctyp, cimtyp FROM '<dict>';`. A
   different type is not a finding to fix, it is the wrong dictionary.
2. Validate: `CREATE TABLE findings AS SELECT * FROM sap_idoc_validate('<path>', '<structure>', '<dict>');`. A query
   error instead of rows (it names a file and a byte, or says `not valid UTF-8`) means the file cannot be read as
   records at all: find the file (validate file by file), see the damaged-files section of
   `erpl-idoc-validate-and-repair`, or pass the code page (`erpl-idoc-formats-and-code-pages`). IDoc-XML: first
   `CREATE TABLE recs AS SELECT * FROM sap_idoc_xml_to_records('<path>', '<dict>');`, then validate `'recs'`.
3. Grouped by rule: `SELECT rule, severity, count(*) AS findings, count(DISTINCT (filename, document_key)) AS idocs,
   any_value(segnam) AS segment, any_value(field_name) AS field, any_value(message) AS example FROM findings GROUP BY
   ALL ORDER BY severity, findings DESC;` and the clean share: `SELECT count(*) AS idocs, count(*) FILTER (WHERE
   (filename, document_key) NOT IN (SELECT (filename, document_key) FROM findings)) AS clean FROM
   sap_idoc_read_control('<path>', filename := true);`.
4. Detail for the top rules: `SELECT regexp_extract(filename, '[^/]+$') AS file, document_key, segnum, segnam,
   field_name, message FROM findings WHERE rule = '<rule>' ORDER BY ALL LIMIT 20;`.
5. Map each rule to its cause and fix from `erpl-idoc-validate-and-repair`. In short:
   structure rules (`unknown_segment`, `wrong_parent`, `wrong_hlevel`, `too_many`, `mandatory_missing`,
   `segnum_not_canonical`) mean the IDoc does not follow the tree: rebuild the numbering with `sap_idoc_number`,
   add or remove segments, or check for an extension (`cimtyp`); envelope rules (`docnum_mismatch`,
   `mandt_mismatch`, `idoctyp_mismatch`, `cimtyp_mismatch`, `no_control_record`, `duplicate_control_record`,
   `no_data_records`) mean the control and data records do not belong together; value rules (`numc_invalid`,
   `dats_invalid`, `tims_invalid`, `dec_invalid`) are bad field values, and `data_outside_fields` with value
   errors in the same segment usually means shifted data (another release's dictionary, or multi-byte text in a
   fixed-width file). Many rules at once in every IDoc point to the wrong dictionary, not to bad data.
6. Report a table — rule, severity, IDocs affected, example, fix — then the verdict: sound (no rows), sendable
   after fixes, or the wrong inputs. `no_data_records` is a warning. Business checks ("does the flight exist?")
   are not part of validation; offer them as SQL joins. For a repaired file offer to re-run this command, then
   `erpl-idoc-send-and-monitor`.
