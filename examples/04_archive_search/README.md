# 04 · Searching an IDoc archive

Interfaces keep every file they exchanged, and support gets asked which IDocs came in, from
whom, and where a particular document is. `archive_search.sql` reads a mixed archive in one go:
SAP file ports in fixed width, a Unicode port's UTF-8 lines and a POS system's receipts.

- Every flat-file reader takes a path, a glob, or a `LIST` of globs, and detects each file's
  framing.
- `filename := true` adds the source file. `document_key` restarts in every file, so join on
  `(filename, document_key)`.
- An archive holds bad records. `typed := true` stops at the first date that isn't one and names
  the file and segment; `strict := false` reads such values as NULL instead.

```bash
scripts/run_examples.sh examples/04_archive_search/archive_search.sql   # after 02 and 03
```
