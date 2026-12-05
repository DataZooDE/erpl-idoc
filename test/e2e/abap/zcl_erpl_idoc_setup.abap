CLASS zcl_erpl_idoc_setup DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.

CLASS zcl_erpl_idoc_setup IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    " Idempotent A4H setup for the IDoc send/receive e2e tests. Safe to run again:
    " each step checks first and prints KEY=ok|created|ERROR.
    "
    " 1. Inbound partner profile (WE20): logical system A4HCLNT001 may send
    "    FLIGHTBOOKING_CREATEFROMDAT, process code BAPI, triggered immediately, so
    "    an inbound IDoc posts a booking in SBOOK (status 53) or fails (51).
    " 2. A future flight to book on: the demo data ends in 2017 and the booking
    "    BAPI refuses past flights. LH 0400 on 2030-12-15 with room for 9999.
    CONSTANTS: c_partner TYPE edipsndprn VALUE 'A4HCLNT001',
               c_mestyp  TYPE edipmestyp VALUE 'FLIGHTBOOKING_CREATEFROMDAT',
               c_fldate  TYPE s_date     VALUE '20301215'.

    SELECT SINGLE @abap_true FROM edpp1
      WHERE parnum = @c_partner AND partyp = 'LS' INTO @DATA(has_partner).
    IF has_partner <> abap_true.
      DATA(pp1) = VALUE edpp1( parnum = c_partner partyp = 'LS' matlvl = 'A'
                               usrtyp = 'US' usrkey = sy-uname usrlng = sy-langu ).
      CALL FUNCTION 'EDI_AGREE_PARTNER_INSERT'
        EXPORTING  rec_edpp1 = pp1
        EXCEPTIONS OTHERS    = 1.
      out->write( |PARTNER={ COND #( WHEN sy-subrc = 0 THEN `created` ELSE |ERROR { sy-subrc }| ) }| ).
    ELSE.
      out->write( |PARTNER=ok| ).
    ENDIF.

    SELECT SINGLE @abap_true FROM edp21
      WHERE sndprn = @c_partner AND sndprt = 'LS' AND mestyp = @c_mestyp INTO @DATA(has_in).
    IF has_in <> abap_true.
      DATA(p21) = VALUE edp21( sndprn = c_partner sndprt = 'LS' mestyp = c_mestyp
                               evcode = 'BAPI' inmod = '1'
                               usrtyp = 'US' usrkey = sy-uname usrlng = sy-langu ).
      CALL FUNCTION 'EDI_AGREE_IN_MESSTYPE_INSERT'
        EXPORTING  rec_edp21 = p21
        EXCEPTIONS OTHERS    = 1.
      out->write( |INBOUND_PROFILE={ COND #( WHEN sy-subrc = 0 THEN `created` ELSE |ERROR { sy-subrc }| ) }| ).
    ELSE.
      out->write( |INBOUND_PROFILE=ok| ).
    ENDIF.

    SELECT SINGLE @abap_true FROM sflight
      WHERE carrid = 'LH' AND connid = '0400' AND fldate = @c_fldate INTO @DATA(has_flight).
    IF has_flight <> abap_true.
      SELECT * FROM sflight WHERE carrid = 'LH' AND connid = '0400'
        ORDER BY fldate DESCENDING INTO @DATA(fl) UP TO 1 ROWS.
      ENDSELECT.
      IF sy-subrc <> 0.
        out->write( |FLIGHT=ERROR no LH 0400 template| ).
      ELSE.
        fl-fldate = c_fldate.
        fl-seatsmax = 9999. fl-seatsocc = 0.
        fl-seatsocc_b = 0. fl-seatsocc_f = 0. fl-paymentsum = 0.
        INSERT sflight FROM @fl.
        out->write( |FLIGHT={ COND #( WHEN sy-subrc = 0 THEN `created` ELSE |ERROR { sy-subrc }| ) }| ).
      ENDIF.
    ELSE.
      out->write( |FLIGHT=ok| ).
    ENDIF.

    COMMIT WORK AND WAIT.
  ENDMETHOD.
ENDCLASS.
