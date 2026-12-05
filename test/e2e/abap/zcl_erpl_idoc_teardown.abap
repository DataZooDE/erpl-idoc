CLASS zcl_erpl_idoc_teardown DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.

CLASS zcl_erpl_idoc_teardown IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    " Undoes what an IDoc e2e run adds to the flight demo data: the future flight
    " zcl_erpl_idoc_setup creates (LH 0400 on 2030-12-15) and every booking on it.
    " erpl's own tests pin flight counts against the demo data (94 flights), so the
    " flight must not outlive the run. The partner profile and ZFLBOOK01X stay: no
    " test counts them. Prints FLIGHT=removed|absent and BOOKINGS=<n>.
    CONSTANTS c_fldate TYPE s_date VALUE '20301215'.
    DELETE FROM sbook WHERE carrid = 'LH' AND connid = '0400' AND fldate = @c_fldate.
    out->write( |BOOKINGS={ sy-dbcnt }| ).
    DELETE FROM sflight WHERE carrid = 'LH' AND connid = '0400' AND fldate = @c_fldate.
    out->write( |FLIGHT={ COND #( WHEN sy-dbcnt > 0 THEN `removed` ELSE `absent` ) }| ).
    COMMIT WORK.
  ENDMETHOD.
ENDCLASS.
