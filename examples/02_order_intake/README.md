# 02 · Order intake from a trading partner

A travel agency sends bookings as a semicolon-separated file (`examples/data/agency_bookings.csv`)
in its own conventions: German dates, travel classes by name, the flight as `LH400`, accented
names. `partner_csv_to_idoc.sql` does what an integration team does with it:

1. **Map** the partner's codes to SAP's with code-list tables: classes, airlines, the agency's
   SAP number. Each code list is a plain table, so a new partner is a few `INSERT`s.
2. **Turn away** what cannot be mapped, with a reason the partner understands: an impossible date
   (`31.02.2030`), an unknown class (`Premium`), an unknown airline.
3. **Build** one `FLIGHTBOOKING_CREATEFROMDAT01` IDoc per accepted booking:
   - `sap_idoc_encode_segment` places typed values as SAP expects: dates as `YYYYMMDD`, NUMC
     zero-padded, text by character;
   - `sap_idoc_number` computes SEGNUM, PSGNUM and HLEVEL from the segment tree.
4. **Check** the IDocs against the type's syntax with `sap_idoc_validate` before anything leaves.
5. **Write** the file for SAP's inbound file port: `COPY … (FORMAT sap_idoc, framing 'lf', dict …)`
   writes one record per line, each as long as its segment, in UTF-8. That's what a Unicode SAP
   reads, and the only shape that can carry the umlauts.

Each IDoc carries the partner's reference in `ARCKEY`, so any later question ("what happened to
AG-1002?") can be traced back. [live](../live/) sends these IDocs into SAP.

```bash
scripts/run_examples.sh examples/02_order_intake/partner_csv_to_idoc.sql
```
