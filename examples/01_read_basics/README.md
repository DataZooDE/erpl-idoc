# 01 · Reading an IDoc file

`read_an_idoc.sql` reads one FLIGHTBOOKING IDoc (`test/fixtures/flight.idoc`) five ways:

| Function | You get |
|---|---|
| `sap_idoc_read_control(path)` | the control record: sender, receiver, type, message type, all 36 `EDI_DC40` fields |
| `sap_idoc_read(path)` | every segment generically: `segnum, segnam, psgnum, hlevel, sdata`, with no dictionary needed |
| `sap_idoc_read_segment(path, segnam, dict)` | one segment type as a table with a column per field |
| … `typed := true` | DATS as `DATE`, TIMS as `TIME`, DEC/CURR/QUAN as `DECIMAL` |
| `sap_idoc_read_fields(path, dict)` | every field of every segment, one row each |

A segment's payload (`SDATA`) is 1000 characters of fixed-width fields. The **segment
dictionary** says which field sits where. It is read from SAP once with `sap_idoc_dictionary`
(see [live](../live/)) and kept as a file.

```bash
scripts/run_examples.sh examples/01_read_basics/read_an_idoc.sql
```
