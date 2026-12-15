#!/usr/bin/env bash
# The files the docs refer to, under the short names the docs use, copied into a directory ($1).
# Follow the guides and the README there:
#
#   bash scripts/doc_snippets/fixtures.sh ~/idoc-docs && cd ~/idoc-docs
#
# make check_docs runs every SQL block of the docs in such a directory. Run from the repository root.
# The dictionaries and segment trees are real (read from an SAP system); the SDATA of pos.idoc,
# billing.idoc, address.idoc and the inbox/ files is placeholder data, so their fields read as
# nonsense -- build your own IDocs to see real values (guide 3).
#
#   flight.idoc            one FLIGHTBOOKING_CREATEFROMDAT01 IDoc (fixed width)
#   flight_utf8.idoc       a booking for 'Müller €' (UTF-8, fixed width)
#   flight_latin1.idoc     a booking whose name has the bytes 0x80 and 0x9F: € and Ÿ in cp1252,
#                          control characters in latin-1
#   truncated.idoc         a fixed-width file cut in the middle of a record
#   flight.xml             the same as IDoc-XML
#   flight.dict.csv        its segment dictionary         (+ .parquet)
#   flight.structure.csv   its segment tree               (+ .parquet)
#   pos.idoc               WPUBON01, POS sales receipts    pos.dict.csv / pos.structure.csv
#   billing.idoc           ACC_BILLING02, billing documents billing.dict.csv / billing.structure.csv
#   address.idoc           ADRMAS03, address master        address.dict.csv / address.structure.csv
#   inbox/*.idoc           a folder of mixed IDoc files (every corpus type)
#   sap_port_utf8.idoc     written by a Unicode SAP's file port (LF, segment-length records)
#   sap_port_zmatmas05.idoc  a ZMATMAS05 IDoc as SAP's file port wrote it (segment definitions in SEGNAM)
#   zmatmas05.dict.csv     its segment dictionary          zmatmas05.structure.csv
#
# Where each comes from in the repository: flight.idoc, flight_utf8.idoc, flight_latin1.idoc,
# flight.xml, truncated.idoc -> test/fixtures/; flight.dict.csv -> test/fixtures/flight_dict.csv;
# flight.structure.csv -> test/fixtures/idocs/FLIGHTBOOKING_CREATEFROMDAT01.structure.csv;
# pos/billing/address.* -> test/fixtures/idocs/{WPUBON01,ACC_BILLING02,ADRMAS03}.*;
# sap_port_utf8.idoc -> test/fixtures/w43_utf8.idoc; sap_port_zmatmas05.idoc, zmatmas05.* ->
# test/fixtures/sap_port_zmatmas05.idoc, zmatmas05_dict.csv, zmatmas05.structure.csv; inbox/ -> test/fixtures/idocs/*.idoc.
set -euo pipefail
out="$1"
mkdir -p "$out/inbox"
f=test/fixtures; c=test/fixtures/idocs
cp "$f/flight.idoc" "$f/flight_utf8.idoc" "$f/flight_latin1.idoc" "$f/flight.xml" "$f/truncated.idoc" "$out/"
cp "$f/flight_dict.csv" "$out/flight.dict.csv"
cp "$c/FLIGHTBOOKING_CREATEFROMDAT01.structure.csv" "$out/flight.structure.csv"
cp "$f/w43_utf8.idoc" "$out/sap_port_utf8.idoc"
cp "$f/sap_port_zmatmas05.idoc" "$out/"
cp "$f/zmatmas05_dict.csv" "$out/zmatmas05.dict.csv"
cp "$f/zmatmas05.structure.csv" "$out/zmatmas05.structure.csv"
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
