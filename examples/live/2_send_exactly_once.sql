-- ============================================================================
-- Live 2: send the partner's bookings into SAP -- exactly once, even after a crash
-- ============================================================================
-- Example 02 turned a travel agency's CSV into three FLIGHTBOOKING IDocs. Now
-- they go to SAP's IDOC_INBOUND_ASYNCHRONOUS, one transactional unit (here:
-- bgRFC) per IDoc. A unit has an ID; SAP runs a unit once and recognises a
-- resend under the same ID until the sender confirms it. So the job
--   1. remembers where SAP's IDoc numbers stood (the watermark),
--   2. sends WITHOUT confirming and stores the unit IDs,
--   3. "crashes" and, on restart, sends the same records with the same IDs:
--      SAP must not post anything twice,
--   4. confirms.
-- The job's state lives in a DuckDB file, as a scheduled job's would.
--
-- Needs: erpl_rfc, a secret, and the inbound partner profile + the flight
-- (test/e2e/setup_a4h_idoc.sh). Run after example 02:
--   scripts/run_examples.sh --live
-- ============================================================================

ATTACH 'examples/live/out_job_state.duckdb' AS job;
CREATE OR REPLACE TABLE job.watermark AS
SELECT coalesce(max(upddat + updtim), TIMESTAMP '2000-01-01') AS since
FROM sap_idoc_sap_control(sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT'));

-- the records, exactly as example 02 wrote them for the file port
CREATE OR REPLACE TABLE outbound AS
SELECT * FROM sap_idoc_read_raw('examples/02_order_intake/out_bookings.idoc');

-- 2. send, do not confirm; keep the unit IDs
CREATE OR REPLACE TABLE job.sent AS
SELECT * FROM sap_idoc_send_records('outbound', unit := 'bgrfc', confirm := false);

SELECT * FROM job.sent ORDER BY document_key;

-- 3. the restart: the same records, each with the unit ID it was sent under
CREATE OR REPLACE TABLE resend AS
SELECT o.*, s.tid FROM outbound o JOIN job.sent s USING (document_key);
CREATE OR REPLACE TABLE job.resent AS
SELECT * FROM sap_idoc_send_records('resend', unit := 'bgrfc', confirm := false);

-- 4. confirm: from now on SAP may forget the IDs
CREATE OR REPLACE TABLE job.confirmed AS
SELECT * FROM sap_rfc_unit_confirm((SELECT tid, unit_type, queue FROM job.sent));

-- --- checks --------------------------------------------------------------------
SELECT CASE WHEN (SELECT count(*) || ':' || count(DISTINCT tid) || ':' || string_agg(DISTINCT status, '|')
                  FROM job.sent) = '3:3:submitted'
            THEN 'PASS three IDocs, three units, submitted and not yet confirmed'
            ELSE error('FAIL send') END AS check_sent;

SELECT CASE WHEN (SELECT count(*) FROM job.resent r JOIN job.sent s USING (document_key) WHERE r.tid = s.tid) = 3
            THEN 'PASS the resend used the same unit IDs'
            ELSE error('FAIL resend IDs') END AS check_resend;

SELECT CASE WHEN (SELECT string_agg(DISTINCT status, '|') FROM job.confirmed) = 'confirmed'
            THEN 'PASS all three units confirmed'
            ELSE error('FAIL confirm') END AS check_confirmed;
