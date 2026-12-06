# live · The job against SAP

The offline examples prepare IDocs. These three run the integration job against an SAP system,
the a4h trial in this repository's tests:

1. `1_dictionary_from_sap.sql` reads the IDoc type's segment dictionary and segment tree with
   `sap_idoc_dictionary` / `sap_idoc_structure` and keeps them as Parquet. It also checks that
   they still equal the files the offline examples use.
2. `2_send_exactly_once.sql` sends the bookings from example 02 to `IDOC_INBOUND_ASYNCHRONOUS`,
   one bgRFC unit per IDoc:
   - it sends without confirming and keeps the unit IDs in the job's state;
   - it then "crashes" and resends the same records under the same IDs, and SAP posts nothing
     twice;
   - finally it confirms.
3. `3_monitor_status.sql` reads what SAP made of them since the watermark:
   - each IDoc's status (`sap_idoc_sap_control`);
   - the status history with SAP's messages (`sap_idoc_sap_status`);
   - the stored records (`sap_idoc_sap_records`), decoded back to what was sent.

   Then it moves the watermark on.

The job keeps its state (watermark, unit IDs) in `examples/live/out_job_state.duckdb`. The SAP
readers take one constant filter: a watermark from a table reaches them through a variable,
`SET VARIABLE since = (SELECT …)` and then `since := getvariable('since')`.

**Needs:**
- `erpl_rfc`;
- a secret for the system;
- the SAP side prepared for the sender: logical system, inbound partner profile with process
  code `BAPI`, and the flight the bookings book on.

`make examples_live` sets up a4h with `test/e2e/setup_a4h_idoc.sh`, runs the three scripts, and
removes the flight and its bookings afterwards.
