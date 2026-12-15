#!/usr/bin/env bash
# E2E: sending IDocs by qRFC (sap_idoc_send_records unit := 'qrfc', queue := ...) and sap_idoc_sap_queues.
#
#   - an IDoc sent into a queue registered for inbound processing (SMQR) arrives in SAP
#   - an IDoc sent into a queue nobody registered does not: SAP keeps the unit READY in SMQ2 and creates no
#     IDoc, and sap_idoc_sap_queues says so (before the send, and after it with the waiting unit)
#
# Nothing is posted: the IDocs come from a sender with no partner profile (ERPLQRFC), so SAP stores them with
# status 56 and runs no application. The unit left in the unregistered queue is deleted at the end
# (TRFC_QIN_DELETE_QUEUE), so it never becomes an IDoc.
#
# QRFC_QUEUE: a queue name an SMQR registration covers (default FFDWMS_EI<run>: the erpl-sap-demo registers
# FFDWMS* on A4H); the script skips if none does. ERPL_RFC_BACKEND=nwrfc|proto.
source "$(dirname "${BASH_SOURCE[0]}")/e2e_common.sh"
e2e_preflight

RUN="EQ$(date +%s | tail -c 7)"
REG_QUEUE="${QRFC_QUEUE:-FFDWMS_EI$RUN}"
UNREG_QUEUE="ERPLIDOC_$RUN"
WORK="$(mktemp -d)"
DB="$WORK/q.duckdb"
echo "== qRFC send + sap_idoc_sap_queues: backend=${ERPL_RFC_BACKEND:-nwrfc} run=$RUN =="
# DuckDB 2.0's CLI binds every statement twice in agent mode (an agent's variable set, output not a terminal):
# sap_rfc_invoke would call SAP twice. -no-agent turns it off where the CLI has it.
AGENT_OFF=$("$DUCKDB" -no-agent -c 'SELECT 1' >/dev/null 2>&1 && echo -no-agent || true)
sql() { { echo ".output /dev/null"; e2e_preamble; echo ".output"; echo ".mode list"; echo ".header off"; cat; } \
	| "$DUCKDB" $AGENT_OFF -unsigned "$DB" 2>&1 | tr -d '\r' | grep -v '^$'; }
echo "PRAGMA sap_rfc_ping;" | sql | grep -q PONG || e2e_skip "A4H not reachable"

OUT=$(echo "SELECT registered FROM sap_idoc_sap_queues('$REG_QUEUE');" | sql)
[ "$OUT" == "true" ] || e2e_skip "no SMQR registration covers $REG_QUEUE (set QRFC_QUEUE): $OUT"

# --- before sending: the unregistered queue is reported, with the reason -------------------------------
OUT=$(echo "SELECT registered || ':' || units || ':' || (hint LIKE '%is not registered for inbound processing (SMQR)%')
            FROM sap_idoc_sap_queues('$UNREG_QUEUE');" | sql)
e2e_assert_eq "before: $UNREG_QUEUE is not registered, the hint says so" "false:0:true" "$OUT"

# --- one IDoc per queue -------------------------------------------------------------------------------
sql >/dev/null <<SQL
CREATE TABLE outbound AS
  SELECT k AS document_key, 0 AS record_index, 'C' AS record_type,
         sap_idoc_encode_control({tabnam: 'EDI_DC40', mandt: '$ERPL_SAP_CLIENT', direct: '2',
           idoctyp: 'FLIGHTBOOKING_CREATEFROMDAT01', mestyp: 'FLIGHTBOOKING_CREATEFROMDAT', sndpor: 'SAPA4H',
           sndprt: 'LS', sndprn: 'ERPLQRFC', rcvpor: 'SAPA4H', rcvprt: 'LS', rcvprn: 'A4HCLNT001',
           arckey: '$RUN-' || k}) AS raw_record
  FROM range(1, 3) t(k)
  UNION ALL
  SELECT k, 1, 'D', sap_idoc_encode_data_record('E1SBO_CRE', '$ERPL_SAP_CLIENT', 0, 1, 0, 1, '') FROM range(1, 3) t(k);
CREATE TABLE out_registered AS SELECT * FROM outbound WHERE document_key = 1;
CREATE TABLE out_unregistered AS SELECT * FROM outbound WHERE document_key = 2;
SQL
OUT=$(sql <<SQL
SELECT unit_type || ':' || queue || ':' || status
FROM sap_idoc_send_records('out_registered', unit := 'qrfc', queue := '$REG_QUEUE');
SELECT unit_type || ':' || queue || ':' || status
FROM sap_idoc_send_records('out_unregistered', unit := 'qrfc', queue := '$UNREG_QUEUE');
SQL
)
e2e_assert_eq "sent by qRFC, one unit per queue" "$(printf 'qrfc:%s:confirmed\nqrfc:%s:confirmed' "$REG_QUEUE" "$UNREG_QUEUE")" "$OUT"

# --- the registered queue runs; the other one keeps its unit ------------------------------------------
# SAP's queue scheduler runs the registered queue in the background, on a busy trial a minute or more later
STATUS=""
for _ in $(seq 1 60); do
	STATUS=$(echo "SELECT coalesce(string_agg(ARCKEY || '=' || STATUS, ' ' ORDER BY ARCKEY), '') FROM sap_read_table('EDIDC',
	          FILTER='MESTYP EQ ''FLIGHTBOOKING_CREATEFROMDAT'' AND SNDPRN EQ ''ERPLQRFC''') WHERE ARCKEY LIKE '$RUN-%';" | sql)
	[ -n "$STATUS" ] && break
	sleep 3
done
# 56: no partner profile for ERPLQRFC, so nothing is posted
e2e_assert_eq "EDIDC: the IDoc from the registered queue arrived, the other did not" "$RUN-1=56" "$STATUS"

OUT=$(echo "SELECT registered || ':' || units || ':' || state || ':' ||
                   (hint LIKE '%is not registered for inbound processing (SMQR): its 1 unit(s) wait in SMQ2%')
            FROM sap_idoc_sap_queues('$UNREG_QUEUE');" | sql)
e2e_assert_eq "after: the unit waits READY in $UNREG_QUEUE, the hint says why" "false:1:READY:true" "$OUT"
OUT=$(echo "SELECT registered || ':' || units || ':' || coalesce(hint, '-') FROM sap_idoc_sap_queues('$REG_QUEUE');" | sql)
e2e_assert_eq "after: $REG_QUEUE is registered and empty" "true:0:-" "$OUT"

# --- clean up: delete the waiting unit, so it never becomes an IDoc --------------------------------------
echo "SELECT 1 FROM sap_rfc_invoke('TRFC_QIN_DELETE_QUEUE', {'QNAME': '$UNREG_QUEUE'});" | sql >/dev/null
OUT=$(echo "SELECT units FROM sap_idoc_sap_queues('$UNREG_QUEUE');" | sql)
e2e_assert_eq "clean up: $UNREG_QUEUE is empty again" "0" "$OUT"
OUT=$(echo "SELECT count(*) FROM sap_read_table('EDIDC', FILTER='SNDPRN EQ ''ERPLQRFC''') WHERE ARCKEY = '$RUN-2';" | sql)
e2e_assert_eq "clean up: the deleted unit never became an IDoc" "0" "$OUT"

rm -rf "$WORK"
[ "$E2E_FAILED" -eq 0 ] && echo "qRFC E2E: PASS" || { echo "qRFC E2E: FAIL"; exit 1; }
