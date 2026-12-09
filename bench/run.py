"""Run the bench scenarios against the release build: every step in a fresh DuckDB process, its
wall time and peak RSS measured, its result checked against the generator's oracle, its budget
enforced. Exit code 1 when any step fails its oracle or exceeds its budget.

  python3 bench/run.py                 all scenarios (data must have been generated)
  python3 bench/run.py S2              one scenario
  python3 bench/run.py S2 validate     one step

Budgets: bench/budgets.json, per "S<n>/<step>": max_rss_mb, max_seconds (null = record only).
A step is killed when its RSS passes HARD_CAP_MB (protects the machine during a red baseline).
Report: build/bench/report.tsv (appended)."""

import json
import os
import shutil
import subprocess
import sys
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DUCKDB = os.path.join(ROOT, "build/release/duckdb")
EXT = os.path.join(ROOT, "build/release/extension/erpl_idoc/erpl_idoc.duckdb_extension")
HARD_CAP_MB = int(os.environ.get("BENCH_HARD_CAP_MB", 24 * 1024))
STEP_TIMEOUT = int(os.environ.get("BENCH_STEP_TIMEOUT", 1800))
THREADS = int(os.environ.get("BENCH_THREADS", 16))
# DuckDB's buffer pool caches up to 80% of RAM by default: without a limit, peak RSS measures cache,
# not need. With it, a step passes its 2 GB memory budget only if it really runs in that much.
MEMORY_LIMIT = os.environ.get("BENCH_MEMORY_LIMIT", "1536MB")
# extra SQL run before every step, e.g. BENCH_EXTRA_SQL="SET erpl_idoc_split_bytes=0;" to compare
EXTRA_SQL = os.environ.get("BENCH_EXTRA_SQL", "")


def oracle(s):
    return json.load(open(os.path.join(ROOT, f"build/bench/{s}/oracle.json")))


def files_equal(a, b):
    with open(a, "rb") as fa, open(b, "rb") as fb:
        while True:
            x, y = fa.read(1 << 20), fb.read(1 << 20)
            if x != y:
                return False
            if not x:
                return True


# scenario -> [(step, sql file, expected value from the oracle, extra check)]
SCENARIOS = {
    "S1": [
        ("build", "s1_build.sql", lambda o: str(o["files"]), None),
        ("validate", "s1_validate.sql", lambda o: "0", None),
        ("onefile", "s1_onefile.sql", lambda o: str(o["files"]), None),
        ("report", "s1_report.sql",
         lambda o: o["revenue"] + " " + " ".join(f"{k}={v}" for k, v in sorted(o["per_method"].items())), None),
    ],
    "S2": [
        ("inventory", "s2_inventory.sql",
         lambda o: " ".join(f"{k}={v}" for k, v in sorted(o["per_type"].items())), None),
        ("search", "s2_search.sql", lambda o: str(o["needle_idocs"]), None),
        ("validate", "s2_validate.sql", lambda o: f"0 0 {o['findings']}", None),
    ],
    "S3": [
        ("read", "s3_read.sql", lambda o: str(o["records"]), None),
        ("read_long", "s3_read_long.sql", lambda o: f"{2 * o['idocs']} {o['idocs']}", None),
        ("typed_parquet", "s3_typed_parquet.sql",
         lambda o: f"{o['idocs']} {o['per_name']['Müller, Jörg']}", None),
        ("decode_json", "s3_decode_json.sql", lambda o: str(12 * o["idocs"]), None),
        ("decoders_prep", "s3_decoders_prep.sql", lambda o: str(o["records"]), None),
        ("decoders", "s3_decoders.sql", lambda o: f"{o['idocs']} {2 * o['idocs']} {o['idocs']}", None),
        ("roundtrip", "s3_roundtrip.sql", lambda o: "written",
         lambda d: files_equal(os.path.join(d, "export.idoc"), os.path.join(d, "roundtrip.idoc"))),
        ("xml_read", "s3_xml_read.sql", lambda o: f"{o['idocs']} {o['per_name']['Müller, Jörg']}", None),
        ("xml_records", "s3_xml_records.sql", lambda o: f"{o['idocs']} {o['per_name']['Müller, Jörg']}", None),
    ],
}


