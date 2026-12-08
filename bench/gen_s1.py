"""S1 -- a POS chain: the tills' daily exports (one CSV line per receipt line) become one WPUBON01
IDoc per store and day, as in examples/03_pos_receipts, at chain scale.

Writes build/bench/s1/:
  till_export.csv   store, register, receipt, sold_at, article, quantity, unit_price, payment, currency
  copy_files.sql    one COPY per store-day file (document_key = rank of (store, day))
  oracle.json       revenue and payments per method, computed here with Decimal -- independent of
                    erpl_idoc

Usage: python3 bench/gen_s1.py [--stores 50] [--days 30] [--receipts 200]"""

import argparse
import datetime as dt
import json
import os
import random
from decimal import ROUND_HALF_UP, Decimal

CENT = Decimal("0.01")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--stores", type=int, default=50)
    ap.add_argument("--days", type=int, default=30)
    ap.add_argument("--receipts", type=int, default=200, help="receipts per store and day")
    ap.add_argument("--out", default="build/bench/s1")
    a = ap.parse_args()
    rnd = random.Random(7)
    os.makedirs(os.path.join(a.out, "out"), exist_ok=True)
    articles = [(f"400{n:010d}", Decimal(rnd.randrange(49, 2999)) / 100) for n in range(2000)]
    weighed = [(f"2000000{n:06d}", Decimal(rnd.randrange(199, 2999)) / 100) for n in range(50)]
    revenue, per_method, lines, receipts = Decimal(0), {"PTCS": Decimal(0), "PTCC": Decimal(0)}, 0, 0
    start = dt.date(2026, 11, 1)
    copies = []
    with open(os.path.join(a.out, "till_export.csv"), "w") as fh:
        fh.write("store,register,receipt,sold_at,article,quantity,unit_price,payment,currency\n")
        key = 0
        for s in range(1, a.stores + 1):
            store = f"S{s:03d}"
            for d in range(a.days):
                day = start + dt.timedelta(days=d)
                key += 1
                copies.append(f"COPY (SELECT raw_record FROM outbound WHERE document_key = {key} "
                              f"ORDER BY record_index) TO '{a.out}/out/{store}_{day:%Y%m%d}.idoc' "
                              f"(FORMAT sap_idoc);")
                for r in range(a.receipts):
                    receipts += 1
                    register = f"{1 + r % 4:02d}"
                    receipt = f"{s:02d}{d:02d}{r:05d}"
                    sold = dt.datetime.combine(day, dt.time(8, 0)) + dt.timedelta(seconds=r * 180 + 7)
                    payment = "CASH" if rnd.random() < 0.4 else "CARD"
                    total = Decimal(0)
                    for _ in range(1 + rnd.randrange(9)):
                        if rnd.random() < 0.1:
                            article, price = weighed[rnd.randrange(len(weighed))]
                            qty = Decimal(rnd.randrange(100, 2500)) / 1000
                        else:
                            article, price = articles[rnd.randrange(len(articles))]
                            qty = Decimal(1 + rnd.randrange(4))
                        if rnd.random() < 0.02:
                            qty = -qty                                   # a return
                        value = (qty * price).quantize(CENT, rounding=ROUND_HALF_UP)
                        total += value
                        lines += 1
                        fh.write(f"{store},{register},{receipt},{sold:%Y-%m-%d %H:%M:%S},{article},"
                                 f"{qty},{price},{payment},EUR\n")
                    revenue += total
                    per_method["PTCS" if payment == "CASH" else "PTCC"] += total
    with open(os.path.join(a.out, "copy_files.sql"), "w") as fh:
        fh.write("\n".join(copies) + "\n")
    oracle = {"files": len(copies), "receipts": receipts, "lines": lines, "revenue": str(revenue),
              "per_method": {k: str(v) for k, v in per_method.items()}}
    json.dump(oracle, open(os.path.join(a.out, "oracle.json"), "w"), indent=1)
    print(json.dumps(oracle))


if __name__ == "__main__":
    main()
