# Bench: erpl-idoc at volume

Realistic scenarios at up to 1M IDocs, each step checked against an oracle that the generator
computes independently of erpl_idoc. Wall time and **peak memory** are measured and held to
budgets. The bench is the definition of done for the performance and memory work: a phase's red
commit sets a budget the code misses, and its green commit meets it.

```bash
GEN=ninja make release        # always measure release builds: debug timings are 50-100x off
make bench_data               # ~6.3 GB under build/bench/, ~45 s
make bench                    # every scenario; exit 1 when a step fails its oracle or budget
make bench SCEN=S2 STEP=validate
```

`make bench_data` passes `BENCH_S1`, `BENCH_S2` and `BENCH_S3` to the generators, so a smaller run
is e.g. `make bench_data BENCH_S2='--files 50000'`.

## Scenarios

| | Use case | Data | Steps (oracle) |
|---|---|---|---|
| S1 | POS chain: the tills' daily exports become one WPUBON01 IDoc per store and day (examples/03 at chain scale) | 50 stores × 30 days × 200 receipts: 1.5M receipt lines, 1,500 files, ~3.6M records | `build` (files written), `validate` (0 findings), `report` (revenue and payments per method equal the generator's Decimal totals) |
| S2 | Partner archive: 6 real IDoc types in `<type>/<partner>/<month>/`, 1% of the flight bookings damaged on purpose | 500,000 files, ~1M IDocs | `inventory` (IDocs per type), `search` (a passenger across the archive), `validate` (findings equal the planted damage exactly, as a multiset) |
| S3 | SAP file-port export: line-framed UTF-8, records as long as their segment, umlauts throughout | one file, 1M IDocs, 744 MB | `read`, `typed_parquet`, `decode_json` (counts), `roundtrip` (COPY back is byte-identical) |

The IDocs are generated from files that SAP wrote with real values, which validate clean:
`test/fixtures/flight.idoc`, `w43_utf8.idoc` and the clean types of `test/fixtures/idocs/`.
The generators vary DOCNUM, ARCKEY, partners and business values at known offsets
(`bench/idocfile.py`).

## How a step is measured

- Each step runs in a fresh `build/release/duckdb` process on the scenario's database file, with
  16 threads.
- Wall time, plus the peak RSS of that process (`wait4`).
- A step is killed past `BENCH_HARD_CAP_MB` (24 GB) or `BENCH_STEP_TIMEOUT` (1800 s), so a red
  baseline cannot take the machine down.
- Results are appended to `build/bench/report.tsv`.

Budgets are in `bench/budgets.json`. Every step has a memory budget of 2 GB, with one measured
exception: a step that stores millions of 1 KB records in a table (S1/build, S1/report) peaks near
4.5 GB at 16 threads because of DuckDB's parallel insert alone -- a plain
`CREATE TABLE t AS SELECT * FROM segments` (3.6M rows, no erpl_idoc function) measured 4.5 GB.
Those steps have 5 GB; fewer threads (`SET threads`) lower it. `S3/decoders_prep` only builds a
table for the next step and has no memory budget. Time budgets are set by the phase that improves
the step.

## Results

Release build, 32-core machine, `threads=16`.

| Step | Baseline (main 05abaef, 2026-12-08) | After |
|---|---|---|
| S1/build | 62.5 s, **14.5 GB** | 61 s, 4.7 GB (phase 4: encode 94 s -> 15 s, number 19.5 s/14 GB -> 4.4 s; the rest is DuckDB storing 3.6M 1 KB rows, see below); **38.5 s** with one grouped COPY for the 1,500 files (11 s, 0.9 GB, instead of 53 s) |
| S1/validate | killed past 24 GB (`main` mixes files across a glob; #58/#71) | **4.9 s, 319 MB** (streaming validate, phase 1) |
| S1/report | 17.8 s, 3.1 GB | 16.6 s, **1.0 GB** (phase 3: decode, then join -- as example 03 does) |
| S2/inventory | 2.9 s, 0.7 GB | |
| S2/search | 0.5 s, 0.2 GB | |
| S2/validate | fails: no `filename` column before #71; after #71 killed past 24 GB | **23.5 s, 315 MB** (phase 1) |
| S3/read | 3.3 s (225 MB/s), 84 MB | 0.70 s (phase 3b), **0.31 s**, 2.4 GB/s (phase 4: each line measured once) |
| S3/typed_parquet | 20.6 s, 0.3 GB | 5.7 s (phase 3), 1.45 s (phase 3b), **0.91 s** (phase 4) |
| S3/decode_json | 107.9 s, 0.5 GB | 17.2 s (phase 2), **9.6 s**, 1.6 GB (phase 3b, 8 threads) |
| S3/roundtrip | 29.3 s, 2.8 GB | 27 s, 96 MB (phase 3b: no sort needed), **7.2 s** (phase 4: each record measured once) |
| S3/decoders (added in phase 2) | 5.5 s | **0.97 s** (phase 2) |
| S3/read_long (added in phase 3) | 24.6 s | 5.1 s (phase 3), 1.2 s (phase 3b), **0.59 s** (phase 4) |

Two findings of the baseline beyond the plan:
- Line-framed UTF-8 files read about 7× slower than fixed-width ones: 225 MB/s against ~1.7 GB/s.
- The S1 build peaks at 14.5 GB: the encoders, `sap_idoc_number` and the tables the pipeline
  holds.
