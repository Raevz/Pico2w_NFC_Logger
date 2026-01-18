# dump_to_csv.py
# pip install pyserial

import argparse
import csv
import re
import sys
import time
from datetime import datetime

import serial


DATE_RE = r"(?:\d{4}-\d{2}-\d{2}|YYYY-MM-DD)"

DUMP_LINE_RE = re.compile(
    rf"^Log\[(?P<idx>\d+)\].*?:\s+UID=(?P<uid>[0-9A-Fa-f]+)\s+"
    rf"TIME=(?P<time>\d{{2}}:\d{{2}}:\d{{2}})\s+"
    rf"DATE=(?P<date>{DATE_RE})\s*$"
)

END_MARKER = "End of log dump."


def split_hex_pairs(hex_str: str):
    hex_str = hex_str.strip()
    if len(hex_str) % 2 != 0:
        return []
    return [hex_str[i:i + 2].upper() for i in range(0, len(hex_str), 2)]


def strip_trailing_00_pairs(pairs):
    i = len(pairs)
    while i > 0 and pairs[i - 1] == "00":
        i -= 1
    return pairs[:i]


def stamped_filename(prefix="attendance", ext="csv"):
    ts = datetime.now().strftime("%Y%m%d_%H%M%S")
    return f"{prefix}_{ts}.{ext}"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", required=True, help="COM5 / /dev/ttyACM0 etc.")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--out", default=None, help="Output filename. If omitted, a timestamped name is used.")
    ap.add_argument("--timeout_s", type=float, default=8.0)
    ap.add_argument("--strip_zero_pad", action="store_true")
    ap.add_argument("--debug", action="store_true")
    args = ap.parse_args()

    out_path = args.out if args.out else stamped_filename("attendance", "csv")

    rows = []

    with serial.Serial(args.port, args.baud, timeout=0.25) as ser:
        time.sleep(0.2)
        ser.reset_input_buffer()

        ser.write(b"dump\r\n")
        ser.flush()

        t0 = time.time()
        while True:
            if time.time() - t0 > args.timeout_s:
                print("ERROR: Timed out waiting for end of log dump.", file=sys.stderr)
                break

            line = ser.readline().decode(errors="replace").strip()
            if not line:
                continue

            if END_MARKER in line:
                break

            m = DUMP_LINE_RE.match(line)
            if not m:
                if args.debug:
                    print(f"[unmatched] {line}", file=sys.stderr)
                continue

            idx = int(m.group("idx"))
            uid_hex = m.group("uid")
            tstamp = m.group("time")
            date = m.group("date")

            pairs = split_hex_pairs(uid_hex)
            if args.strip_zero_pad:
                pairs = strip_trailing_00_pairs(pairs)

            rows.append({
                "idx": idx,
                "uid": "".join(pairs),
                "uid_spaced": " ".join(pairs),
                "time": tstamp,
                "date": date,
            })

    with open(out_path, "w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=["idx", "uid", "uid_spaced", "time", "date"])
        w.writeheader()
        for r in sorted(rows, key=lambda x: x["idx"]):
            w.writerow(r)

    print(f"Wrote {len(rows)} rows to {out_path}")


if __name__ == "__main__":
    main()
