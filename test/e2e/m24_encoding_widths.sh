#!/usr/bin/env bash
# E2E / spike (#43): what SAP's file port writes when SDATA holds non-ASCII characters.
#
# An IDoc whose passenger name has umlauts is sent to A4H; then SAP's own file-port writer
# (IDOCS_OUTPUT_TO_FILE, via zcl_erpl_idoc_widths) writes it through a Unicode-format port
# (UTF-8) and through a code page 1100 port. The files are copied out of the container and
# measured; CAPTURE=1 also stores them as test/fixtures/w43_utf8.idoc and w43_1100.idoc.
# Needs docker (a4h container), uvx erpl-adt and test/e2e/setup_a4h_idoc.sh.
source "$(dirname "${BASH_SOURCE[0]}")/e2e_common.sh"
e2e_preflight
command -v docker >/dev/null || e2e_skip "docker not available"
command -v uvx >/dev/null || e2e_skip "uvx (erpl-adt) not available"
docker ps --format '{{.Names}}' | grep -qx a4h || e2e_skip "a4h container not running"

WORK="$(mktemp -d)"
PASS="W43 Müller Äöüß"
echo "== #43 record widths of a UTF-8 and a code page 1100 file port =="
sql() { { echo ".output /dev/null"; e2e_preamble; echo ".output"; echo ".mode list"; echo ".header off"; cat; } \
	| "$DUCKDB" -unsigned 2>&1 | tr -d '\r' | grep -v '^$'; }
echo "PRAGMA sap_rfc_ping;" | sql | grep -q PONG || e2e_skip "A4H not reachable"

RUN="W43-$(date +%s)"
sql >/dev/null <<SQL
CREATE TABLE o AS
  SELECT 1 AS document_key, 0 AS record_index, 'C' AS record_type, sap_idoc_encode_control(['EDI_DC40', '001', '',
    '', '', '2', '', '', '', 'FLIGHTBOOKING_CREATEFROMDAT01', '', 'FLIGHTBOOKING_CREATEFROMDAT', '', '', '', '', '',
    'SAPA4H', 'LS', '', 'A4HCLNT001', '', '', 'SAPA4H', 'LS', '', 'A4HCLNT001', '', '', '', '', '', '', '', '$RUN', '']) AS raw_record
  UNION ALL SELECT 1, 1, 'D', sap_idoc_encode_data_record('E1SBO_CRE', '001', 0, 1, 0, 1, '')
  UNION ALL SELECT 1, 2, 'D', sap_idoc_encode_data_record('E1BPSBONEW', '001', 0, 2, 1, 2,
    sap_idoc_encode_segment('E1BPSBONEW', {airlineid: 'LH', connectid: 400, flightdate: DATE '2030-12-15',
      customerid: 42, class: 'Y', agencynum: 55, passname: '$PASS'}, 'test/fixtures/flight_dict.csv'));
SELECT status FROM sap_idoc_send_records('o', unit := 'trfc');
SQL
sleep 3

export SAP_PASSWORD="$ERPL_SAP_PASSWORD"
ADT(){ timeout 300 uvx erpl-adt --host "$ERPL_SAP_ASHOST" --port 50000 --user "$ERPL_SAP_USER" \
	--client "$ERPL_SAP_CLIENT" --password-env SAP_PASSWORD "$@"; }
ADT object create --type CLAS/OC --name ZCL_ERPL_IDOC_WIDTHS --package '$TMP' --description 'erpl_idoc #43 widths' >/dev/null 2>&1
ADT source write ZCL_ERPL_IDOC_WIDTHS --type CLAS --file test/e2e/abap/zcl_erpl_idoc_widths.abap --activate | grep -v '^Source written' || true
OUT=$(ADT object run ZCL_ERPL_IDOC_WIDTHS 2>&1)
echo "$OUT" | sed 's/^/  sap: /'
echo "$OUT" | grep -q 'ERROR' && { echo "  FAIL: writer"; exit 1; }
for f in utf8 1100; do docker cp "a4h:/tmp/erpl_idoc_w43_$f.idoc" "$WORK/$f.idoc" >/dev/null || { echo "  FAIL: copy $f"; exit 1; }; done

python3 - "$WORK" "$PASS" <<'PY'
import sys
work, passname = sys.argv[1], sys.argv[2]
for name, enc in (("utf8", "utf-8"), ("1100", "latin-1")):
    b = open(f"{work}/{name}.idoc", "rb").read()
    lines = b.split(b"\n")
    if lines and lines[-1] == b"":
        lines.pop()
    print(f"  {name}: {len(b)} bytes, {len(lines)} records, each ends in LF: {b.endswith(b'\\n')}")
    for rec in lines:
        text = rec.decode(enc)
        print(f"    {text[:30].strip():<14} bytes={len(rec):5}  chars={len(text):5}  umlauts={sum(c in 'ÄÖÜäöüß' for c in text)}")
PY
if [ "${CAPTURE:-0}" = "1" ]; then
	cp "$WORK/utf8.idoc" test/fixtures/w43_utf8.idoc
	cp "$WORK/1100.idoc" test/fixtures/w43_1100.idoc
	echo "  captured test/fixtures/w43_utf8.idoc and w43_1100.idoc"
fi
rm -rf "$WORK"
