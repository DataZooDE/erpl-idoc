CLASS zcl_erpl_idoc_probe DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.

CLASS zcl_erpl_idoc_probe IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    " Read-only probe of the A4H inbound IDoc configuration the e2e tests rely on.
    " Prints KEY=VALUE lines; changes nothing.
    SELECT SINGLE logsys FROM t000 WHERE mandt = @sy-mandt INTO @DATA(own_ls).
    out->write( |OWN_LOGSYS={ own_ls }| ).

    SELECT COUNT(*) FROM tbdls WHERE logsys = 'A4HCLNT001' INTO @DATA(n_ls).
    out->write( |TBDLS_A4HCLNT001={ n_ls }| ).

    SELECT sndprn, sndprt, mestyp, evcode, inmod FROM edp21
      WHERE mestyp = 'FLIGHTBOOKING_CREATEFROMDAT' INTO TABLE @DATA(p21).
    out->write( |EDP21_FLIGHTBOOKING={ lines( p21 ) }| ).
    LOOP AT p21 INTO DATA(p).
      out->write( |EDP21={ p-sndprn }/{ p-sndprt }/{ p-evcode }/{ p-inmod }| ).
    ENDLOOP.

    SELECT COUNT(*) FROM tede2 WHERE evcode = 'BAPI' INTO @DATA(n_pc).
    out->write( |TEDE2_BAPI={ n_pc }| ).

    SELECT COUNT(*) FROM edp21 INTO @DATA(n21).
    out->write( |EDP21_TOTAL={ n21 }| ).

    SELECT carrid, connid, fldate, seatsmax, seatsocc FROM sflight
      WHERE fldate > @sy-datum ORDER BY fldate INTO TABLE @DATA(fl) UP TO 3 ROWS.
    out->write( |SFLIGHT_FUTURE={ lines( fl ) }| ).
    LOOP AT fl INTO DATA(f).
      out->write( |FLIGHT={ f-carrid }/{ f-connid }/{ f-fldate }/{ f-seatsmax }/{ f-seatsocc }| ).
    ENDLOOP.
    SELECT COUNT(*) FROM sbook INTO @DATA(n_sbook).
    out->write( |SBOOK_TOTAL={ n_sbook }| ).

    " Remote-enabled check of the inbound entry point
    SELECT SINGLE fmode FROM tfdir WHERE funcname = 'IDOC_INBOUND_ASYNCHRONOUS' INTO @DATA(fmode).
    out->write( |IDOC_INBOUND_ASYNCHRONOUS_FMODE={ fmode }| ).
  ENDMETHOD.
ENDCLASS.
