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

    " 3. An extended IDoc type, as customers have them: segment Z1ERPLBOOKX (a text,
    "    a currency amount with 2 decimals, a date) under E1BPSBONEW, in extension
    "    ZFLBOOK01X of FLIGHTBOOKING_CREATEFROMDAT01, assigned to the message type.
    "    A4H ships no extended types at all (EDCIM is empty).
    CONSTANTS: c_seg    TYPE edisegmhd-segtyp VALUE 'Z1ERPLBOOKX',
               c_cimtyp TYPE edi_iapi00-cimtyp VALUE 'ZFLBOOK01X',
               c_basis  TYPE edi_iapi05-idoctyp VALUE 'FLIGHTBOOKING_CREATEFROMDAT01'.
    DATA order TYPE e070-trkorr.

    " SEGMENT_CREATE / EXTTYPE_CREATE pop up the transport-request chooser
    " (TRINT_ORDER_CHOICE, a dump without a GUI) unless the objects are already
    " registered as local objects: register them in $TMP first.
    DATA(local_objects) = VALUE string_table( ( |TABL { c_seg }| ) ( |TABL Z2{ c_seg+2 }000| )
                                              ( |IEXT { c_cimtyp }| ) ).
    LOOP AT local_objects INTO DATA(lo).
      SPLIT lo AT ` ` INTO DATA(lo_type) DATA(lo_name).
      SELECT SINGLE @abap_true FROM tadir
        WHERE pgmid = 'R3TR' AND object = @lo_type AND obj_name = @lo_name INTO @DATA(has_tadir).
      CHECK has_tadir <> abap_true.
      CALL FUNCTION 'TR_TADIR_INTERFACE'
        EXPORTING  wi_tadir_pgmid    = 'R3TR'
                   wi_tadir_object   = CONV tadir-object( lo_type )
                   wi_tadir_obj_name = CONV tadir-obj_name( lo_name )
                   wi_tadir_devclass = '$TMP'
                   wi_tadir_author   = sy-uname
                   wi_test_modus     = ' '
        EXCEPTIONS OTHERS            = 1.
      out->write( |TADIR_{ lo_type }_{ lo_name }={ COND #( WHEN sy-subrc = 0 THEN `created` ELSE |ERROR { sy-msgid } { sy-msgno } { sy-msgv1 }| ) }| ).
      CLEAR has_tadir.
    ENDLOOP.

    SELECT SINGLE @abap_true FROM edisegment WHERE segtyp = @c_seg INTO @DATA(has_seg).
    IF has_seg <> abap_true.
      DATA(seghd) = VALUE edisegmhd( segtyp = c_seg descrp = 'erpl_idoc e2e: booking extension' ).
      DATA segstru_t TYPE STANDARD TABLE OF edisegstru.
      segstru_t = VALUE #( ( segtyp = c_seg pos = 1 fieldname = 'TICKETREF' rollname = 'S_PASSNAME' )
                           ( segtyp = c_seg pos = 2 fieldname = 'FARE'      rollname = 'S_PRICE' )
                           ( segtyp = c_seg pos = 3 fieldname = 'PAYDATE'   rollname = 'S_DATE' ) ).
      DATA segdef TYPE edisegmdef.
      DATA devclass TYPE tadir-devclass VALUE '$TMP'.
      CALL FUNCTION 'SEGMENT_CREATE'
        IMPORTING  segmentdefinition = segdef
        TABLES     segmentstructure  = segstru_t
        CHANGING   segmentheader     = seghd
                   devclass          = devclass
                   order             = order
        EXCEPTIONS OTHERS            = 1.
      IF sy-subrc <> 0.
        out->write( |SEGMENT=ERROR { sy-msgid } { sy-msgno } { sy-msgv1 } { sy-msgv2 }| ).
        RETURN.
      ENDIF.
      " Not released (SEGMENTDEFINITION_CLOSE): releasing always records a transport
      " entry (TRANSPORT_EDCNVAPLRL), which needs a request. Unreleased works locally.
      out->write( |SEGMENT=created { segdef-segdef }| ).
    ELSE.
      out->write( |SEGMENT=ok| ).
    ENDIF.

    SELECT SINGLE @abap_true FROM edcim WHERE cimtyp = @c_cimtyp INTO @DATA(has_ext).
    IF has_ext <> abap_true.
      DATA(attr) = VALUE edi_iapi05( descrp = 'erpl_idoc e2e: booking extension'
                                     idoctyp = c_basis ). " PRETYP = predecessor extension
      DATA syntax TYPE STANDARD TABLE OF edi_iapi03.
      " Rows are grouped by reference segment (REFSEGTYP = the basic segment the
      " extension hangs under) and each group is checked as a tree of its own
      " (EXTTYPE_INTEGRITY_CHECK / FA1_TEST_SYNTAX): a segment directly under the
      " reference segment has no PARSEG, PARPNO 0 and level 1 within the group.
      syntax = VALUE #( ( refsegtyp = 'E1BPSBONEW' nr = 1 segtyp = c_seg parseg = ''
                          parpno = 0 parflg = '' mustfl = '' occmin = 1 occmax = 1 hlevel = 1 ) ).
      DATA ext_attr TYPE edi_iapi01.
      CALL FUNCTION 'EXTTYPE_CREATE'
        EXPORTING  pi_cimtyp     = c_cimtyp
                   pi_attributes = attr
                   pi_devclass   = '$TMP'
        IMPORTING  pe_attributes = ext_attr
        TABLES     pt_syntax     = syntax
        CHANGING   pc_order      = order
        EXCEPTIONS OTHERS        = 1.
      IF sy-subrc <> 0.
        out->write( |EXTENSION=ERROR { sy-msgid } { sy-msgno } { sy-msgv1 } { sy-msgv2 }| ).
        RETURN.
      ENDIF.
      out->write( |EXTENSION=created| ).  " not released either, see SEGMENT
    ELSE.
      out->write( |EXTENSION=ok| ).
    ENDIF.

    SELECT SINGLE @abap_true FROM edimsg
      WHERE mestyp = @c_mestyp AND idoctyp = @c_basis AND cimtyp = @c_cimtyp INTO @DATA(has_msg).
    IF has_msg <> abap_true.
      DATA(msg) = VALUE edimsg( mestyp = c_mestyp idoctyp = c_basis cimtyp = c_cimtyp released = '620' ).
      INSERT edimsg FROM @msg.
      out->write( |EXTENSION_MESTYP={ COND #( WHEN sy-subrc = 0 THEN `created` ELSE |ERROR { sy-subrc }| ) }| ).
    ELSE.
      out->write( |EXTENSION_MESTYP=ok| ).
    ENDIF.

    COMMIT WORK AND WAIT.
  ENDMETHOD.
ENDCLASS.
