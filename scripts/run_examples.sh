#!/usr/bin/env bash
# Runs every example like a test: each examples/<topic>/*.sql from the repository root with
# erpl_idoc loaded and -bail, so the first failing check (error('FAIL ...')) stops it.
#
#   scripts/run_examples.sh            offline examples (no SAP needed)
#   scripts/run_examples.sh --live     also examples/live/*.sql (erpl_rfc + an SAP system,
#                                      ERPL_SAP_* as in test/e2e/e2e_common.sh)
#   scripts/run_examples.sh FILE...    just these
#
# Prints one line per file with its PASS count; exits 1 if any file fails.
set -uo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
DUCKDB="${DUCKDB:-build/debug/duckdb}"
EXT="${ERPL_IDOC_EXTENSION:-build/debug/extension/erpl_idoc/erpl_idoc.duckdb_extension}"
live=0; files=()
for a in "$@"; do [ "$a" = --live ] && live=1 || files+=("$a"); done
[ -x "$DUCKDB" ] && [ -f "$EXT" ] || { echo "build first: GEN=ninja make debug" >&2; exit 2; }
if [ ${#files[@]} -eq 0 ]; then
	mapfile -t files < <(ls examples/[0-9]*/*.sql | sort)
	[ $live = 1 ] && mapfile -t -O ${#files[@]} files < <(ls examples/live/*.sql | sort)
fi
preamble="LOAD '$EXT'; LOAD json;"   # json: autoloaded by a standard DuckDB, not by a debug shell
if [ $live = 1 ] || printf '%s\n' "${files[@]}" | grep -q '^examples/live/'; then
	source test/e2e/e2e_common.sh >/dev/null 2>&1 || true
	[ -f "${ERPL_RFC_EXTENSION:-}" ] || { echo "live examples need ERPL_RFC_EXTENSION (erpl's erpl_rfc)" >&2; exit 2; }
fi
failed=0
for f in "${files[@]}"; do
	pre="$preamble"
	case "$f" in examples/live/*)
		pre="$preamble LOAD '$ERPL_RFC_EXTENSION';
CREATE SECRET a4h (TYPE sap_rfc, ASHOST '$ERPL_SAP_ASHOST', SYSNR '$ERPL_SAP_SYSNR', CLIENT '$ERPL_SAP_CLIENT',
                   USER '$ERPL_SAP_USER', PASSWD '$ERPL_SAP_PASSWORD', LANG '$ERPL_SAP_LANG');" ;;
	esac
	out=$({ echo ".output /dev/null"; echo "$pre"; echo ".output"; cat "$f"; } | "$DUCKDB" -unsigned -bail -list -noheader :memory: 2>&1)
	rc=$?
	n=$(grep -c '^PASS ' <<<"$out")
	# every check must print its PASS: a check that prints nothing (error(NULL) is NULL, not an
	# error) would otherwise pass unseen
	want=$(grep -c "THEN 'PASS " "$f")
	if [ $rc -ne 0 ] || grep -qE '^(FAIL|[A-Za-z ]*Error:)' <<<"$out" || [ "$n" -lt "$want" ]; then
		echo "FAIL $f ($n of $want checks passed)"; grep -E 'FAIL|Error' <<<"$out" | head -5 | sed 's/^/     /'
		failed=1
	else
		echo "ok   $f ($n checks)"
	fi
done
exit $failed
