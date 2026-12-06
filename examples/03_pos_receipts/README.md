# 03 · POS receipts from store systems

Stores export a day's sales (`examples/data/pos_export.csv`): one line per receipt line, with
the article's EAN, quantity (negative for a return), unit price and payment method. SAP Retail
takes them as **WPUBON01** IDocs: one per store and day, holding every receipt (`E1WPB01`) with
its lines (`E1WPB02`), each line's price (`E1WPB03`) and the payment (`E1WPB06`).

- `1_receipts_to_idoc.sql` builds the IDocs. A day with multi-line receipts and a return is valid:
  the type allows up to 500 lines per receipt and any number of receipts per IDoc. A receipt
  that lost its payment is caught as `mandatory_missing`.
- `2_sales_from_idocs.sql` is the other direction, the report a back office builds from such
  files:
  - sales per store and article, with the return deducted;
  - payments by method;
  - a reconciliation that every receipt's lines add up to its payment.

  It follows the segment tree through `psgnum`, and `sap_idoc_decode` turns each segment's
  `SDATA` into named fields. Across several files, every join uses `(filename, document_key)`:
  `document_key` restarts in every file.

WPUBON01 keeps quantities and amounts as text. The scripts format amounts with `printf('%.2f')`,
because a DOUBLE would carry float noise into the file, and read quantities back as DECIMAL, so
weighed goods (0.875 kg) are not rounded.

```bash
scripts/run_examples.sh examples/03_pos_receipts/1_receipts_to_idoc.sql examples/03_pos_receipts/2_sales_from_idocs.sql
```
