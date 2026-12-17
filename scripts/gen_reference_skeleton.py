#!/usr/bin/env python3
"""scripts/gen_reference_skeleton.py -- a skeleton for docs/reference/ from the built extension.

Usage:
    python3 scripts/gen_reference_skeleton.py functions > /tmp/functions.skeleton.md
    python3 scripts/gen_reference_skeleton.py settings  > /tmp/settings.skeleton.md

Loads the extension into the shell (DUCKDB, ERPL_IDOC_EXTENSION; default the debug build, as
check_doc_snippets.py) and prints, for every sap_idoc_* function and macro, its overloads with
parameter types (duckdb_functions()), the output columns of the table functions that can run
offline on the doc fixtures (DESCRIBE), and the registered description; for every erpl_idoc_*,
erpl_telemetry_* and datazoo_* setting its type, default, scope and description (duckdb_settings()).

It is a starting point, not the reference: docs/reference/*.md are written by hand from the source
and the README, and check_doc_snippets.py fails when they miss a registered name or name one that is
not registered. Rerun this after adding a function or setting and copy the new section over.
"""
import csv
import io
import os
import shutil
import subprocess
import sys
import tempfile

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(SCRIPT_DIR)
SETTING_PREFIXES = ("erpl_idoc_", "erpl_telemetry_", "datazoo_")

# A call per table function that runs offline on scripts/doc_snippets/fixtures.sh's files, to
# DESCRIBE its output. The macros that need SAP (sap_idoc_sap_*, _send*, _dictionary, _structure)
# are documented from their source.
DESCRIBE_CALLS = {
    "sap_idoc_read": "sap_idoc_read('flight.idoc')",
    "sap_idoc_read_control": "sap_idoc_read_control('flight.idoc')",
    "sap_idoc_read_raw": "sap_idoc_read_raw('flight.idoc')",
    "sap_idoc_read_fields": "sap_idoc_read_fields('flight.idoc', 'flight.dict.csv')",
    "sap_idoc_read_segment": "sap_idoc_read_segment('flight.idoc', 'E1BPSBONEW', 'flight.dict.csv')",
    "sap_idoc_read_xml": "sap_idoc_read_xml('flight.xml')",
    "sap_idoc_decode_fields": "sap_idoc_decode_fields('flight.idoc', 'flight.dict.csv')",
    "sap_idoc_validate": "sap_idoc_validate('flight.idoc', 'flight.structure.csv', 'flight.dict.csv')",
    "sap_idoc_to_xml": "sap_idoc_to_xml('flight.idoc', 'flight.dict.csv')",
    "sap_idoc_xml_to_records": "sap_idoc_xml_to_records('flight.xml', 'flight.dict.csv')",
    "sap_idoc_dict_offsets": "sap_idoc_dict_offsets('flight.dict.csv')",
    "sap_idoc_dict_validate": "sap_idoc_dict_validate('flight.dict.csv')",
    "sap_idoc_structure_validate": "sap_idoc_structure_validate('flight.structure.csv')",
}


def shell():
    duckdb = os.environ.get("DUCKDB") or os.path.join(REPO_ROOT, "build", "debug", "duckdb")
    ext = os.environ.get("ERPL_IDOC_EXTENSION") or os.path.join(
        REPO_ROOT, "build", "debug", "extension", "erpl_idoc", "erpl_idoc.duckdb_extension")
    for p in (duckdb, ext):
        if not os.path.exists(p):
            sys.exit(f"missing {p}: build first (GEN=ninja make debug)")
    return duckdb, ext


def query(duckdb, ext, sql, cwd=None):
    r = subprocess.run([duckdb, "-unsigned", "-csv", ":memory:"], input=f"LOAD '{ext}';\n{sql}\n",
                       capture_output=True, text=True, cwd=cwd)
    if r.returncode != 0:
        return None
    return list(csv.DictReader(io.StringIO(r.stdout)))


def functions(duckdb, ext):
    rows = query(duckdb, ext, """
        SELECT function_name, function_type, parameters::VARCHAR AS parameters,
               parameter_types::VARCHAR AS parameter_types, return_type, description
        FROM duckdb_functions() WHERE function_name LIKE 'sap_idoc_%'
        ORDER BY function_name, len(parameters);""")
    work = tempfile.mkdtemp(prefix="idoc-ref-")
    try:
        subprocess.run(["bash", os.path.join(SCRIPT_DIR, "doc_snippets", "fixtures.sh"), work], check=True,
                       cwd=REPO_ROOT, env={**os.environ, "DUCKDB": duckdb}, stdout=subprocess.DEVNULL)
        by_name = {}
        for r in rows:
            by_name.setdefault(r["function_name"], []).append(r)
        print("# Function reference (skeleton)\n")
        for name, overloads in by_name.items():
            first = overloads[0]
            print(f"### `{name}`\n")
            print(f"*{first['function_type']}*\n")
            print("```text")
            for o in overloads:
                # duckdb_functions() lists a table function's named parameters in another order than
                # their types, so the types are printed apart, as DuckDB gives them.
                params = o["parameters"].strip("[]")
                ret = f" -> {o['return_type']}" if o["return_type"] not in ("", "NULL") else ""
                print(f"{name}({params}){ret}    -- types: {o['parameter_types']}")
            print("```\n")
            call = DESCRIBE_CALLS.get(name)
            cols = query(duckdb, ext, f"DESCRIBE SELECT * FROM {call};", cwd=work) if call else None
            if cols:
                print("| Column | Type |\n|---|---|")
                for c in cols:
                    print(f"| `{c['column_name']}` | {c['column_type']} |")
                print()
            print(f"{first['description']}\n")
    finally:
        shutil.rmtree(work, ignore_errors=True)


def settings(duckdb, ext):
    where = " OR ".join(f"name LIKE '{p}%'" for p in SETTING_PREFIXES)
    rows = query(duckdb, ext, f"SELECT name, input_type, value, scope, description FROM duckdb_settings() "
                              f"WHERE {where} ORDER BY name;")
    print("# Settings reference (skeleton)\n")
    for r in rows:
        print(f"### `{r['name']}`\n")
        print(f"| Type | Default | Scope |\n|---|---|---|\n| {r['input_type']} | `{r['value']}` | {r['scope']} |\n")
        print(f"{r['description']}\n")


def main():
    what = sys.argv[1] if len(sys.argv) > 1 else ""
    if what not in ("functions", "settings"):
        sys.exit(__doc__)
    duckdb, ext = shell()
    (functions if what == "functions" else settings)(duckdb, ext)


if __name__ == "__main__":
    main()
