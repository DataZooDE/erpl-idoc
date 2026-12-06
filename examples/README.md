# Examples

Runnable scenarios that integration teams typically face with IDocs, each a SQL script that
**checks itself**. Every script prints a `PASS` line per check, and the first failure stops it
with `FAIL …`. They run like tests: `make examples` runs every offline one; `make examples_live`
runs the ones that talk to an SAP system.

| # | Scenario | What it shows | SAP needed |
|---|---|---|---|
| [01](01_read_basics/) | Reading an IDoc file | control record, segments, named and typed fields | no |
| [02](02_order_intake/) | Order intake from a trading partner's CSV | partner code lists, rejections with reasons, IDocs built from typed values, syntax check, a file for SAP's inbound port | no |
| [03](03_pos_receipts/) | POS receipts from store systems | many receipts with many lines and returns in WPUBON01 IDocs; the sales report and reconciliation built from them | no |
| [04](04_archive_search/) | Searching an IDoc archive | inventory of a folder of mixed files; finding a document by a business value or the partner's reference | no |
| [05](05_outbound_formats/) | Outbound to partners in other formats | the same IDocs as CSV, JSON and IDoc-XML; XML back to flat without loss | no |
| [06](06_code_pages/) | Code pages | files from non-Unicode SAP, Windows tools and Unicode file ports, read correctly | no |
| [live](live/) | The job against SAP | dictionary and segment tree from SAP; sending exactly once, with a crash and resend; monitoring status and messages incrementally | yes |

The offline examples use files under `test/fixtures/` (dictionaries and segment trees read from
an SAP system once) and `examples/data/` (a partner's CSV, a POS export). They write their
outputs next to themselves as `out_*` files, which git ignores. 02 and 03 write files that 04,
05 and the live examples read, so run them in order. `make examples` does that.

## Running

From the repository root, after `GEN=ninja make debug`:

```bash
make examples                                    # every offline example
scripts/run_examples.sh examples/02_order_intake/partner_csv_to_idoc.sql   # one
make examples_live                               # the live ones (needs erpl_rfc and the a4h trial)
```

With an installed extension, a script runs on its own:

```bash
duckdb -bail -cmd "LOAD erpl_idoc" < examples/01_read_basics/read_an_idoc.sql
```

The live examples also need `erpl_rfc`, a secret for the system (`CREATE SECRET … (TYPE
sap_rfc, …)`), and the SAP side prepared for the sender. `test/e2e/setup_a4h_idoc.sh` does that
on the a4h trial: logical system, inbound partner profile, and the flight that the bookings book on.
