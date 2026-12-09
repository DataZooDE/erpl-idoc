#!/usr/bin/env bash
# E2E (#41): sap_idoc_sap_control / _status / _records read what SAP made of IDocs, with
# one constant filter (sap_idoc_sap_filter), incrementally from a watermark.
#
# Three FLIGHTBOOKING IDocs are sent (two book, one asks for a flight that does not exist);
# the readers must agree with EDIDC / EDIDS read directly, substitute EDIDS' message
# variables, return EDID4's segments in the sap_idoc_read_raw shape (so they decode back to
# what was sent), and return nothing of this run after its high-water mark.
# Needs test/e2e/setup_a4h_idoc.sh.
source "$(dirname "${BASH_SOURCE[0]}")/e2e_common.sh"
e2e_preflight
e2e_flight_fixture

RUN="RD$(date +%s | tail -c 8)"
WORK="$(mktemp -d)"
DB="$WORK/r.duckdb"
echo "== SAP-side readers (#41): run=$RUN =="
sql() { { echo ".output /dev/null"; e2e_preamble; echo ".output"; echo ".mode csv"; echo ".header off"; cat; } \
	| "$DUCKDB" -unsigned "$DB" 2>&1 | tr -d '\r' | grep -v '^$'; }

echo "PRAGMA sap_rfc_ping;" | sql | grep -q PONG || e2e_skip "A4H not reachable"
SINCE="$(date -u -d '-1 min' '+%Y-%m-%d %H:%M:%S')"

# --- send three IDocs (plain tRFC units, built with the SQL encoders) -------------------
sql >/dev/null <<SQL
CREATE TABLE b AS SELECT * FROM (VALUES (1, DATE '2030-12-15'), (2, DATE '2030-12-15'), (3, DATE '2030-12-17'))
  t(k, fldate);
CREATE TABLE sent AS SELECT * FROM sap_rfc_invoke_units((
  SELECT k,
    [{'TABNAM': 'EDI_DC40', 'MANDT': '001', 'DIRECT': '2', 'IDOCTYP': 'FLIGHTBOOKING_CREATEFROMDAT01',
      'MESTYP': 'FLIGHTBOOKING_CREATEFROMDAT', 'SNDPOR': 'SAPA4H', 'SNDPRT': 'LS', 'SNDPRN': 'A4HCLNT001',
      'RCVPOR': 'SAPA4H', 'RCVPRT': 'LS', 'RCVPRN': 'A4HCLNT001', 'ARCKEY': '$RUN-' || k}] AS IDOC_CONTROL_REC_40,
    [{'SEGNAM': 'E1SBO_CRE', 'MANDT': '001', 'SEGNUM': '000001', 'PSGNUM': '000000', 'HLEVEL': '01', 'SDATA': ''},
     {'SEGNAM': 'E1BPSBONEW', 'MANDT': '001', 'SEGNUM': '000002', 'PSGNUM': '000001', 'HLEVEL': '02',
      'SDATA': sap_idoc_encode_segment('E1BPSBONEW', {airlineid: 'LH', connectid: 400, flightdate: fldate,
               customerid: 42, class: 'Y', agencynum: 55, passname: '$RUN-' || k}, 'test/fixtures/flight_ext_dict.csv')}]
      AS IDOC_DATA_REC_40
  FROM b), 'IDOC_INBOUND_ASYNCHRONOUS', unit := 'trfc');
SQL

FILTER="sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT', since := TIMESTAMP '$SINCE')"
STATUS=""
for _ in $(seq 1 30); do
	STATUS=$(echo "SELECT string_agg(status, '|' ORDER BY arckey) FROM sap_idoc_sap_control($FILTER) WHERE arckey LIKE '$RUN-%';" | sql)
	case "$STATUS" in *64*|*62*|*50*|"") sleep 2 ;; *) break ;; esac
done
e2e_assert_eq "control: the run's three IDocs, two posted and one failed" "53|53|51" "$STATUS"

