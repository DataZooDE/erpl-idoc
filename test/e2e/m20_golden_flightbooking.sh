#!/usr/bin/env bash
# DoD — the Definition of Done for the IDoc issue set (erpl#259, erpl-idoc #36-#42).
#
# What an integration team does, end to end, against the LIVE A4H trial, asserting
# SAP truth (SBOOK, EDIDC, EDIDS, EDID4) — no mocks:
#
#   1. persist the dictionary and the segment structure of an EXTENDED IDoc type
#      (FLIGHTBOOKING_CREATEFROMDAT01 + ZFLBOOK01X) for offline use          (#36)
#   2. turn a plain table of bookings into IDoc records: typed values into
#      segments (#38), SEGNUM/PSGNUM/HLEVEL from the structure (#37)
#   3. validate before sending: the partner put two passengers into one booking
#      IDoc, and the type allows one E1BPSBONEW -- it must be stopped         (#40)
#   4. send the valid ones, one transactional unit per IDoc, keeping the TIDs
#      in a DuckDB table, but do not confirm yet — then "crash" and resend with
#      the same TIDs: SAP must not book twice; then confirm         (#42, erpl#259)
#   5. pull back what SAP made of it, incrementally from a watermark: three
#      IDocs in status 53 with a booking each, the unknown flight in 51 with
#      SAP's reason (#41), and the stored segments decode to what was sent (#39)
#
# Matrix: UNIT=trfc|bgrfc (default bgrfc), ERPL_RFC_BACKEND=nwrfc|proto; `make e2e_dod`
# runs all four; `make e2e` runs the default cell with the other m*.sh.
# Needs test/e2e/setup_a4h_idoc.sh to have been run once (it changes a4h).
source "$(dirname "${BASH_SOURCE[0]}")/e2e_common.sh"
e2e_preflight
e2e_flight_fixture

UNIT="${UNIT:-bgrfc}"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/erpl_idoc_dod.XXXXXX")"
DB="$WORK/integration.duckdb"
# A marker unique to this run: passenger names and the control records' ARCKEY carry it.
RUN="DOD$(date +%s | tail -c 8)"
echo "== DoD golden FLIGHTBOOKING: unit=$UNIT backend=${ERPL_RFC_BACKEND:-nwrfc} run=$RUN work=$WORK =="

# Persistent session: every step works on the same DuckDB file, as a real job would.
sql() { { echo ".output /dev/null"; e2e_preamble; echo ".output"; echo ".mode csv"; echo ".header off"; cat; } \
	| "$DUCKDB" -unsigned "$DB" 2>&1; }
# First CSV field of the first result line, CR stripped.
first() { tr -d '\r' | grep -v '^$' | head -1 | cut -d, -f1; }

PING=$(sql <<'SQL'
PRAGMA sap_rfc_ping;
SQL
)
echo "$PING" | grep -q PONG || e2e_skip "A4H not reachable (ping != PONG)"
PROFILE=$(sql <<'SQL' | first
SELECT count(*) FROM sap_read_table('EDP21', FILTER='MESTYP EQ ''FLIGHTBOOKING_CREATEFROMDAT''');
SQL
)
[ "$PROFILE" == "1" ] || e2e_skip "inbound partner profile missing — run test/e2e/setup_a4h_idoc.sh first"

