-- ============================================================================
-- Live 2: send the partner's bookings into SAP -- exactly once, even after a crash
-- ============================================================================
-- Example 02 turned a travel agency's CSV into three FLIGHTBOOKING IDocs. Now
-- they go to SAP's IDOC_INBOUND_ASYNCHRONOUS, one transactional unit (bgRFC)
-- per IDoc. SAP runs a unit once and recognises a resend under the same ID until
-- the sender confirms it -- so the ID must be stored BEFORE the unit is sent.
-- A bgRFC unit ID is a GUID (32 hex characters) the sender may choose. The job
--   1. remembers where SAP's IDocs stood (the watermark, for live 3),
--   2. generates the unit IDs and stores them with the records in its database,
--   3. sends under those IDs without confirming,
--   4. "crashes" and runs the send again: same IDs, SAP posts nothing twice,
--   5. confirms.
-- Every step keeps what an earlier run stored, so the script can be rerun.
--
-- Needs: erpl_rfc, a secret, and the inbound partner profile + the flight
-- (test/e2e/setup_a4h_idoc.sh). Run after example 02:
--   scripts/run_examples.sh --live
-- ============================================================================

ATTACH 'examples/live/out_job_state.duckdb' AS job;
USE job;

-- 1. the watermark: where SAP's IDocs of this message type stood before this run
CREATE TABLE IF NOT EXISTS watermark AS
SELECT coalesce(max(upddat + updtim), TIMESTAMP '2000-01-01') AS since
FROM sap_idoc_sap_control(sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT'));

-- 2. the records, exactly as example 02 wrote them for the file port, each IDoc with its own
--    unit ID -- stored before anything is sent
CREATE TABLE IF NOT EXISTS outbound AS
SELECT r.*, i.tid
FROM sap_idoc_read_raw('examples/02_order_intake/out_bookings.idoc') r
JOIN (SELECT document_key, upper(replace(gen_random_uuid()::VARCHAR, '-', '')) AS tid
      FROM (SELECT DISTINCT document_key FROM sap_idoc_read_raw('examples/02_order_intake/out_bookings.idoc'))) i
  USING (document_key);

-- 3. send under the stored IDs, do not confirm yet
CREATE OR REPLACE TABLE sent AS
SELECT * FROM sap_idoc_send_records('outbound', unit := 'bgrfc', confirm := false);
SELECT * FROM sent ORDER BY document_key;

-- 4. the restart after a crash: the same statement again, the same IDs
CREATE OR REPLACE TABLE resent AS
SELECT * FROM sap_idoc_send_records('outbound', unit := 'bgrfc', confirm := false);

-- 5. confirm: from now on SAP may forget the IDs
CREATE OR REPLACE TABLE confirmed AS
SELECT * FROM sap_rfc_unit_confirm((SELECT tid, unit_type, queue FROM sent));

-- --- checks --------------------------------------------------------------------
SELECT CASE WHEN (SELECT count(*) || ':' || count(DISTINCT tid) || ':' || string_agg(DISTINCT status, '|')
                  FROM sent) = '3:3:submitted'
            THEN 'PASS three IDocs, three units, submitted and not yet confirmed'
            ELSE error('FAIL send') END AS check_sent;

SELECT CASE WHEN (SELECT count(*) FROM sent s JOIN (SELECT DISTINCT document_key, tid FROM outbound) o
                  USING (document_key) WHERE s.tid = o.tid) = 3
             AND (SELECT count(*) FROM resent r JOIN sent s USING (document_key) WHERE r.tid = s.tid) = 3
            THEN 'PASS both sends used the IDs stored before the first one'
            ELSE error('FAIL unit IDs') END AS check_ids;

SELECT CASE WHEN (SELECT string_agg(DISTINCT status, '|') FROM confirmed) = 'confirmed'
            THEN 'PASS all three units confirmed'
            ELSE error('FAIL confirm') END AS check_confirmed;
