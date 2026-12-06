# 06 · Code pages

Who wrote an IDoc file decides how its bytes become characters:

| Producer | `encoding` |
|---|---|
| a non-Unicode SAP, or a file port with a single-byte code page such as 1100 | `'latin-1'` |
| Windows tools | `'cp1252'`: latin-1 except `0x80`–`0x9F`, where `€ ‚ „ … ‹ Ÿ` live |
| a Unicode SAP's file port in Unicode format: UTF-8, one record per line | `'utf-8'` (the default) |

In a Unicode SAP's file, widths count characters, so an umlaut is two bytes in one position.
erpl_idoc reads such lines by character, so the fields after an umlaut aren't shifted.

Reading single-byte text as UTF-8 (the default) stops the query with a hint. latin-1 and cp1252
accept every byte, so reading with the wrong one of those gives garbled names without an error;
check a known name when you choose.

```bash
scripts/run_examples.sh examples/06_code_pages/code_pages.sql
```
