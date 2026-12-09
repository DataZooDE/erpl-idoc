-- ============================================================================
-- Live 3: what did SAP make of them? Status, messages, and what SAP stored
-- ============================================================================
-- The monitoring half of the job: every IDoc SAP received since the watermark
-- (EDIDC), found by its ARCKEY, its status history with SAP's messages (EDIDS) -- 53 posted, 51
-- failed and why -- and the records SAP stored (EDID4), decoded back to the
-- fields that were sent. Then the watermark moves on, so the next run sees
-- only what is new.
--
-- The readers take one constant filter. A watermark kept in a table reaches
-- them through a variable: SET VARIABLE ... = (SELECT ...), then getvariable().
--
-- Run after live 2 (scripts/run_examples.sh --live).
-- ============================================================================

ATTACH 'examples/live/out_job_state.duckdb' AS job;
SET VARIABLE since = (SELECT since FROM job.watermark);

-- give SAP's inbound processing a moment (it posts the bookings right away)
.shell sleep 8

CREATE OR REPLACE TABLE arrived AS
SELECT * FROM sap_idoc_sap_control(sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT',
                                                       since := getvariable('since')))   -- inclusive
WHERE arckey IN ('AG-1001', 'AG-1002', 'AG-1003');

SELECT docnum, arckey, status, upddat, updtim FROM arrived ORDER BY arckey;

-- the status history of each, with SAP's message text
SET VARIABLE first_doc = (SELECT min(docnum) FROM arrived);
SET VARIABLE last_doc = (SELECT max(docnum) FROM arrived);
CREATE OR REPLACE TABLE history AS
SELECT * FROM sap_idoc_sap_status(sap_idoc_sap_filter(mestyp := 'FLIGHTBOOKING_CREATEFROMDAT',
                                                      docnum_from := getvariable('first_doc'),
                                                      docnum_to := getvariable('last_doc')))
WHERE docnum IN (SELECT docnum FROM arrived);
SELECT docnum, countr, status, message FROM history ORDER BY docnum, countr;

-- what SAP stored, decoded with the same dictionary
CREATE OR REPLACE TABLE stored AS
SELECT * FROM sap_idoc_sap_records(sap_idoc_sap_filter(docnum_from := getvariable('first_doc'),
                                                       docnum_to := getvariable('last_doc')));

-- the next run starts where this one ended -- or where it started, if nothing arrived
UPDATE job.watermark SET since = coalesce((SELECT max(upddat + updtim) FROM arrived), since);

-- --- checks --------------------------------------------------------------------
SELECT CASE WHEN (SELECT string_agg(arckey || '=' || status, ' ' ORDER BY arckey) FROM arrived)
                 = 'AG-1001=53 AG-1002=53 AG-1003=53'
            THEN 'PASS each booking arrived once and was posted (status 53), the resend notwithstanding'
            ELSE error('FAIL statuses: ' || coalesce((SELECT string_agg(arckey || '=' || status, ' ' ORDER BY arckey)
                                               FROM arrived), '(none)')) END AS check_status;

SELECT CASE WHEN (SELECT string_agg(DISTINCT value, ',' ORDER BY value)
                  FROM sap_idoc_decode_fields('stored', 'test/fixtures/flight_dict.csv') WHERE field_name = 'PASSNAME')
                 = 'Anna Müller,Jörg Weiß,Zoë Lefèvre'
            THEN 'PASS SAP stored the passengers as sent, accents and all'
            ELSE error('FAIL stored records') END AS check_stored;

SELECT CASE WHEN (SELECT count(*) FROM history WHERE status = '53' AND message <> '') = 3
            THEN 'PASS every posting carries SAP''s message'
            ELSE error('FAIL messages') END AS check_messages;