def run_step(scen, step, sql_file):
    d = f"build/bench/{scen.lower()}"
    sql = open(os.path.join(ROOT, "bench/scenarios", sql_file), encoding="utf-8").read().replace("{D}", d)
    script = (f"LOAD '{EXT}';\nLOAD json;\nSET threads={THREADS};\nSET memory_limit='{MEMORY_LIMIT}';\n"
              f"SET temp_directory='{d}/tmp';\n{EXTRA_SQL}\n.mode list\n.headers off\n{sql}")
    env = dict(os.environ, DATAZOO_DISABLE_TELEMETRY="1")
    db = os.path.join(d, "bench.duckdb")
    start = time.monotonic()
    p = subprocess.Popen([DUCKDB, "-unsigned", "-bail", db], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True, cwd=ROOT, env=env)
    killed = []

    def watchdog():
        while p.poll() is None:
            try:
                for line in open(f"/proc/{p.pid}/status"):
                    if line.startswith("VmRSS:") and int(line.split()[1]) // 1024 > HARD_CAP_MB:
                        killed.append(f"RSS over the hard cap of {HARD_CAP_MB} MB")
                        p.kill()
            except OSError:
                return
            if time.monotonic() - start > STEP_TIMEOUT:
                killed.append(f"timeout after {STEP_TIMEOUT} s")
                p.kill()
            time.sleep(0.2)

    threading.Thread(target=watchdog, daemon=True).start()
    p.stdin.write(script)
    p.stdin.close()
    out = p.stdout.read()
    _, status, usage = os.wait4(p.pid, 0)
    p.returncode = os.waitstatus_to_exitcode(status)
    seconds = time.monotonic() - start
    rss_mb = usage.ru_maxrss // 1024
    check = [l.split("|", 1)[1] for l in out.splitlines() if l.startswith("CHECK|")]
    error = killed[0] if killed else (None if p.returncode == 0 else out.strip().splitlines()[-1][:300])
    return seconds, rss_mb, (check[-1] if check else None), error


def main():
    want_s = sys.argv[1] if len(sys.argv) > 1 else None
    want_step = sys.argv[2] if len(sys.argv) > 2 else None
    budgets = json.load(open(os.path.join(ROOT, "bench/budgets.json")))
    os.makedirs(os.path.join(ROOT, "build/bench"), exist_ok=True)
    report = open(os.path.join(ROOT, "build/bench/report.tsv"), "a")
    ok = True
    for scen, steps in SCENARIOS.items():
        if want_s and scen != want_s:
            continue
        d = os.path.join(ROOT, f"build/bench/{scen.lower()}")
        if not os.path.exists(os.path.join(d, "oracle.json")):
            print(f"{scen}: no data -- run make bench_data")
            ok = False
            continue
        shutil.rmtree(os.path.join(d, "tmp"), ignore_errors=True)
        o = oracle(scen.lower())
        for step, sql_file, expected, extra in steps:
            if want_step and step != want_step:
                continue
            seconds, rss, got, error = run_step(scen, step, sql_file)
            want = expected(o)
            b = budgets.get(f"{scen}/{step}", {})
            problems = []
            if error:
                problems.append(error)
            elif got != want:
                problems.append(f"result {got!r}, expected {want!r}")
            elif extra and not extra(d):
                problems.append("extra check failed")
            if b.get("max_rss_mb") is not None and rss > b["max_rss_mb"]:
                problems.append(f"RSS {rss} MB > budget {b['max_rss_mb']} MB")
            if b.get("max_seconds") is not None and seconds > b["max_seconds"]:
                problems.append(f"{seconds:.1f} s > budget {b['max_seconds']} s")
            status = "PASS" if not problems else "FAIL"
            ok &= not problems
            line = f"{status}  {scen}/{step:14s} {seconds:8.2f} s  {rss:7d} MB  {'; '.join(problems)}"
            print(line, flush=True)
            report.write(f"{time.strftime('%F %T')}\t{scen}/{step}\t{status}\t{seconds:.2f}\t{rss}\t"
                         f"{'; '.join(problems)}\n")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
