#!/usr/bin/env bash
# E2E (perf plan phase 6, scenario S4): 1,000 FLIGHTBOOKING IDocs into SAP exactly once, and back.
#
#   - built in SQL, validated (no findings), sent as one unit per IDoc without confirming
#   - a "crash": the first 100 are sent again with their persisted TIDs -- same TIDs, no second IDoc
#   - confirmed; SAP posts every IDoc (EDIDC status 53) and books every passenger once (SBOOK)
#   - sap_idoc_sap_records reads the IDocs back; they decode to what was sent; batch_size := 7
#     returns the same records as one call
#   - each step's memory stays within VOLUME_MAX_MB (default 768) over an idle process
# N (default 1000), UNIT=bgrfc|trfc (default bgrfc). Needs setup_a4h_idoc.sh (e2e_flight_fixture).
source "$(dirname "${BASH_SOURCE[0]}")/e2e_common.sh"
e2e_preflight
e2e_flight_fixture

N="${N:-1000}"
UNIT="${UNIT:-bgrfc}"
MAX_MB="${VOLUME_MAX_MB:-768}"
# ASan holds freed memory in a quarantine, which would count as growth; measured this way, a step
# needs the same memory at 100 and at 1,000 IDocs (2026-12-08: send ~460-490 MB, records ~330 MB
# over idle, both a debug build's fixed cost)
export ASAN_OPTIONS="${ASAN_OPTIONS:-}:quarantine_size_mb=0"
RUN="VO$(date +%s | tail -c 7)"
WORK="$(mktemp -d)"
DB="$WORK/v.duckdb"
echo "== volume (perf phase 6): n=$N unit=$UNIT run=$RUN =="
# one DuckDB process per step; its peak RSS (MB) goes to $WORK/peak
sql() {
	{ echo ".output /dev/null"; e2e_preamble; echo ".output"; echo ".mode list"; echo ".header off"; cat; } |
		python3 -c '
import resource, subprocess, sys
r = subprocess.run(sys.argv[1:], stdin=sys.stdin, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
sys.stdout.buffer.write(r.stdout)
open(sys.argv[-1] + ".peak", "w").write(str(resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss // 1024))
' "$DUCKDB" -unsigned "$DB" | tr -d '\r' | grep -v '^$'
}
peak() { cat "$DB.peak"; }
# memory: a step's peak over an idle process with the same extensions loaded (a debug build maps
# well over 1 GB of extension code before doing anything)
check_peak() {
	local p; p=$(( $(peak) - BASE ))
	if [ "$p" -le "$MAX_MB" ]; then echo "  ok: $1, ${p} MB over idle"; else
		echo "  FAIL: $1, ${p} MB over idle > ${MAX_MB} MB"; E2E_FAILED=1; fi
}
echo "PRAGMA sap_rfc_ping;" | sql | grep -q PONG || e2e_skip "A4H not reachable"
BASE=$(peak)
D=test/fixtures/flight_ext_dict.csv
S=test/fixtures/flight_ext.structure.csv
SINCE="$(date -u -d '-1 min' '+%Y-%m-%d %H:%M:%S')"

# --- build and validate ---------------------------------------------------------------------
OUT=$(sql <<SQL
CREATE MACRO ctl(k) AS sap_idoc_encode_control(['EDI_DC40', '001', '', '', '', '2', '', '', '',
  'FLIGHTBOOKING_CREATEFROMDAT01', 'ZFLBOOK01X', 'FLIGHTBOOKING_CREATEFROMDAT', '', '', '', '', '', 'SAPA4H', 'LS', '',
  'A4HCLNT001', '', '', 'SAPA4H', 'LS', '', 'A4HCLNT001', '', '', '', '', '', '', '', '$RUN-' || k, '']);
CREATE TABLE outbound AS
  SELECT k AS document_key, 0 AS record_index, 'C' AS record_type, ctl(k) AS raw_record FROM range(1, $N + 1) t(k)
  UNION ALL SELECT k, 1, 'D', sap_idoc_encode_data_record('E1SBO_CRE', '001', 0, 1, 0, 1, '') FROM range(1, $N + 1) t(k)
  UNION ALL SELECT k, 2, 'D', sap_idoc_encode_data_record('E1BPSBONEW', '001', 0, 2, 1, 2,
      sap_idoc_encode_segment('E1BPSBONEW', {airlineid: 'LH', connectid: 400, flightdate: DATE '2030-12-15',
        customerid: 42, class: 'Y', agencynum: 55, passname: '$RUN-' || k}, '$D'))
  FROM range(1, $N + 1) t(k);
SELECT count(*) FROM sap_idoc_validate('outbound', '$S', '$D');
SQL
)
e2e_assert_eq "$N IDocs built, no validation findings" "0" "$OUT"

# --- send without confirming; a crash; resend the first 100 with their TIDs ----------------
OUT=$(sql <<SQL
CREATE TABLE sent AS SELECT * FROM sap_idoc_send_records('outbound', unit := '$UNIT', confirm := false);
SELECT count(*) || ':' || count(DISTINCT tid) || ':' || string_agg(DISTINCT status, '|') FROM sent;
SQL
)
e2e_assert_eq "sent: $N units, $N TIDs, submitted" "$N:$N:submitted" "$OUT"
check_peak "send of $N IDocs"
OUT=$(sql <<SQL
CREATE TABLE resend AS SELECT o.*, s.tid FROM outbound o JOIN sent s USING (document_key) WHERE document_key <= least(100, $N);
SELECT count(*) FILTER (WHERE r.tid = s.tid) FROM sap_idoc_send_records('resend', unit := '$UNIT', confirm := false) r
  JOIN sent s USING (document_key);
SQL
)
e2e_assert_eq "the first $(( N < 100 ? N : 100 )) resent with the same TIDs" "$(( N < 100 ? N : 100 ))" "$OUT"
OUT=$(echo "SELECT count(*) || ':' || string_agg(DISTINCT status, '|') FROM sap_rfc_unit_confirm((SELECT tid, unit_type FROM sent));" | sql)
e2e_assert_eq "all $N confirmed" "$N:confirmed" "$OUT"

# --- SAP truth: every IDoc once and posted, every passenger booked once ------------------------
FILTER="sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT', since := TIMESTAMP '$SINCE')"
STATUS=""
for _ in $(seq 1 120); do
	STATUS=$(echo "SELECT count(*) || ':' || count(DISTINCT arckey) || ':' || string_agg(DISTINCT status, '|' ORDER BY status)
	               FROM sap_idoc_sap_control($FILTER) WHERE arckey LIKE '$RUN-%';" | sql)
	[ "$STATUS" = "$N:$N:53" ] && break
	sleep 5
done
e2e_assert_eq "EDIDC: $N IDocs, each once, all posted (53)" "$N:$N:53" "$STATUS"
BOOKED=$(echo "SELECT count(*) || ':' || count(DISTINCT PASSNAME) FROM sap_read_table('SBOOK',
                 FILTER='PASSNAME LIKE ''$RUN-%''', COLUMNS=['PASSNAME']);" | sql)
e2e_assert_eq "SBOOK: $N bookings, one per passenger" "$N:$N" "$BOOKED"

# --- read back: the records decode to what was sent; batching changes nothing --------------
read -r DMIN DMAX < <(echo "SELECT min(docnum) || ' ' || max(docnum) FROM sap_idoc_sap_control($FILTER) WHERE arckey LIKE '$RUN-%';" | sql)
RANGE="sap_idoc_sap_filter(docnum_from := '$DMIN', docnum_to := '$DMAX')"
OUT=$(sql <<SQL
CREATE TABLE back AS SELECT * FROM sap_idoc_sap_records($RANGE);
CREATE TABLE back_seg AS SELECT * FROM back WHERE segnam = 'E1BPSBONEW';
SELECT count(*) FROM back;
SELECT count(*) FROM (
  SELECT f.value AS passname FROM sap_idoc_decode_fields('back_seg', '$D') f
  WHERE f.field_name = 'PASSNAME' AND f.value LIKE '$RUN-%'
  EXCEPT ALL SELECT '$RUN-' || k FROM range(1, $N + 1) t(k));
SQL
)
e2e_assert_eq "sap_idoc_sap_records: $((3 * N)) records (a control record each), passengers decode back exactly" "$(printf '%s\n0' $((3 * N)))" "$OUT"
# what SAP stored is a whole IDoc again: it validates like a file
OUT=$(echo "SELECT count(*) FROM sap_idoc_validate('back', '$S', '$D');" | sql)
e2e_assert_eq "sap_idoc_validate on what sap_idoc_sap_records returns: no findings" "0" "$OUT"
check_peak "sap_idoc_sap_records of $N IDocs"
OUT=$(sql <<SQL
CREATE TABLE back7 AS SELECT * FROM sap_idoc_sap_records($RANGE, batch_size := 7);
SELECT (SELECT count(*) FROM (SELECT * FROM back EXCEPT ALL SELECT * FROM back7))
     + (SELECT count(*) FROM (SELECT * FROM back7 EXCEPT ALL SELECT * FROM back));
SQL
)
e2e_assert_eq "batch_size := 7 returns the same records" "0" "$OUT"

rm -rf "$WORK"
[ "$E2E_FAILED" -eq 0 ] && echo "volume E2E: PASS" || { echo "volume E2E: FAIL"; exit 1; }
