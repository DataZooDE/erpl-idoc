"""S3 -- an SAP file-port export: one large line-framed UTF-8 file, each data record only as long
as its segment, widths in characters -- the layout of test/fixtures/w43_utf8.idoc, which a4h's
file-port writer produced.

Every IDoc gets its own DOCNUM and ARCKEY and a passenger name, many with umlauts and ß, so
character widths differ from byte widths throughout.

Writes build/bench/s3/export.idoc and oracle.json. Usage: python3 bench/gen_s3.py [--idocs N]"""

import argparse
import collections
import json
import os

import idocfile as I

NAMES = ["Müller, Jörg", "Weiß, Anna", "Çelik, Emre", "Schmidt, Peter", "Großmann, Lüdia",
         "Novák, Zdeněk", "Becker, Lena", "Øster, Åse"]
PASSNAME = (I.SDATA_OFF + 40, 25)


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
    json.dump({"idocs": a.idocs, "records": 3 * a.idocs, "bytes": size, "per_name": per_name},
              open(os.path.join(a.out, "oracle.json"), "w"), indent=1, ensure_ascii=False)
    print(json.dumps({"idocs": a.idocs, "bytes": size}))


if __name__ == "__main__":
    main()
