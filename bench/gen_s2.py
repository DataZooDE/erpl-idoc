"""S2 -- a partner archive: many small IDoc files of several real IDoc types, in a
<type>/<partner>/<month>/ folder layout, with known damage planted in some files.

Templates are IDocs written by SAP with real values that validate clean against their own
structure (test/fixtures/flight.idoc, and the clean types of test/fixtures/idocs). Every IDoc gets
a unique DOCNUM and ARCKEY and a sender partner; FLIGHTBOOKING IDocs get a passenger name.

Writes build/bench/s2/:
  archive/...                 the files
  truth.csv                   filename, document_key, rule, segnam, field_name -- what
                              sap_idoc_validate must report, exactly
  oracle.json                 counts for the inventory and search steps

Usage: python3 bench/gen_s2.py [--files N] [--out DIR]"""

import argparse
import csv
import json
import os
import random
import shutil

import idocfile as I

TYPES = {
    # type -> template file (one IDoc, fixed width, SAP-written, validates clean)
    "FLIGHTBOOKING_CREATEFROMDAT01": "test/fixtures/flight.idoc",
    "WPUBON01": "test/fixtures/idocs/WPUBON01.idoc",
    "WPUWBW01": "test/fixtures/idocs/WPUWBW01.idoc",
    "BANK_CREATE01": "test/fixtures/idocs/BANK_CREATE01.idoc",
    "ALEREQ01": "test/fixtures/idocs/ALEREQ01.idoc",
    "TXTRAW01": "test/fixtures/idocs/TXTRAW01.idoc",
}
# E1BPSBONEW fields (test/fixtures/flight_dict.csv), offsets within SDATA
CONNECTID, FLIGHTDATE, PASSNAME = (3, 4), (7, 8), (40, 25)
PARTNERS = [f"PARTNER{n:03d}" for n in range(40)]
NAMES = ["MUELLER, ANNA", "SCHMIDT, PETER", "WEBER, JULIA", "FISCHER, TOM", "BECKER, LENA",
         "HOFFMANN, MAX", "KOCH, SARAH", "RICHTER, PAUL"]
NEEDLE = "WEISSMANN, JOERG"          # the passenger the search step looks for
DAMAGES = ["dats_invalid", "numc_invalid", "unknown_segment", "no_data_records"]


def sd(field):
    off, length = field
    return (I.SDATA_OFF + off, length)


def make_idoc(template, docnum, partner, arckey, passname=None, damage=None):
    recs = [I.put_num(r, I.C_DOCNUM if i == 0 else I.D_DOCNUM, docnum) for i, r in enumerate(template)]
    recs[0] = I.put(recs[0], I.C_SNDPRN, partner.encode())
    recs[0] = I.put(recs[0], I.C_ARCKEY, arckey.encode())
    finding = None
    for i, r in enumerate(recs):
        if I.get(r, I.D_SEGNAM).rstrip() == b"E1BPSBONEW":
            if passname:
                r = I.put(r, sd(PASSNAME), passname.encode())
            if damage == "dats_invalid":
                r = I.put(r, sd(FLIGHTDATE), b"20300231")
                finding = ("dats_invalid", "E1BPSBONEW", "FLIGHTDATE")
            if damage == "numc_invalid":
                r = I.put(r, sd(CONNECTID), b"04A0")
                finding = ("numc_invalid", "E1BPSBONEW", "CONNECTID")
            recs[i] = r
    if damage == "unknown_segment":
        last = recs[-1]
        z = I.put(last, I.D_SEGNAM, b"ZZUNKNOWN")
        z = I.put_num(z, I.D_SEGNUM, len(recs))
        z = I.put_num(z, I.D_PSGNUM, 0)
        z = I.put_num(z, I.D_HLEVEL, 1)
        z = z[:I.SDATA_OFF] + b" " * 1000
        recs.append(z)
        finding = ("unknown_segment", "ZZUNKNOWN", "")
    return recs, finding


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--files", type=int, default=500_000)
    ap.add_argument("--out", default="build/bench/s2")
    a = ap.parse_args()
    rnd = random.Random(42)
    templates = {t: I.split_fixed(open(p, "rb").read()) for t, p in TYPES.items()}
    shutil.rmtree(a.out, ignore_errors=True)
    truth, counts, senders = [], {t: 0 for t in TYPES}, set()
    needle_idocs, docnum, dirs = 0, 1_000_000, set()
    for f in range(a.files):
        t = list(TYPES)[f % len(TYPES)]
        partner = PARTNERS[rnd.randrange(len(PARTNERS))]
        month = f"2026-{1 + f % 12:02d}"
        d = os.path.join(a.out, "archive", t, partner, month)
        if d not in dirs:
            os.makedirs(d, exist_ok=True)
            dirs.add(d)
        path = os.path.join(d, f"f{f:07d}.idoc")
        n_idocs = 1 + rnd.randrange(3)                     # 1-3 IDocs per file, ~2 on average
        damaged = t.startswith("FLIGHT") and rnd.random() < 0.01
        image = b""
        if damaged and DAMAGES[f % len(DAMAGES)] == "no_data_records":
            # a control record without segments first: an empty IDoc in the file
            image += I.put_num(templates[t][0], I.C_DOCNUM, docnum)
            truth.append((path, 1, "no_data_records", "", ""))
            counts[t] += 1
            docnum += 1
            first_key = 2
        else:
            first_key = 1
        for k in range(n_idocs):
            passname = None
            if t.startswith("FLIGHT"):
                passname = NEEDLE if rnd.random() < 0.001 else NAMES[rnd.randrange(len(NAMES))]
                needle_idocs += passname == NEEDLE
            damage = DAMAGES[f % len(DAMAGES)] if damaged and k == 0 and first_key == 1 else None
            recs, finding = make_idoc(templates[t], docnum, partner, f"ARC-{docnum}", passname, damage)
            image += b"".join(recs)
            if finding:
                truth.append((path, first_key + k, *finding))
            counts[t] += 1
            docnum += 1
        senders.add(partner)
        with open(path, "wb") as fh:
            fh.write(image)
    with open(os.path.join(a.out, "truth.csv"), "w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["filename", "document_key", "rule", "segnam", "field_name"])
        w.writerows(truth)
    json.dump({"files": a.files, "idocs": sum(counts.values()), "per_type": counts,
               "senders": len(senders), "needle_idocs": needle_idocs, "findings": len(truth)},
              open(os.path.join(a.out, "oracle.json"), "w"), indent=1)
    print(json.dumps({"files": a.files, "idocs": sum(counts.values()), "findings": len(truth)}))


if __name__ == "__main__":
    main()
