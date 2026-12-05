#!/usr/bin/env bash
# E2E (#36): sap_idoc_structure returns the segment tree of a basic or extended IDoc
# type, and sap_idoc_dictionary carries decimals and the segment's mandatory flag.
#
# Oracles, read independently of the macros:
#   - the tree: EDISYN, SAP's expanded syntax table per (IDOCTYP, CIMTYP) -- what WE30 shows --
#     and IDOCSYN for a basic type SAP has not expanded. IDOCTYPE_READ_COMPLETE adds one
#     segment neither lists: E1IDOCENHANCEMENT, the generic enhancement segment every type
#     accepts, last, at level 1. It is kept: inbound processing accepts it.
#   - decimals: the field's domain in DD01L (the segment structures store every field
#     as CHAR, so DD03L of the segment says 0; the domain is where 15,2 lives)
# Needs test/e2e/setup_a4h_idoc.sh (creates ZFLBOOK01X).
source "$(dirname "${BASH_SOURCE[0]}")/e2e_common.sh"
e2e_preflight

echo "== sap_idoc_structure + dictionary decimals (#36) =="
PING=$(e2e_run_sql <<'SQL'
PRAGMA sap_rfc_ping;
SQL
)
echo "$PING" | grep -q PONG || e2e_skip "A4H not reachable (ping != PONG)"

q() { e2e_run_sql | tr -d '\r' | grep -v '^$'; }