# --- control == EDIDC ----------------------------------------------------------------------
OURS=$(echo "SELECT string_agg(docnum || ':' || status || ':' || idoctyp || ':' || mestyp, ' ' ORDER BY docnum)
             FROM sap_idoc_sap_control($FILTER) WHERE arckey LIKE '$RUN-%';" | sql)
SAP=$(echo "SELECT string_agg(DOCNUM || ':' || STATUS || ':' || IDOCTP || ':' || MESTYP, ' ' ORDER BY DOCNUM)
            FROM sap_read_table('EDIDC', FILTER='MESTYP EQ ''FLIGHTBOOKING_CREATEFROMDAT''') WHERE ARCKEY LIKE '$RUN-%';" | sql)
e2e_assert_eq "control == EDIDC" "$SAP" "$OURS"

TYPES=$(echo "SELECT typeof(upddat) || '/' || typeof(updtim) || '/' || typeof(credat) FROM sap_idoc_sap_control($FILTER) LIMIT 1;" | sql)
e2e_assert_eq "dates and times are typed" "DATE/TIME/DATE" "$TYPES"

read -r DMIN DMAX DFAIL < <(echo "SELECT min(docnum) || ' ' || max(docnum) || ' ' || max(docnum) FILTER (WHERE arckey = '$RUN-3')
                                   FROM sap_idoc_sap_control($FILTER) WHERE arckey LIKE '$RUN-%';" | sql)

# --- status: EDIDS with the message variables substituted -----------------------------------
MSG=$(echo "SELECT message FROM sap_idoc_sap_status(sap_idoc_sap_filter(docnum_from := '$DFAIL', docnum_to := '$DFAIL'))
            WHERE status = '51' ORDER BY countr DESC LIMIT 1;" | sql)
RAW=$(echo "SELECT STATXT || '|' || STAPA1 || '|' || STAPA2 FROM sap_read_table('EDIDS', FILTER='DOCNUM EQ ''$DFAIL''')
            WHERE STATUS = '51' ORDER BY COUNTR DESC LIMIT 1;" | sql)
echo "  EDIDS: $RAW -> $MSG"
[ -n "$MSG" ] && [[ "$MSG" != *"&"* ]] && echo "  ok: the 51 status message has its variables filled in" \
	|| { echo "  FAIL: status message [$MSG]"; E2E_FAILED=1; }
P1=$(echo "$RAW" | cut -d'|' -f2)
[[ -z "$P1" || "$MSG" == *"$P1"* ]] && echo "  ok: the message carries STAPA1 ($P1)" \
	|| { echo "  FAIL: STAPA1 [$P1] not in [$MSG]"; E2E_FAILED=1; }
N=$(echo "SELECT count(DISTINCT docnum) FROM sap_idoc_sap_status($FILTER) WHERE docnum BETWEEN '$DMIN' AND '$DMAX';" | sql)
e2e_assert_eq "status by mestyp + watermark covers the run's IDocs" "3" "$N"

# --- records: EDID4 in the sap_idoc_read_raw shape, decoding to what was sent ----------------
NAME=$(echo "CREATE TABLE stored AS SELECT * FROM sap_idoc_sap_records(sap_idoc_sap_filter(docnum_from := '$DMIN', docnum_to := '$DMAX'));
             SELECT string_agg(DISTINCT value, '/' ORDER BY value) FROM sap_idoc_decode_fields('stored', 'test/fixtures/flight_ext_dict.csv')
             WHERE field_name = 'PASSNAME';" | sql)
e2e_assert_eq "records decode to the passengers that were sent" "$RUN-1/$RUN-2/$RUN-3" "$NAME"
SHAPE=$(echo "SELECT count(*) || ':' || count(DISTINCT document_key) || ':' || string_agg(DISTINCT record_type, '/' ORDER BY record_type)
              FROM stored;" | sql)
e2e_assert_eq "records: a control record and 2 segments x 3 IDocs" "9:3:C/D" "$SHAPE"
# the control record is EDIDC's: the same IDoc number, type and ARCKEY
CTL=$(echo "SELECT count(*) FROM (SELECT docnum, sap_idoc_control_fields(raw_record) AS r FROM stored WHERE record_type = 'C') s
            JOIN sap_idoc_sap_control(sap_idoc_sap_filter(docnum_from := '$DMIN', docnum_to := '$DMAX')) c USING (docnum)
            WHERE s.r.docnum = c.docnum AND s.r.idoctyp = c.idoctyp AND trim(s.r.arckey) = c.arckey AND s.r.mandt = c.mandt;" | sql)
e2e_assert_eq "the control records are EDIDC's" "3" "$CTL"

# --- incremental: after this run's high-water mark, none of its IDocs -----------------------
NEXT=$(echo "SELECT strftime(max(upddat + updtim), '%Y-%m-%d %H:%M:%S') FROM sap_idoc_sap_control($FILTER) WHERE arckey LIKE '$RUN-%';" | sql)
LATER=$(echo "SELECT count(*) FROM sap_idoc_sap_control(sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT',
               since := TIMESTAMP '$NEXT', exclusive := true)) WHERE arckey LIKE '$RUN-%';" | sql)
e2e_assert_eq "incremental: nothing of this run after its watermark" "0" "$LATER"
INCL=$(echo "SELECT count(*) > 0 FROM sap_idoc_sap_control(sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT',
              since := TIMESTAMP '$NEXT')) WHERE arckey LIKE '$RUN-%';" | sql)
e2e_assert_eq "the watermark itself is inclusive unless exclusive := true" "true" "$INCL"

rm -rf "$WORK"
[ "$E2E_FAILED" -eq 0 ] && echo "SAP readers E2E: PASS" || { echo "SAP readers E2E: FAIL"; exit 1; }