# --- 1. dictionary + structure, persisted ------------------------------------
OUT=$(sql <<SQL
COPY (SELECT * FROM sap_idoc_dictionary(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01', cimtyp := 'ZFLBOOK01X')))
  TO '$WORK/fb.dict.parquet' (FORMAT parquet);
COPY (SELECT * FROM sap_idoc_structure(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01', cimtyp := 'ZFLBOOK01X')))
  TO '$WORK/fb.structure.parquet' (FORMAT parquet);
SELECT hlevel || ':' || parseg FROM read_parquet('$WORK/fb.structure.parquet') WHERE segnam = 'Z1ERPLBOOKX';
SQL
)
e2e_assert_eq "structure: extension segment sits under E1BPSBONEW at level 3" "3:E1BPSBONEW" "$(echo "$OUT" | first)"

# --- 2. business table -> IDoc records ---------------------------------------
# 1-3 book the setup's flight LH 0400 on 2030-12-15; 4 asks for a flight that does
# not exist (SAP: status 51); 5 carries a second passenger in the same IDoc, which the
# IDoc type does not allow (validation must stop it).
OUT=$(sql <<SQL
CREATE TABLE bookings AS SELECT * FROM (VALUES
  (1, 'LH', '0400', DATE '2030-12-15', '00000042', '00000055', 'Y', '$RUN-1', 666.00, DATE '2026-12-01'),
  (2, 'LH', '0400', DATE '2030-12-15', '00000042', '00000055', 'C', '$RUN-2', 1234.50, DATE '2026-12-02'),
  (3, 'LH', '0400', DATE '2030-12-15', '00000042', '00000061', 'Y', '$RUN-3', 0.99, DATE '2026-12-03'),
  (4, 'LH', '0400', DATE '2030-12-16', '00000042', '00000055', 'Y', '$RUN-4', 666.00, DATE '2026-12-04'),
  (5, 'LH', '0400', DATE '2030-12-15', '00000042', '00000055', 'Y', '$RUN-5', 666.00, DATE '2026-12-05')
) t(booking_id, airline, connid, fldate, customer, agency, class, passname, fare, paydate);

-- one row per segment, in document order; numbering comes from the structure
CREATE TABLE segments AS
  SELECT booking_id AS document_key, 1 AS ord, 'E1SBO_CRE' AS segnam,
         sap_idoc_encode_segment('E1SBO_CRE', {reserve_only: '', test_run: ''}, '$WORK/fb.dict.parquet') AS sdata
  FROM bookings
  UNION ALL
  SELECT booking_id, 2, 'E1BPSBONEW',
         sap_idoc_encode_segment('E1BPSBONEW', {airlineid: airline, connectid: connid, flightdate: fldate,
                                 customerid: customer, class: class, agencynum: agency, passname: passname},
                                 '$WORK/fb.dict.parquet')
  FROM bookings WHERE fldate IS NOT NULL
  UNION ALL
  SELECT booking_id, 3, 'Z1ERPLBOOKX',
         sap_idoc_encode_segment('Z1ERPLBOOKX', {ticketref: passname, fare: fare, paydate: paydate},
                                 '$WORK/fb.dict.parquet')
  FROM bookings WHERE fldate IS NOT NULL
  UNION ALL
  SELECT booking_id, 4, 'E1BPSBONEW',
         sap_idoc_encode_segment('E1BPSBONEW', {airlineid: airline, connectid: connid, flightdate: fldate,
                                 customerid: customer, class: class, agencynum: agency, passname: passname || 'B'},
                                 '$WORK/fb.dict.parquet')
  FROM bookings WHERE booking_id = 5;
CREATE TABLE numbered AS SELECT * FROM sap_idoc_number('segments', '$WORK/fb.structure.parquet');

-- records in the shape sap_idoc_read_raw returns: control + data, per document
CREATE TABLE outbound AS
  SELECT booking_id AS document_key, 0 AS record_index, 'control' AS record_type,
         sap_idoc_encode_control(['EDI_DC40', '001', '', '', '', '2', '', '', '',
              'FLIGHTBOOKING_CREATEFROMDAT01', 'ZFLBOOK01X', 'FLIGHTBOOKING_CREATEFROMDAT', '', '', '', '', '',
              'SAPA4H', 'LS', '', 'A4HCLNT001', '', '', 'SAPA4H', 'LS', '', 'A4HCLNT001', '', '',
              '$(date -u +%Y%m%d)', '$(date -u +%H%M%S)', '', '', '',
              '$RUN-' || booking_id, '']) AS raw_record
  FROM bookings
  UNION ALL
  SELECT document_key, segnum, 'data',
         sap_idoc_encode_data_record(segnam, '001', 0, segnum, psgnum, hlevel, sdata)
  FROM numbered;
SELECT count(*) FROM numbered WHERE segnam = 'Z1ERPLBOOKX' AND hlevel = 3;
SQL
)
e2e_assert_eq "numbering: extension segment numbered at level 3 for the 5 bookings" "5" "$(echo "$OUT" | first)"

# --- 3. validate before sending ------------------------------------------------
OUT=$(sql <<SQL
CREATE TABLE problems AS SELECT * FROM sap_idoc_validate('outbound', '$WORK/fb.structure.parquet', '$WORK/fb.dict.parquet');
CREATE TABLE sendable AS SELECT * FROM outbound WHERE document_key NOT IN (SELECT document_key FROM problems WHERE severity = 'error');
SELECT string_agg(DISTINCT document_key || ':' || segnam || ':' || rule, ' ') FROM problems WHERE severity = 'error';
SQL
)
e2e_assert_eq "validate: only booking 5 is stopped, for its second passenger segment" \
	"5:E1BPSBONEW:too_many" "$(echo "$OUT" | first)"

# --- 4. send without confirming, "crash", resend with the same TIDs, confirm --
# The watermark is kept by the job; SAP (a4h) stamps EDIDC in UTC. It is passed to
# the readers as a literal: like sap_rfc_invoke, they compose sap_read_table, whose
# arguments must be constants when the query is bound.
SINCE="$(date -u -d '-1 min' '+%Y-%m-%d %H:%M:%S')"
OUT=$(sql <<SQL
CREATE TABLE sent AS SELECT * FROM sap_idoc_send_records('sendable', unit := '$UNIT', confirm := false);
SELECT count(*) || ':' || count(DISTINCT tid) || ':' || string_agg(DISTINCT status, '|') FROM sent;
SQL
)
e2e_assert_eq "send: 4 IDocs, 4 distinct TIDs, submitted but not confirmed" "4:4:submitted" "$(echo "$OUT" | first)"

OUT=$(sql <<SQL
-- the job restarts and only knows what it persisted: resend every IDoc with its TID
CREATE TABLE resend AS SELECT o.*, s.tid FROM sendable o JOIN sent s USING (document_key);
CREATE TABLE resent AS SELECT * FROM sap_idoc_send_records('resend', unit := '$UNIT', confirm := false);
CREATE TABLE confirmed AS SELECT * FROM sap_rfc_unit_confirm((SELECT tid, unit_type FROM sent));
SELECT (SELECT count(*) FROM resent r JOIN sent s USING (document_key) WHERE r.tid = s.tid) || ':' ||
       (SELECT string_agg(DISTINCT status, '|') FROM confirmed);
SQL
)
e2e_assert_eq "resend: same 4 TIDs accepted, all confirmed" "4:confirmed" "$(echo "$OUT" | first)"

# --- 5. what did SAP make of it? (poll: inbound processing is asynchronous) ---
FILTER="sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT', since := TIMESTAMP '$SINCE')"
STATUS=""
for _ in $(seq 1 30); do
	STATUS=$(sql <<SQL | first
SELECT string_agg(status, '|' ORDER BY arckey) FROM sap_idoc_sap_control($FILTER) WHERE arckey LIKE '$RUN-%';
SQL
)
	case "$STATUS" in *64*|*62*|*50*|"") sleep 2 ;; *) break ;; esac
done
e2e_assert_eq "EDIDC: exactly one IDoc per booking despite the resend; 1-3 posted, 4 failed" \
	"53|53|53|51" "$STATUS"

BOOKED=$(sql <<SQL | first
SELECT count(*) FROM sap_read_table('SBOOK', FILTER='PASSNAME LIKE ''$RUN-%''');
SQL
)
e2e_assert_eq "SBOOK: exactly three bookings, none twice" "3" "$BOOKED"

# The job persists what it pulled; docnums and the next watermark come from there.
OUT=$(sql <<SQL
CREATE TABLE ours AS SELECT * FROM sap_idoc_sap_control($FILTER) WHERE arckey LIKE '$RUN-%';
SELECT min(docnum) || '|' || max(docnum) || '|' ||
       (SELECT docnum FROM ours WHERE arckey = '$RUN-4') || '|' ||
       strftime(max(upddat + updtim), '%Y-%m-%d %H:%M:%S') FROM ours;
SQL
)
IFS='|' read -r DOC_MIN DOC_MAX DOC_FAILED NEXT_SINCE <<<"$(echo "$OUT" | tr -d '\r"' | grep -v '^$' | head -1)"
echo "  docnums $DOC_MIN..$DOC_MAX, failed $DOC_FAILED, next watermark $NEXT_SINCE"

OUT=$(sql <<SQL
-- SAP writes the generic BAPI status and the reason as separate 51 records; the reason names the flight
SELECT count(*) FILTER (WHERE message LIKE '%0400%20301216%') > 0 AND count(*) FILTER (WHERE message LIKE '%travel agency%') = 0
FROM sap_idoc_sap_status(sap_idoc_sap_filter(docnum_from := '$DOC_FAILED', docnum_to := '$DOC_FAILED'))
WHERE status = '51';
SQL
)
e2e_assert_eq "EDIDS: the failed IDoc carries SAP's reason (the flight), not a setup error" "true" "$(echo "$OUT" | first)"

OUT=$(sql <<SQL
-- what SAP stored, decoded with the persisted dictionary, equals what was sent
CREATE TABLE stored AS
  SELECT r.*, CAST(split_part(o.arckey, '-', 2) AS INTEGER) AS booking_id
  FROM sap_idoc_sap_records(sap_idoc_sap_filter(docnum_from := '$DOC_MIN', docnum_to := '$DOC_MAX')) r
  JOIN ours o USING (docnum);
WITH sent_fields AS (
  SELECT document_key AS booking_id, segnam, field_name, value
  FROM sap_idoc_decode_fields('sendable', '$WORK/fb.dict.parquet')),
stored_fields AS (
  SELECT s.booking_id, f.segnam, f.field_name, f.value
  FROM sap_idoc_decode_fields('stored', '$WORK/fb.dict.parquet') f
  JOIN (SELECT DISTINCT document_key, booking_id FROM stored) s USING (document_key))
SELECT (SELECT count(*) FROM (SELECT * FROM sent_fields EXCEPT ALL SELECT * FROM stored_fields)) +
       (SELECT count(*) FROM (SELECT * FROM stored_fields EXCEPT ALL SELECT * FROM sent_fields));
SQL
)
e2e_assert_eq "EDID4: stored segments decode to exactly what was sent (symmetric EXCEPT ALL)" "0" "$(echo "$OUT" | first)"

OUT=$(sql <<SQL
-- the next run starts after this run's high-water mark and sees none of these IDocs
SELECT count(*) FROM sap_idoc_sap_control(sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT',
                                          since := TIMESTAMP '$NEXT_SINCE', exclusive := true))
WHERE arckey LIKE '$RUN-%';
SQL
)
e2e_assert_eq "incremental: nothing of this run is returned after its watermark" "0" "$(echo "$OUT" | first)"

[ "$E2E_FAILED" -eq 0 ] && { echo "DoD E2E: PASS"; rm -rf "$WORK"; } || { echo "DoD E2E: FAIL (work dir kept: $WORK)"; exit 1; }
