#!/usr/bin/env bash
# The files the docs and examples refer to, copied into a scratch directory ($1) so every
# SQL block can run there exactly as written. Run from the repository root.
#
#   flight.idoc            one FLIGHTBOOKING_CREATEFROMDAT01 IDoc (fixed width)
#   flight_utf8.idoc       the same with 'Müller €' as passenger (UTF-8, fixed width)
#   flight_latin1.idoc     the same, written in latin-1
#   flight.xml             the same as IDoc-XML
#   flight.dict.csv        its segment dictionary         (+ .parquet)
#   flight.structure.csv   its segment tree               (+ .parquet)
#   pos.idoc               WPUBON01, POS sales receipts    pos.dict.csv / pos.structure.csv
#   billing.idoc           ACC_BILLING02, billing documents billing.dict.csv / billing.structure.csv
#   address.idoc           ADRMAS03, address master        address.dict.csv / address.structure.csv
#   inbox/*.idoc           a folder of mixed IDoc files (every corpus type)
#   sap_port_utf8.idoc     written by a Unicode SAP's file port (LF, segment-length records)
set -euo pipefail
out="$1"
mkdir -p "$out/inbox"
f=test/fixtures; c=test/fixtures/idocs
cp "$f/flight.idoc" "$f/flight_utf8.idoc" "$f/flight_latin1.idoc" "$f/flight.xml" "$out/"
cp "$f/flight_dict.csv" "$out/flight.dict.csv"
cp "$c/FLIGHTBOOKING_CREATEFROMDAT01.structure.csv" "$out/flight.structure.csv"
cp "$f/w43_utf8.idoc" "$out/sap_port_utf8.idoc"
for pair in "pos WPUBON01" "billing ACC_BILLING02" "address ADRMAS03"; do
    set -- $pair
    cp "$c/$2.idoc" "$out/$1.idoc"; cp "$c/$2.dict.csv" "$out/$1.dict.csv"; cp "$c/$2.structure.csv" "$out/$1.structure.csv"
done
for t in "$c"/*.idoc; do cp "$t" "$out/inbox/"; done
duck="${DUCKDB:-build/debug/duckdb}"
"$duck" :memory: >/dev/null <<SQL
COPY (FROM read_csv_auto('$out/flight.dict.csv')) TO '$out/flight.dict.parquet';
COPY (FROM read_csv_auto('$out/flight.structure.csv')) TO '$out/flight.structure.parquet';
SQL
