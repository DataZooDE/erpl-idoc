# 06 · Code pages

Who wrote an IDoc file decides how its bytes become characters:

| Producer | `encoding` |
|---|---|
| a non-Unicode SAP, or a file port with a single-byte code page such as 1100 | `'latin-1'` |
| Windows tools | `'cp1252'`: latin-1 except `0x80`–`0x9F`, where `€ ‚ „ … ‹ Ÿ` live |
| a Unicode SAP's file port in Unicode format: UTF-8, one record per line | `'utf-8'` (the default) |

In a Unicode SAP's file, widths count characters, so an umlaut is two bytes in one position.
erpl_idoc reads such lines by character, so the fields after an umlaut aren't shifted. Reading
with the wrong encoding stops the query with a hint, rather than returning garbled names.

```bash
scripts/run_examples.sh examples/06_code_pages/code_pages.sql
```
