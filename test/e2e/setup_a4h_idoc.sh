#!/usr/bin/env bash
# Idempotent A4H setup for the IDoc send/receive e2e tests (m20+): the inbound
# partner profile for FLIGHTBOOKING_CREATEFROMDAT (process code BAPI, immediate)
# a future flight to book on, and an extended type ZFLBOOK01X (segment Z1ERPLBOOKX). Deploys and runs test/e2e/abap/zcl_erpl_idoc_setup
# via erpl-adt. Safe to run before every e2e run; prints KEY=ok|created|ERROR.
#
# Not run automatically by `make e2e`: it changes the shared a4h system.
source "$(dirname "${BASH_SOURCE[0]}")/e2e_common.sh"
command -v uvx >/dev/null || { echo "uvx (erpl-adt) not available"; exit 1; }

export SAP_PASSWORD="$ERPL_SAP_PASSWORD"
ADT(){ timeout 300 uvx erpl-adt --host "$ERPL_SAP_ASHOST" --port 50000 --user "$ERPL_SAP_USER" \
        --client "$ERPL_SAP_CLIENT" --password-env SAP_PASSWORD "$@"; }

ADT object create --type CLAS/OC --name ZCL_ERPL_IDOC_SETUP --package '$TMP' \
        --description 'erpl_idoc e2e setup' >/dev/null 2>&1
ADT source write ZCL_ERPL_IDOC_SETUP --type CLAS --file test/e2e/abap/zcl_erpl_idoc_setup.abap --activate \
        | grep -v '^Source written' || true
OUT=$(ADT object run ZCL_ERPL_IDOC_SETUP 2>&1)
echo "$OUT"
echo "$OUT" | grep -q 'ERROR' && exit 1
echo "$OUT" | grep -q '^EXTENSION_MESTYP=' || exit 1
exit 0