# --- the tree of the extended type equals EDISYN, row for row ---------------------
OURS=$(q <<'SQL'
.mode csv
.header off
SELECT nr || '|' || segnam || '|' || parseg || '|' || hlevel || '|' || occmin || '|' || occmax
FROM sap_idoc_structure(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01', cimtyp := 'ZFLBOOK01X')) ORDER BY nr;
SQL
)
SAP=$(q <<'SQL'
.mode csv
.header off
SELECT CAST(POSNO AS INTEGER) || '|' || SEGTYP || '|' || PARSEG || '|' || CAST(HLEVEL AS INTEGER) || '|' ||
       CAST(OCCMIN AS BIGINT) || '|' || CAST(OCCMAX AS BIGINT)
FROM sap_read_table('EDISYN', FILTER='IDOCTYP = ''FLIGHTBOOKING_CREATEFROMDAT01'' AND CIMTYP = ''ZFLBOOK01X''')
ORDER BY CAST(POSNO AS INTEGER);
SQL
)
ENH="$(echo "$OURS" | tail -1)"
e2e_assert_eq "the generic enhancement segment comes last" "5|E1IDOCENHANCEMENT||1|1|999999" "$ENH"
e2e_assert_eq "structure (FLIGHTBOOKING + ZFLBOOK01X) == EDISYN" "$SAP" "$(echo "$OURS" | grep -v E1IDOCENHANCEMENT)"
e2e_assert_eq "the extension segment sits under E1BPSBONEW at level 3" "3|Z1ERPLBOOKX|E1BPSBONEW|3|1|1" \
	"$(echo "$OURS" | grep Z1ERPLBOOKX)"

# --- a larger basic type: ACC_BILLING02 (SAP's own tree: level-2 segments, no parent) ---
N_OURS=$(q <<'SQL'
.mode csv
.header off
SELECT nr || '|' || segnam || '|' || parseg || '|' || hlevel || '|' || occmin || '|' || occmax
FROM sap_idoc_structure(sap_idoc_params('ACC_BILLING02')) WHERE segnam <> 'E1IDOCENHANCEMENT' ORDER BY nr;
SQL
)
N_SAP=$(q <<'SQL'
.mode csv
.header off
SELECT CAST(NR AS INTEGER) || '|' || SEGTYP || '|' || PARSEG || '|' || CAST(HLEVEL AS INTEGER) || '|' ||
       CAST(OCCMIN AS BIGINT) || '|' || CAST(OCCMAX AS BIGINT)
FROM sap_read_table('IDOCSYN', FILTER='IDOCTYP = ''ACC_BILLING02''') ORDER BY CAST(NR AS INTEGER);
SQL
)
e2e_assert_eq "structure (ACC_BILLING02) == IDOCSYN" "$N_SAP" "$N_OURS"

# --- mandatory comes from the segment definition, not hard-coded false -------------
# From IDOCTYPE_READ_COMPLETE's MUSTFL. (IDOCSYN/EDISYN carry MUSTFL blank for these
# BAPI-generated segments; the API is what WE60 documents and what this follows.)
MAND=$(q <<'SQL'
.mode csv
.header off
SELECT string_agg(segnam || '=' || mandatory, ' ' ORDER BY nr)
FROM sap_idoc_structure(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01', cimtyp := 'ZFLBOOK01X'));
SQL
)
e2e_assert_eq "mandatory segments" "E1SBO_CRE=true E1BPSBONEW=true Z1ERPLBOOKX=false E1BPPAREX=false E1IDOCENHANCEMENT=false" "$MAND"
FMAND=$(q <<'SQL'
.mode csv
.header off
SELECT count(*) FILTER (WHERE mandatory) || ':' || count(*) FILTER (WHERE NOT mandatory)
FROM sap_idoc_dictionary(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01', cimtyp := 'ZFLBOOK01X'))
WHERE segnam IN ('E1BPSBONEW', 'Z1ERPLBOOKX');
SQL
)
e2e_assert_eq "dictionary: fields of E1BPSBONEW mandatory, of Z1ERPLBOOKX not" "10:3" "$FMAND"

# --- decimals: from the field's domain ---------------------------------------------
DEC=$(q <<'SQL'
.mode csv
.header off
SELECT field_name || '=' || coalesce(decimals::VARCHAR, 'NULL')
FROM sap_idoc_dictionary(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01', cimtyp := 'ZFLBOOK01X'))
WHERE segnam = 'Z1ERPLBOOKX' ORDER BY field_pos;
SQL
)
e2e_assert_eq "decimals of Z1ERPLBOOKX (FARE is CURR 15,2)" "TICKETREF=NULL FARE=2 PAYDATE=NULL" "$(echo $DEC)"

MISMATCH=$(q <<'SQL'
.mode csv
.header off
WITH ours AS (SELECT segnam, field_name, decimals FROM sap_idoc_dictionary(sap_idoc_params('ACC_BILLING02'))
              WHERE datatype IN ('DEC', 'CURR', 'QUAN')),
     raw AS (SELECT f.SEGMENTTYP AS segnam, f.FIELDNAME AS field_name, f.DOMNAME AS domname
             FROM sap_rfc_invoke('IDOCTYPE_READ_COMPLETE', sap_idoc_params('ACC_BILLING02')) r, UNNEST(r.PT_FIELDS) t(f)),
     dom AS (SELECT DOMNAME AS domname, CAST(DECIMALS AS INTEGER) AS decimals
             FROM sap_read_table('DD01L', FILTER='AS4LOCAL = ''A'' AND DATATYPE IN (''DEC'',''CURR'',''QUAN'')',
                                 COLUMNS=['DOMNAME', 'DECIMALS']))
SELECT count(*) || ':' || count(*) FILTER (WHERE ours.decimals IS DISTINCT FROM dom.decimals)
FROM ours JOIN raw USING (segnam, field_name) JOIN dom USING (domname);
SQL
)
e2e_assert_eq "ACC_BILLING02: decimals of all 36 DEC/CURR/QUAN fields equal their domain's" "36:0" "$MISMATCH"

# --- persisted, then used with no RFC at all: typed read gives DECIMAL -------------
WORK="$(mktemp -d)"
e2e_run_sql >/dev/null <<SQL
COPY (SELECT * FROM sap_idoc_dictionary(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01', cimtyp := 'ZFLBOOK01X')))
  TO '$WORK/d.parquet' (FORMAT parquet);
COPY (SELECT * FROM sap_idoc_structure(sap_idoc_params('FLIGHTBOOKING_CREATEFROMDAT01', cimtyp := 'ZFLBOOK01X')))
  TO '$WORK/s.parquet' (FORMAT parquet);
SQL
OFFLINE=$({ echo "LOAD '$ERPL_IDOC_EXTENSION';"; echo ".mode csv"; echo ".header off"; cat <<SQL
SELECT (SELECT count(*) FROM read_parquet('$WORK/s.parquet')) || ':' ||
       (SELECT decimals FROM read_parquet('$WORK/d.parquet') WHERE field_name = 'FARE');
SQL
} | "$DUCKDB" -unsigned 2>&1 | tr -d '\r' | grep -v '^$')
e2e_assert_eq "persisted structure + dictionary read back without erpl_rfc" "5:2" "$OFFLINE"
rm -rf "$WORK"

[ "$E2E_FAILED" -eq 0 ] && echo "structure E2E: PASS" || { echo "structure E2E: FAIL"; exit 1; }
