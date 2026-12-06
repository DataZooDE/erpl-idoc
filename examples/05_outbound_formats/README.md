# 05 · Outbound to partners in other formats

The bookings from example 02 go to receivers that don't take flat IDocs: a portal wants CSV, an
API wants JSON with the passenger nested, and another partner wants SAP's IDoc-XML.
`idoc_to_json_csv_xml.sql` produces all three from the flat file. It then converts the XML back
(`sap_idoc_xml_to_records`) and checks, field by field, that nothing was lost.

JSON output uses DuckDB's `json` extension, which a standard DuckDB loads by itself.

```bash
scripts/run_examples.sh examples/05_outbound_formats/idoc_to_json_csv_xml.sql   # after 02
```
