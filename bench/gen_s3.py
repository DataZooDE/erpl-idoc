"""S3 -- an SAP file-port export: one large line-framed UTF-8 file, each data record only as long
as its segment, widths in characters -- the layout of test/fixtures/w43_utf8.idoc, which a4h's
file-port writer produced.

Every IDoc gets its own DOCNUM and ARCKEY and a passenger name, many with umlauts and ß, so
character widths differ from byte widths throughout.

Also writes the same IDocs as IDoc-XML (export.xml), as SAP renders it.

Writes build/bench/s3/export.idoc, export.xml and oracle.json. Usage: python3 bench/gen_s3.py [--idocs N]"""

import argparse
import collections
import csv
import json
import os

import idocfile as I

NAMES = ["Müller, Jörg", "Weiß, Anna", "Çelik, Emre", "Schmidt, Peter", "Großmann, Lüdia",
         "Novák, Zdeněk", "Becker, Lena", "Øster, Åse"]
PASSNAME = (I.SDATA_OFF + 40, 25)


CONTROL_FIELDS = [  # EDI_DC40 (name, offset, length) -- those the template fills
    ("TABNAM", 0, 10), ("MANDT", 10, 3), ("DOCNUM", 13, 16), ("DOCREL", 29, 4), ("STATUS", 33, 2),
    ("DIRECT", 35, 1), ("IDOCTYP", 39, 30), ("MESTYP", 99, 30), ("SNDPOR", 148, 10), ("SNDPRT", 158, 2),
    ("SNDPRN", 162, 10), ("RCVPOR", 263, 10), ("RCVPRT", 273, 2), ("RCVPRN", 277, 10), ("CREDAT", 378, 8),
    ("CRETIM", 386, 6), ("ARCKEY", 434, 70)]


def xml_escape(v):
    return v.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")


def write_xml(out_dir, idocs, lines):
    """The same IDocs as IDoc-XML, as SAP renders it: one root named after the basic type, one <IDOC>
    per document, segments nested, empty fields left out (perf plan phase 5)."""
    fields = collections.defaultdict(list)
    for r in csv.DictReader(open("test/fixtures/flight_dict.csv")):
        fields[r["segnam"]].append((r["field_name"], int(r["offset"]), int(r["length"])))

    def seg_fields(line, segnam):
        sdata = line[I.SDATA_OFF:].ljust(1000)
        out = []
        for name, off, length in fields[segnam]:
            v = sdata[off:off + length].rstrip()
            if v:
                out.append(f"<{name}>{xml_escape(v)}</{name}>")
        return "".join(out)

    ctl, cre, bon = lines
    path = os.path.join(out_dir, "export.xml")
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write('<?xml version="1.0" encoding="utf-8"?>\n<FLIGHTBOOKING_CREATEFROMDAT01>\n')
        for n in range(idocs):
            docnum = 3_000_000 + n
            name = NAMES[n % len(NAMES)]
            c = I.put(I.put_num(ctl, I.C_DOCNUM, docnum), I.C_ARCKEY, f"EXP-{docnum}")
            b = I.put(bon, PASSNAME, name)
            control = "".join(f"<{f}>{xml_escape(c[o:o + l].rstrip())}</{f}>"
                              for f, o, l in CONTROL_FIELDS if c[o:o + l].strip())
            fh.write(f'<IDOC BEGIN="1"><EDI_DC40 SEGMENT="1">{control}</EDI_DC40>'
                     f'<E1SBO_CRE SEGMENT="1">{seg_fields(cre, "E1SBO_CRE")}'
                     f'<E1BPSBONEW SEGMENT="1">{seg_fields(b, "E1BPSBONEW")}</E1BPSBONEW></E1SBO_CRE></IDOC>\n')
        fh.write("</FLIGHTBOOKING_CREATEFROMDAT01>\n")
    return os.path.getsize(path)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--idocs", type=int, default=1_000_000)
    ap.add_argument("--out", default="build/bench/s3")
    a = ap.parse_args()
    lines = open("test/fixtures/w43_utf8.idoc", encoding="utf-8").read().split("\n")[:-1]
    ctl, cre, bon = lines
    os.makedirs(a.out, exist_ok=True)
    per_name = collections.Counter()
    with open(os.path.join(a.out, "export.idoc"), "w", encoding="utf-8", newline="\n") as fh:
        for n in range(a.idocs):
            docnum = 3_000_000 + n
            name = NAMES[n % len(NAMES)]
            per_name[name] += 1
            c = I.put(I.put_num(ctl, I.C_DOCNUM, docnum), I.C_ARCKEY, f"EXP-{docnum}")
            r1 = I.put_num(cre, I.D_DOCNUM, docnum)
            r2 = I.put(I.put_num(bon, I.D_DOCNUM, docnum), PASSNAME, name)
            fh.write(c + "\n" + r1 + "\n" + r2 + "\n")
    size = os.path.getsize(os.path.join(a.out, "export.idoc"))
    xml_bytes = write_xml(a.out, a.idocs, lines)
    json.dump({"idocs": a.idocs, "records": 3 * a.idocs, "bytes": size, "xml_bytes": xml_bytes,
               "per_name": per_name},
              open(os.path.join(a.out, "oracle.json"), "w"), indent=1, ensure_ascii=False)
    print(json.dumps({"idocs": a.idocs, "bytes": size}))


if __name__ == "__main__":
    main()
