#!/usr/bin/env bash
# E2E: secret := 'name' reaches every SAP call of the erpl_idoc functions that call SAP, the EDID4 batches
# sap_idoc_sap_records runs on a connection of its own included.
#
# The second session's default secret is broken: persistent secrets are off (a sap_rfc secret in
# ~/.duckdb/stored_secrets would be a default), and the default lookup finds aa_broken_default, which points at a
# closed local port and so never reaches SAP. The working logon is zz_named, reachable by name only (sap_rfc
# secrets have no scope, so the default lookup picks the first name). A call that falls back to the default
# connection fails; every result below therefore came through the named secret, which the first assertion
# checks. The answers are compared with the same reads through the default secret of the first session.
# Nothing is written to SAP. Needs test/e2e/setup_a4h_idoc.sh and FLIGHTBOOKING IDocs on the system
# (m22_sap_readers.sh leaves some).
source "$(dirname "${BASH_SOURCE[0]}")/e2e_common.sh"
e2e_preflight

WORK="$(mktemp -d)"
echo "== secret := 'name' on the SAP readers =="
AGENT_OFF=$("$DUCKDB" -no-agent -c 'SELECT 1' >/dev/null 2>&1 && echo -no-agent || true)
# The default session: the preamble's secret a4h, found by the default lookup.
sql() { { echo ".output /dev/null"; e2e_preamble; echo ".output"; echo ".mode list"; echo ".header off"; cat; } \
	| "$DUCKDB" $AGENT_OFF -unsigned "$WORK/d.duckdb" 2>&1 | tr -d '\r' | grep -v '^$'; }
# The named-only session: the working logon as secret zz_named, a broken default, no persistent secrets.
named_preamble() {
	e2e_preamble | sed -e "s/CREATE SECRET a4h (/CREATE SECRET zz_named (/"
	echo "CREATE SECRET aa_broken_default (TYPE sap_rfc, ASHOST '127.0.0.1', SYSNR '99', CLIENT '001',"
	echo "                                 USER 'nobody', PASSWD 'none', LANG 'EN');"
}
sql_named() { { echo ".output /dev/null"; echo "SET allow_persistent_secrets = false;"; named_preamble; echo ".output"; echo ".mode list"; echo ".header off"; cat; } \
	| "$DUCKDB" $AGENT_OFF -unsigned "$WORK/n.duckdb" 2>&1 | tr -d '\r' | grep -v '^$'; }

echo "PRAGMA sap_rfc_ping;" | sql | grep -q PONG || e2e_skip "A4H not reachable"

# The three newest FLIGHTBOOKING IDocs, read through the default secret.
read -r DFROM DTO < <(echo "SELECT min(DOCNUM) || ' ' || max(DOCNUM) FROM (
    SELECT DOCNUM FROM sap_read_table('EDIDC', FILTER='MESTYP EQ ''FLIGHTBOOKING_CREATEFROMDAT''', COLUMNS=['DOCNUM'])
    ORDER BY DOCNUM DESC LIMIT 3);" | sql)
[ -n "$DTO" ] || e2e_skip "no FLIGHTBOOKING IDocs on the system (run m22_sap_readers.sh first)"
FILTER="sap_idoc_sap_filter(docnum_from := '$DFROM', docnum_to := '$DTO')"

DEF_CONTROL=$(echo "SELECT string_agg(docnum || ':' || status, ' ' ORDER BY docnum) FROM sap_idoc_sap_control($FILTER);" | sql)
DEF_STATUS=$(echo "SELECT count(*) FROM sap_idoc_sap_status($FILTER);" | sql)
DEF_RECORDS=$(echo "SELECT count(*) || ':' || md5(string_agg(hex(raw_record), '' ORDER BY document_key, record_index))
                    FROM sap_idoc_sap_records($FILTER);" | sql)
DEF_DICT=$(echo "SELECT count(*) || ':' || sum(length) FROM sap_idoc_dictionary(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01'));" | sql)
DEF_STRUCT=$(echo "SELECT string_agg(segnam, ' ' ORDER BY nr) FROM sap_idoc_structure(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01'));" | sql)
case "$DEF_RECORDS" in [1-9]*:*) ;; *) e2e_skip "the default session read no records: $DEF_RECORDS" ;; esac

# --- without secret := the call takes the broken default ---------------------------------------
OUT=$(echo "SELECT count(*) FROM sap_idoc_sap_control($FILTER);" | sql_named)
case "$OUT" in *"127.0.0.1:3399"*) OUT="failed on the broken default" ;; esac
e2e_assert_eq "a call without secret := goes to the broken default" "failed on the broken default" "$OUT"

# --- with secret := every reader answers as through the default secret ---------------------------------
OUT=$(echo "SELECT string_agg(docnum || ':' || status, ' ' ORDER BY docnum)
            FROM sap_idoc_sap_control($FILTER, secret := 'zz_named');" | sql_named)
e2e_assert_eq "sap_idoc_sap_control" "$DEF_CONTROL" "$OUT"

OUT=$(echo "SELECT count(*) FROM sap_idoc_sap_status($FILTER, secret := 'zz_named');" | sql_named)
e2e_assert_eq "sap_idoc_sap_status" "$DEF_STATUS" "$OUT"

# batch_size := 1: one EDID4 call per IDoc, each on the child connection
OUT=$(echo "SELECT count(*) || ':' || md5(string_agg(hex(raw_record), '' ORDER BY document_key, record_index))
            FROM sap_idoc_sap_records($FILTER, batch_size := 1, secret := 'zz_named');" | sql_named)
e2e_assert_eq "sap_idoc_sap_records, EDID4 batches on the child connection" "$DEF_RECORDS" "$OUT"

OUT=$(echo "SELECT count(*) || ':' || sum(length)
            FROM sap_idoc_dictionary(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01'), secret := 'zz_named');" | sql_named)
e2e_assert_eq "sap_idoc_dictionary" "$DEF_DICT" "$OUT"

OUT=$(echo "SELECT string_agg(segnam, ' ' ORDER BY nr)
            FROM sap_idoc_structure(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01'), secret := 'zz_named');" | sql_named)
e2e_assert_eq "sap_idoc_structure" "$DEF_STRUCT" "$OUT"

DEF_Q=$(echo "SELECT count(*) FROM sap_idoc_sap_queues('*');" | sql)
OUT=$(echo "SELECT count(*) FROM sap_idoc_sap_queues('*', secret := 'zz_named');" | sql_named)
e2e_assert_eq "sap_idoc_sap_queues" "$DEF_Q" "$OUT"

rm -rf "$WORK"
[ "$E2E_FAILED" -eq 0 ] && echo "secret E2E: PASS" || { echo "secret E2E: FAIL"; exit 1; }
