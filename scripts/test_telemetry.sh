#!/usr/bin/env bash
# Telemetry sentinel: point erpl_idoc's telemetry at a loopback recorder (ERPL_IDOC_TELEMETRY_HOST)
# and check what leaves the process.
#   - no opt-out: events arrive, they carry the extension's real version, and no SQL, path or
#     IDoc content;
#   - DO_NOT_TRACK=1 or DATAZOO_DISABLE_TELEMETRY=1: nothing arrives at all.
set -euo pipefail
cd "$(dirname "$0")/.."
DUCKDB=${DUCKDB:-build/release/duckdb}
EXT=${EXT:-build/release/extension/erpl_idoc/erpl_idoc.duckdb_extension}
work=$(mktemp -d)
trap 'kill "$srv" 2>/dev/null || true; rm -rf "$work"' EXIT

cat > "$work/recorder.py" <<'PY'
import http.server, sys
out = sys.argv[1]
class H(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        with open(out, "ab") as f:
            f.write(self.path.encode() + b" " + body + b"\n")
        self.send_response(200); self.end_headers(); self.wfile.write(b"{}")
    def log_message(self, *a): pass
s = http.server.HTTPServer(("127.0.0.1", 0), H)
open(out + ".port", "w").write(str(s.server_port))
s.serve_forever()
PY
python3 -I "$work/recorder.py" "$work/requests.log" &
srv=$!
for _ in $(seq 50); do [ -s "$work/requests.log.port" ] && break; sleep 0.1; done
[ -s "$work/requests.log.port" ] || { echo "FAIL telemetry sentinel: recorder did not start"; exit 1; }
host="http://127.0.0.1:$(cat "$work/requests.log.port")"

fixture=test/fixtures/flightbooking.idoc
[ -f "$fixture" ] || fixture=$(ls test/fixtures/*.idoc | head -1)
sql="LOAD '$EXT'; SELECT count(*) FROM sap_idoc_read('$fixture');"
# CLAUDECODE is unset so a DuckDB 2.0 CLI does not run in agent mode (which binds twice).
base_env=(env -u CI -u GITHUB_ACTIONS -u DO_NOT_TRACK -u DATAZOO_DISABLE_TELEMETRY -u CLAUDECODE
          ERPL_IDOC_TELEMETRY_HOST="$host")
run() { # env assignments...
	: > "$work/requests.log"
	"${base_env[@]}" "$@" "$DUCKDB" -unsigned -c "$sql" >/dev/null
	sleep 1 # the batch is flushed at exit; give the recorder a moment
	wc -l < "$work/requests.log"
}

version=$("${base_env[@]}" DO_NOT_TRACK=1 "$DUCKDB" -unsigned -noheader -list -c \
	"LOAD '$EXT'; SELECT extension_version FROM duckdb_extensions() WHERE extension_name = 'erpl_idoc';")
[ -n "$version" ] || { echo "FAIL telemetry sentinel: the extension reports no version"; exit 1; }

n=$(run)
[ "$n" -ge 1 ] || { echo "FAIL telemetry sentinel: no event without an opt-out (is the host override wired?)"; exit 1; }
grep -qE "\"product_version\": *\"$version\"" "$work/requests.log" || {
	echo "FAIL telemetry sentinel: events do not carry the extension's version $version:"
	grep -oE "\"product_version\": *\"[^\"]*\"" "$work/requests.log" | sort -u
	exit 1
}
if grep -qF "$fixture" "$work/requests.log" || grep -qE "SELECT|EDI_DC40" "$work/requests.log"; then
	echo "FAIL telemetry sentinel: an event carries SQL, a path or IDoc content"; exit 1
fi
for optout in DO_NOT_TRACK=1 DATAZOO_DISABLE_TELEMETRY=1; do
	n=$(run "$optout")
	[ "$n" -eq 0 ] || { echo "FAIL telemetry sentinel: $optout still sent $n request(s)"; exit 1; }
done
echo "ok   telemetry sentinel: events carry version $version and no content; nothing with DO_NOT_TRACK / DATAZOO_DISABLE_TELEMETRY"
