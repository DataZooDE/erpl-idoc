CLASS zcl_erpl_idoc_widths DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.

CLASS zcl_erpl_idoc_widths IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    " #43: what an SAP file port writes when SDATA holds non-ASCII characters.
    "
    " SAP's file-port writer is IDOCS_OUTPUT_TO_FILE (function group EDI7, FORM WRITE_TO_FILE
    " in LEDI7F11). Per port it opens the file with
    "   Unicode format:     OPEN DATASET ... FOR OUTPUT IN TEXT MODE ENCODING UTF-8
    "   non-Unicode + cp:   OPEN DATASET ... FOR OUTPUT IN LEGACY TEXT MODE CODE PAGE cp
    " and writes every record with
    "   TRANSFER edi_dc40 TO file LENGTH 524.
    "   TRANSFER edi_dd40 TO file LENGTH seglen + 63.
    " This class executes exactly those statements on this system for the newest IDoc whose
    " ARCKEY starts with 'W43-', once per mode, so the widths come from this kernel. (The
    " writer itself sends only outbound IDocs ready for dispatch, which needs an outbound
    " partner profile; the statements that decide the bytes are the same.)
    DATA: ctrl TYPE edidc,
          recs TYPE STANDARD TABLE OF edidd,
          dc40 TYPE edi_dc40,
          dd40 TYPE edi_dd40,
          seglen TYPE i.

    SELECT docnum FROM edidc WHERE arckey LIKE 'W43-%'
      ORDER BY docnum DESCENDING INTO @DATA(docnum) UP TO 1 ROWS.
    ENDSELECT.
    IF sy-subrc <> 0.
      out->write( `ERROR: no IDoc with ARCKEY W43-*` ).
      RETURN.
    ENDIF.
    CALL FUNCTION 'IDOC_READ_COMPLETELY'
      EXPORTING  document_number = docnum
      IMPORTING  idoc_control    = ctrl
      TABLES     int_edidd       = recs
      EXCEPTIONS OTHERS          = 1.
    IF sy-subrc <> 0.
      out->write( `ERROR: IDOC_READ_COMPLETELY failed` ).
      RETURN.
    ENDIF.
    out->write( |DOCNUM={ docnum } SEGMENTS={ lines( recs ) }| ).

    MOVE-CORRESPONDING ctrl TO dc40.
    dc40-tabnam  = 'EDI_DC40'.
    dc40-idoctyp = ctrl-idoctp.

    DO 2 TIMES.
      DATA(path) = COND string( WHEN sy-index = 1 THEN `/tmp/erpl_idoc_w43_utf8.idoc`
                                                  ELSE `/tmp/erpl_idoc_w43_1100.idoc` ).
      IF sy-index = 1.
        OPEN DATASET path FOR OUTPUT IN TEXT MODE ENCODING UTF-8.
      ELSE.
        OPEN DATASET path FOR OUTPUT IN LEGACY TEXT MODE CODE PAGE '1100'.
      ENDIF.
      IF sy-subrc <> 0.
        out->write( |ERROR: cannot open { path }| ).
        RETURN.
      ENDIF.
      TRANSFER dc40 TO path LENGTH 524.
      LOOP AT recs INTO DATA(rec).
        MOVE-CORRESPONDING rec TO dd40.
        dd40-docnum = ctrl-docnum.
        " SEGLEN: the characters of the segment's DDIC structure (what the writer reads)
        seglen = cl_abap_typedescr=>describe_by_name( rec-segnam )->length
                 / cl_abap_char_utilities=>charsize.
        DATA(len) = seglen + 63.
        TRANSFER dd40 TO path LENGTH len.
      ENDLOOP.
      CLOSE DATASET path.
      out->write( |FILE={ path }| ).
    ENDDO.
  ENDMETHOD.
ENDCLASS.
