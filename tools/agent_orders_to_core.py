#!/usr/bin/env python3
"""Convert an AgentVenue agent_orders.csv log into OoOobookCPP orders.csv.

AgentVenue records both venues interleaved.  This script keeps one venue and
emits the normal core order schema:

    seq,op,order_id,user_id,contract_id,side,price,qty,order_type

The account/client pair stays unchanged, so cancellations still resolve through
the core's (account_id, client_order_id) index.

Example:
    python3 tools/agent_orders_to_core.py tmp/agent_orders.csv \
        build/orders_v0.csv --venue 0 --limit 20000
"""

import argparse
import csv
import sys


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", help="AgentVenue agent_orders.csv")
    parser.add_argument("output", help="output core orders.csv")
    parser.add_argument("--venue", default="0", help="venue to keep (default: 0)")
    parser.add_argument("--limit", type=int, default=0,
                        help="keep at most N orders (0 = all)")
    parser.add_argument("--include-rejected", action="store_true",
                        help="also emit rows marked rejected by AgentVenue")
    args = parser.parse_args()

    kept = 0
    with open(args.input, newline="") as src, open(args.output, "w", newline="") as dst:
        reader = csv.DictReader(src)
        required = {"venue", "kind", "side", "price", "qty", "client_id",
                    "account", "status"}
        missing = required.difference(reader.fieldnames or [])
        if missing:
            print("missing columns: " + ", ".join(sorted(missing)), file=sys.stderr)
            return 2

        writer = csv.writer(dst)
        writer.writerow(["seq", "op", "order_id", "user_id", "contract_id",
                         "side", "price", "qty", "order_type"])

        for row in reader:
            if row["venue"] != args.venue:
                continue
            if not args.include_rejected and row.get("status", "accepted") != "accepted":
                continue
            if args.limit and kept >= args.limit:
                break

            kind = row["kind"].lower()
            if kind == "cancel":
                op = "C"
                price = ""
                qty = ""
                order_type = ""
            else:
                op = "N"
                price = row["price"]
                qty = row["qty"]
                order_type = "market" if kind == "market" else "limit"

            kept += 1
            writer.writerow([
                kept,
                op,
                row["client_id"],
                row["account"],
                1,
                "buy" if row["side"].upper() == "B" else "sell",
                price,
                qty,
                order_type,
            ])

    print(f"wrote {kept} venue-{args.venue} orders to {args.output}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
