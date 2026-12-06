#!/usr/bin/env bash
# E2E (#42): sap_idoc_send_records / sap_idoc_send put IDocs built in SQL into SAP exactly
# once: one transactional unit per IDoc through IDOC_INBOUND_ASYNCHRONOUS.
#
#   - each IDoc arrives once (EDIDC by ARCKEY) and books once (SBOOK by passenger)
#   - sent without confirming, then resent with the persisted TIDs: no second IDoc
#   - an IDoc file is sent the same way (sap_idoc_send)
#   - an invalid IDoc is stopped by sap_idoc_validate before anything is sent
# UNIT=trfc|bgrfc (default trfc), ERPL_RFC_BACKEND=nwrfc|proto. Needs setup_a4h_idoc.sh.
source "$(dirname "${BASH_SOURCE[0]}")/e2e_common.sh"
e2e_preflight
e2e_flight_fixture

UNIT="${UNIT:-trfc}"
RUN="SN$(date +%s | tail -c 7)${UNIT:0:1}"
WORK="$(mktemp -d)"
DB="$WORK/s.duckdb"
echo "== sap_idoc_send (#42): unit=$UNIT backend=${ERPL_RFC_BACKEND:-nwrfc} run=$RUN =="
sql() { { echo ".output /dev/null"; e2e_preamble; echo ".output"; echo ".mode list"; echo ".header off"; cat; } \
	| "$DUCKDB" -unsigned "$DB" 2>&1 | tr -d '\r' | grep -v '^$'; }
echo "PRAGMA sap_rfc_ping;" | sql | grep -q PONG || e2e_skip "A4H not reachable"
D=test/fixtures/flight_ext_dict.csv
S=test/fixtures/flight_ext.structure.csv

# --- two bookings, and one IDoc with two passengers where the type allows one -------
sql >/dev/null <<SQL
CREATE MACRO ctl(k) AS sap_idoc_encode_control(['EDI_DC40', '001', '', '', '', '2', '', '', '',
  'FLIGHTBOOKING_CREATEFROMDAT01', 'ZFLBOOK01X', 'FLIGHTBOOKING_CREATEFROMDAT', '', '', '', '', '', 'SAPA4H', 'LS', '',
  'A4HCLNT001', '', '', 'SAPA4H', 'LS', '', 'A4HCLNT001', '', '', '', '', '', '', '', '$RUN-' || k, '']);
CREATE TABLE outbound AS
  SELECT k AS document_key, 0 AS record_index, 'C' AS record_type, ctl(k) AS raw_record FROM range(1, 4) t(k)
  UNION ALL SELECT k, 1, 'D', sap_idoc_encode_data_record('E1SBO_CRE', '001', 0, 1, 0, 1, '') FROM range(1, 4) t(k)
  UNION ALL SELECT k, 2, 'D', sap_idoc_encode_data_record('E1BPSBONEW', '001', 0, 2, 1, 2,
      sap_idoc_encode_segment('E1BPSBONEW', {airlineid: 'LH', connectid: 400, flightdate: DATE '2030-12-15',
        customerid: 42, class: 'Y', agencynum: 55, passname: '$RUN-' || k || CASE WHEN k = 2 THEN ' Müß' ELSE '' END,
        passform: CASE WHEN k = 2 THEN 'Frau' ELSE '' END}, '$D'))
  FROM range(1, 3) t(k)
  UNION ALL SELECT 3, n, 'D', sap_idoc_encode_data_record('E1BPSBONEW', '001', 0, n, 1, 2,
      sap_idoc_encode_segment('E1BPSBONEW', {airlineid: 'LH', connectid: 400, flightdate: DATE '2030-12-15',
        customerid: 42, class: 'Y', agencynum: 55, passname: '$RUN-3-' || n}, '$D'))
  FROM range(2, 4) t(n);
CREATE TABLE sendable AS SELECT * FROM outbound WHERE document_key NOT IN
  (SELECT document_key FROM sap_idoc_validate('outbound', '$S', '$D') WHERE severity = 'error');
