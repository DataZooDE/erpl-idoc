#!/usr/bin/env python3
"""scripts/check_doc_snippets.py -- every SQL block in the docs runs, every function named exists.

Usage:
    python3 scripts/check_doc_snippets.py [--live] [--out PATH] [FILE ...]

Scans README.md, docs/**/*.md, examples/**/README.md and the Claude Code plugin's markdown
(plugins/erpl-idoc/**/*.md: skills, their references, commands) -- or only the FILE arguments --
and runs every ```sql fence against the built shell with erpl_idoc loaded:

- Blocks run in one temporary directory populated by scripts/doc_snippets/fixtures.sh (the
  files the docs refer to: flight.idoc, flight.dict.csv, ...), files in path order, so a guide
  can use a file an earlier guide wrote. A block runs after the earlier blocks of the same
  file that passed, so a page builds on itself the way a reader follows it.
- LIVE blocks need an SAP system (they call sap_idoc_params / sap_idoc_dictionary /
  sap_idoc_structure / sap_idoc_send* / sap_idoc_sap_* / sap_rfc_* / sap_read_table or
  CREATE SECRET ... sap_rfc). They are skipped unless --live is given; then erpl_rfc is
  loaded and a secret for ERPL_SAP_* (test/e2e/e2e_common.sh defaults) is created first.
- SKIP-NETWORK: INSTALL, s3://, gs://, http(s)://, az:// -- never run.
- SYNOPSIS (keyed in scripts/doc_snippets/synopsis.txt by "file<TAB>first SQL line"):
  shape-only text, never run.
- EXPECTED-ERROR (keyed the same way in expected_errors.txt): must fail; passing is a FAIL.

It also resolves every sap_idoc_* name written in a code span, a fence, or before "(" in
the scanned markdown against duckdb_functions(), every erpl_idoc_*, erpl_telemetry_* and
datazoo_* name against duckdb_settings(), every erpl-idoc-<skill> and /erpl-idoc:<command> against the plugin's
directories; an unknown name is a FAIL. Names that are fine without being registered go in
scripts/doc_snippets/allowed_names.txt ("name<TAB>reason"). Finally it checks the plugin's
manifests and every skill's frontmatter (name = directory, a description), and that the plugin's
version is the newest released `## [YYYY.MM.DD]` heading of CHANGELOG.md (`[Unreleased]` does not
count): bump plugin.json in the release commit that adds the heading. The reference
(docs/reference/functions.md, docs/reference/settings.md) must have a "### `name`" section for every
registered sap_idoc_* function and every setting above, and no section for a name that is not
registered.

Writes a TSV (status, file, line, first SQL line, detail) to --out (default
build/doc-snippets.tsv) and prints
    check_doc_snippets: P PASS, F FAIL, B BLOCKED, L LIVE-SKIP, E EXPECTED-ERROR, S SYNOPSIS, N SKIP-NETWORK
A page runs once, as one script: a block that fails stops the page, and the blocks after it are
BLOCKED. Exit 0 when clean, 1 on any FAIL or BLOCKED, 2 when the shell or the extension is missing.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(SCRIPT_DIR)
SUPPORT_DIR = os.path.join(SCRIPT_DIR, "doc_snippets")

FENCE_RE = re.compile(r"^```[ \t]*([A-Za-z0-9_+-]*)[ \t]*$")
NETWORK_RE = re.compile(r"\bINSTALL\b|https?://|s3://|gs://|az://", re.IGNORECASE)
LIVE_RE = re.compile(
    r"\bsap_idoc_(params|dictionary|structure|send|send_records|sap_[a-z_]+)\s*\(|\bsap_rfc_|\bsap_read_table\b"
    r"|TYPE\s+sap_rfc",
    re.IGNORECASE,
)
NAME_RE = re.compile(r"\b(sap_idoc_[a-z0-9_]+)\b")
# The extension's own settings, and the telemetry and banner settings it registers too.
SETTING_PREFIXES = ("erpl_idoc_", "erpl_telemetry_", "datazoo_")
SETTING_RE = re.compile(r"\b((?:" + "|".join(SETTING_PREFIXES) + r")[a-z0-9_]+)\b")
RELEASE_RE = re.compile(r"^## \[(\d{4}\.\d{2}\.\d{2}(?:\.\d+)?)\]", re.M)
TAG_DATE_RE = re.compile(r"\d{4}\.\d{2}\.\d{2}(?:\.\d+)?")
SKILL_RE = re.compile(r"(?<![\w/.-])(erpl-idoc-[a-z0-9-]*[a-z0-9])\b")
COMMAND_RE = re.compile(r"/erpl-idoc:([a-z0-9-]+)")
PLUGIN_DIR = os.path.join(REPO_ROOT, "plugins", "erpl-idoc")
CODE_SPAN_RE = re.compile(r"`([^`\n]+)`")


def env(name, default=""):
    return os.environ.get(name) or default


def default_files():
    files = []
    if os.path.exists(os.path.join(REPO_ROOT, "README.md")):
        files.append("README.md")
    for scan in ("docs", "examples", "plugins"):
        base = os.path.join(REPO_ROOT, scan)
        for root, dirs, names in os.walk(base):
            dirs.sort()
            for n in sorted(names):
                if n.endswith(".md") and (scan != "examples" or n == "README.md"):
                    files.append(os.path.relpath(os.path.join(root, n), REPO_ROOT))
    return files


def sql_blocks(text):
    lines = text.splitlines()
    out, i = [], 0
    while i < len(lines):
        m = FENCE_RE.match(lines[i].strip())
        if m and m.group(1).lower() == "sql":
            start, body = i + 1, []
            i += 1
            while i < len(lines) and lines[i].strip() != "```":
                body.append(lines[i])
                i += 1
            out.append(("\n".join(body), start))
        i += 1
    return out


def first_line(block):
    for line in block.splitlines():
        s = line.strip()
        if s and not s.startswith("--"):
            return s
    return block.strip().splitlines()[0] if block.strip() else ""


def keyed(path):
    p = os.path.join(SUPPORT_DIR, path)
    if not os.path.exists(p):
        return set()
    with open(p, encoding="utf-8") as f:
        return {l.rstrip("\n") for l in f if l.strip() and not l.startswith("#")}


def plugin_names(sub, suffix):
    base = os.path.join(PLUGIN_DIR, sub)
    if not os.path.isdir(base):
        return set()
    return {n[: -len(suffix)] if suffix else n for n in os.listdir(base)
            if (n.endswith(suffix) if suffix else os.path.isdir(os.path.join(base, n)))}


def frontmatter(text):
    m = re.match(r"^---\n(.*?)\n---\n", text, re.S)
    if not m:
        return None
    out, key = {}, None
    for line in m.group(1).splitlines():
        k = re.match(r"^([A-Za-z0-9_-]+):\s*(.*)$", line)
        if k:
            key = k.group(1)
            out[key] = k.group(2).strip()
        elif key and line.startswith(" "):
            out[key] = (out[key] + " " + line.strip()).strip()
    return out


def check_plugin(add):
    """Manifests and frontmatter: what `claude plugin validate` would refuse, plus our naming rules."""
    import json
    if not os.path.isdir(PLUGIN_DIR):
        return
    try:
        market = json.load(open(os.path.join(REPO_ROOT, ".claude-plugin", "marketplace.json"), encoding="utf-8"))
        plugin = json.load(open(os.path.join(PLUGIN_DIR, ".claude-plugin", "plugin.json"), encoding="utf-8"))
    except (OSError, ValueError) as e:
        add("FAIL", "plugins/erpl-idoc", 0, "manifest", f"unreadable manifest: {e}")
        return
    entries = [p for p in market.get("plugins", []) if p.get("source") == "./plugins/erpl-idoc"]
    if not entries or entries[0].get("name") != plugin.get("name"):
        add("FAIL", ".claude-plugin/marketplace.json", 0, "manifest",
            "no entry with source ./plugins/erpl-idoc and the name of plugin.json")
    version = str(plugin.get("version", ""))
    if not TAG_DATE_RE.fullmatch(version):
        add("FAIL", "plugins/erpl-idoc/.claude-plugin/plugin.json", 0, "manifest", "version is not a tag date")
    try:
        releases = RELEASE_RE.findall(open(os.path.join(REPO_ROOT, "CHANGELOG.md"), encoding="utf-8").read())
    except OSError:
        releases = []
    if not releases:
        add("FAIL", "CHANGELOG.md", 0, "manifest", "no released '## [YYYY.MM.DD]' heading")
    elif version != releases[0]:
        add("FAIL", "plugins/erpl-idoc/.claude-plugin/plugin.json", 0, "manifest",
            f"version {version} != newest CHANGELOG release {releases[0]}")
    for kind, sub, fname in (("skill", "skills", "SKILL.md"), ("command", "commands", None)):
        base = os.path.join(PLUGIN_DIR, sub)
        for n in sorted(os.listdir(base)) if os.path.isdir(base) else []:
            path = os.path.join(base, n, fname) if fname else os.path.join(base, n)
            rel = os.path.relpath(path, REPO_ROOT)
            if fname and not os.path.isfile(path):
                add("FAIL", rel, 0, "frontmatter", "skill directory without SKILL.md")
                continue
            if not fname and not n.endswith(".md"):
                continue
            fm = frontmatter(open(path, encoding="utf-8").read())
            if fm is None:
                add("FAIL", rel, 1, "frontmatter", "no frontmatter")
                continue
            if fname and fm.get("name") != n:
                add("FAIL", rel, 1, "frontmatter", f"name {fm.get('name')!r} differs from the directory {n!r}")
            desc = fm.get("description", "").strip("> ")
            if len(desc) < 40:
                add("FAIL", rel, 1, "frontmatter", f"{kind} without a real description")
            if fname and "Use when" not in desc:
                add("FAIL", rel, 1, "frontmatter", "description lacks a 'Use when' clause")


REFERENCE_HEADING_RE = re.compile(r"^###\s+`([a-z0-9_]+)`\s*$", re.M)


def check_reference(add, names, settings):
    """docs/reference/ has one section per registered function and setting, and none for anything else."""
    for rel, registered, kind in (("docs/reference/functions.md", set(names), "function"),
                                  ("docs/reference/settings.md", set(settings), "setting")):
        path = os.path.join(REPO_ROOT, rel)
        if not os.path.exists(path):
            add("FAIL", rel, 0, "reference", "missing: the reference of every registered " + kind)
            continue
        documented = set(REFERENCE_HEADING_RE.findall(open(path, encoding="utf-8").read()))
        for name in sorted(registered - documented):
            add("FAIL", rel, 0, name, f"registered {kind} {name} has no '### `{name}`' section")
        for name in sorted(documented - registered):
            add("FAIL", rel, 0, name, f"section '### `{name}`' names no registered {kind}")


def run_sql(duckdb, preamble, sql, cwd):
    script = preamble + "\n" + sql + "\n"
    r = subprocess.run([duckdb, "-unsigned", "-bail", ":memory:"], input=script, cwd=cwd,
                       capture_output=True, text=True, timeout=600)
    err = (r.stderr or "") + ("" if r.returncode == 0 else r.stdout[-2000:])
    failed = r.returncode != 0 or re.search(r"^(Error|[A-Za-z ]+ Error):", r.stderr or "", re.M)
    lines = [l for l in err.splitlines() if re.search(r"Error|error", l)]
    return (not failed), (lines[0] if lines else (err.strip().splitlines() or [""])[-1]).strip()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("files", nargs="*")
    ap.add_argument("--live", action="store_true", help="also run blocks that need an SAP system")
    ap.add_argument("--out", default=os.path.join(REPO_ROOT, "build", "doc-snippets.tsv"))
    a = ap.parse_args()

    duckdb = env("DUCKDB", os.path.join(REPO_ROOT, "build", "debug", "duckdb"))
    ext = env("ERPL_IDOC_EXTENSION", os.path.join(REPO_ROOT, "build", "debug", "extension", "erpl_idoc",
                                                  "erpl_idoc.duckdb_extension"))
    for p in (duckdb, ext):
        if not os.path.exists(p):
            print(f"missing {p}: build first (GEN=ninja make debug)", file=sys.stderr)
            return 2
    preamble = f"LOAD '{ext}'; LOAD json;"  # json: autoloaded by a standard DuckDB, not by a debug shell
    live_preamble = preamble
    if a.live:
        rfc = env("ERPL_RFC_EXTENSION", "")
        if not rfc:
            import glob
            cands = sorted(glob.glob(os.path.join(REPO_ROOT, "..", "erpl", "build", "debug", "repository", "*", "*",
                                                  "erpl_rfc.duckdb_extension")))
            rfc = cands[-1] if cands else ""
        if not rfc or not os.path.exists(rfc):
            print("--live needs ERPL_RFC_EXTENSION (erpl's erpl_rfc.duckdb_extension)", file=sys.stderr)
            return 2
        live_preamble = (f"{preamble}\nLOAD '{rfc}';\nCREATE SECRET a4h (TYPE sap_rfc, "
                         f"ASHOST '{env('ERPL_SAP_ASHOST', 'localhost')}', SYSNR '{env('ERPL_SAP_SYSNR', '00')}', "
                         f"CLIENT '{env('ERPL_SAP_CLIENT', '001')}', USER '{env('ERPL_SAP_USER', 'DEVELOPER')}', "
                         f"PASSWD '{env('ERPL_SAP_PASSWORD', 'ABAPtr2025#SP00')}', LANG '{env('ERPL_SAP_LANG', 'EN')}');")

    names = subprocess.run([duckdb, "-unsigned", "-csv", "-noheader", ":memory:"],
                           input=preamble + "\nSELECT DISTINCT function_name FROM duckdb_functions() "
                                            "WHERE function_name LIKE 'sap_idoc_%';\n",
                           capture_output=True, text=True).stdout.split()
    settings = subprocess.run([duckdb, "-unsigned", "-csv", "-noheader", ":memory:"],
                              input=preamble + "\nSELECT name FROM duckdb_settings() WHERE "
                                            + " OR ".join(f"name LIKE '{p}%'" for p in SETTING_PREFIXES) + ";\n",
                              capture_output=True, text=True).stdout.split()
    allowed = {l.split("\t")[0] for l in keyed("allowed_names.txt")}
    known = set(names) | set(settings) | allowed
    skills, commands = plugin_names("skills", ""), plugin_names("commands", ".md")
    if not names:
        print("could not list the extension's functions", file=sys.stderr)
        return 2

    synopsis, expected = keyed("synopsis.txt"), keyed("expected_errors.txt")
    files = a.files or default_files()
    rows, counts = [], {}

    def add(status, f, line, sql, detail=""):
        counts[status] = counts.get(status, 0) + 1
        rows.append((status, f, str(line), sql[:120], detail[:300]))

    # One scratch directory for the whole run, files in path order: a guide can use what an
    # earlier one wrote (guide 4 sends the file guide 3 built), as a reader following them would.
    work = tempfile.mkdtemp(prefix="idoc-docs-")
    subprocess.run(["bash", os.path.join(SUPPORT_DIR, "fixtures.sh"), work], check=True, cwd=REPO_ROOT)
    for f in files:
        text = open(os.path.join(REPO_ROOT, f), encoding="utf-8").read()
        spans = " ".join(CODE_SPAN_RE.findall(text)) + " " + " ".join(b for b, _ in sql_blocks(text))
        for ref in set(NAME_RE.findall(spans) + SETTING_RE.findall(spans)):
            if ref not in known:
                add("FAIL", f, 0, ref, f"unknown function or setting name {ref}")
        for ref in set(SKILL_RE.findall(text)):
            if ref not in skills and ref not in allowed:
                add("FAIL", f, 0, ref, f"unknown plugin skill {ref}")
        for ref in set(COMMAND_RE.findall(text)):
            if ref not in commands and f"/erpl-idoc:{ref}" not in allowed:
                add("FAIL", f, 0, ref, f"unknown plugin command /erpl-idoc:{ref}")
        # The page runs once, as one script, its blocks in order with a marker before each:
        # a block that changes something outside (sends an IDoc to SAP) runs exactly once.
        runnable, any_live = [], False
        for block, line in sql_blocks(text):
            key = f"{f}\t{first_line(block)}"
            if key in synopsis:
                add("SYNOPSIS", f, line, first_line(block))
            elif NETWORK_RE.search(block):
                add("SKIP-NETWORK", f, line, first_line(block))
            elif (LIVE_RE.search(block) or any_live) and not a.live:
                any_live = True
                add("LIVE-SKIP", f, line, first_line(block))
            else:
                any_live = any_live or bool(LIVE_RE.search(block))
                runnable.append((block, line, key))
        page_preamble = live_preamble if any_live else preamble
        checked = [r for r in runnable if r[2] not in expected]
        script = "\n".join(f".print '@@BLOCK {i}'\n{b}" for i, (b, _, _) in enumerate(checked))
        r = subprocess.run([duckdb, "-unsigned", "-bail", ":memory:"], input=page_preamble + "\n" + script + "\n",
                           cwd=work, capture_output=True, text=True, timeout=1800)
        reached = [int(m) for m in re.findall(r"^@@BLOCK (\d+)$", r.stdout, re.M)]
        failed = r.returncode != 0 or re.search(r"^(Error|[A-Za-z ]+ Error):", r.stderr or "", re.M)
        last = reached[-1] if reached else -1
        err_lines = [l for l in (r.stderr or "").splitlines() if re.search(r"Error|error", l)]
        for i, (b, line, _) in enumerate(checked):
            if not failed or i < last:
                add("PASS", f, line, first_line(b))
            elif i == last:
                add("FAIL", f, line, first_line(b), err_lines[0] if err_lines else (r.stderr or "").strip()[-300:])
            else:
                add("BLOCKED", f, line, first_line(b), "not run: an earlier block on the page failed")
        # an expected error runs on its own, after the blocks before it
        for b, line, key in runnable:
            if key in expected:
                before = [c for c in checked if c[1] < line]
                ok, detail = run_sql(duckdb, page_preamble, "\n".join([c[0] for c in before] + [b]), work)
                add("EXPECTED-ERROR" if not ok else "FAIL", f, line, first_line(b),
                    detail if not ok else "expected an error but the block passed")

    if not a.files:
        check_plugin(add)
        check_reference(add, names, settings)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(os.path.dirname(a.out), exist_ok=True)
    with open(a.out, "w", encoding="utf-8") as o:
        for r in rows:
            o.write("\t".join(c.replace("\t", " ").replace("\n", " ") for c in r) + "\n")
    for r in rows:
        if r[0] in ("FAIL", "BLOCKED"):
            print("FAIL\t" + "\t".join(r[1:]))
    order = ["PASS", "FAIL", "BLOCKED", "LIVE-SKIP", "EXPECTED-ERROR", "SYNOPSIS", "SKIP-NETWORK"]
    print("check_doc_snippets: " + ", ".join(f"{counts.get(s, 0)} {s}" for s in order) + f"  [report: {a.out}]")
    return 1 if counts.get("FAIL") or counts.get("BLOCKED") else 0


if __name__ == "__main__":
    sys.exit(main())