SQL
STOPPED=$(echo "SELECT string_agg(DISTINCT document_key || ':' || rule, ' ') FROM sap_idoc_validate('outbound', '$S', '$D');" | sql)
e2e_assert_eq "validation stops the IDoc with two passengers" "3:too_many" "$STOPPED"

# --- send, do not confirm; resend with the TIDs; then confirm --------------------------
OUT=$(sql <<SQL
CREATE TABLE sent AS SELECT * FROM sap_idoc_send_records('sendable', unit := '$UNIT', confirm := false);
SELECT count(*) || ':' || count(DISTINCT tid) || ':' || string_agg(DISTINCT status, '|') || ':' ||
       string_agg(DISTINCT unit_type, '|') FROM sent;
SQL
)
e2e_assert_eq "sent: 2 IDocs, 2 TIDs, submitted" "2:2:submitted:$UNIT" "$OUT"
OUT=$(sql <<SQL
CREATE TABLE resend AS SELECT s.*, t.tid FROM sendable s JOIN sent t USING (document_key);
SELECT count(*) FILTER (WHERE r.tid = s.tid) FROM sap_idoc_send_records('resend', unit := '$UNIT', confirm := false) r
  JOIN sent s USING (document_key);
SELECT string_agg(DISTINCT status, '|') FROM sap_rfc_unit_confirm((SELECT tid, unit_type FROM sent));
SQL
)
e2e_assert_eq "resent with the same TIDs, then confirmed" "$(printf '2\nconfirmed')" "$OUT"

# --- a file, one call -------------------------------------------------------------------
sql >/dev/null <<SQL
COPY (SELECT raw_record FROM outbound WHERE document_key = 1 ORDER BY record_index) TO '$WORK/one.idoc' (FORMAT sap_idoc);
SQL
# a distinct ARCKEY and passenger for the file's IDoc
sed -i "s/$RUN-1/$RUN-F/g" "$WORK/one.idoc"
OUT=$(echo "SELECT status FROM sap_idoc_send('$WORK/one.idoc', unit := '$UNIT');" | sql)
e2e_assert_eq "sap_idoc_send: a file in one call" "confirmed" "$OUT"

# --- SAP truth -----------------------------------------------------------------------------
STATUS=""
for _ in $(seq 1 30); do
	STATUS=$(echo "SELECT string_agg(ARCKEY || '=' || STATUS, ' ' ORDER BY ARCKEY) FROM sap_read_table('EDIDC',
	          FILTER='MESTYP EQ ''FLIGHTBOOKING_CREATEFROMDAT''') WHERE ARCKEY LIKE '$RUN-%';" | sql)
	case "$STATUS" in *=64*|*=62*|*=50*|"") sleep 2 ;; *) break ;; esac
done
e2e_assert_eq "EDIDC: each IDoc once, posted; the invalid one never sent" "$RUN-1=53 $RUN-2=53 $RUN-F=53" "$STATUS"
BOOKED=$(echo "SELECT string_agg(PASSNAME, ' ' ORDER BY PASSNAME) FROM sap_read_table('SBOOK', FILTER='PASSNAME LIKE ''$RUN-%''');" | sql)
e2e_assert_eq "SBOOK: one booking per IDoc" "$RUN-1 $RUN-2 Müß $RUN-F" "$BOOKED"
# #45: a Unicode SAP counts SDATA in characters, so the field after a name with umlauts is not shifted
FORM=$(echo "SELECT PASSNAME || '|' || PASSFORM FROM sap_read_table('SBOOK', FILTER='PASSNAME LIKE ''$RUN-2%''');" | sql)
e2e_assert_eq "SBOOK: umlauts in PASSNAME, PASSFORM in place" "$RUN-2 Müß|Frau" "$FORM"

rm -rf "$WORK"
[ "$E2E_FAILED" -eq 0 ] && echo "send E2E: PASS" || { echo "send E2E: FAIL"; exit 1; }
