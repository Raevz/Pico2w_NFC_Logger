# clear_logs.py
# pip install pyserial

import argparse
import sys
import time
import serial

CONFIRM_LINE = "FLASH: log region ERASED, RAM mirrors cleared"

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", required=True, help="COM5 / /dev/ttyACM0 etc.")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--timeout_s", type=float, default=8.0)
    ap.add_argument("--cmd", default="clear", help="Command to send")
    ap.add_argument("--echo", action="store_true", help="Print all device output while waiting")
    args = ap.parse_args()

    deadline = time.time() + args.timeout_s

    with serial.Serial(args.port, args.baud, timeout=0.25) as ser:
        time.sleep(0.2)
        ser.reset_input_buffer()

        ser.write((args.cmd + "\r\n").encode("ascii", errors="ignore"))
        ser.flush()

        while time.time() < deadline:
            line = ser.readline().decode(errors="replace").strip()
            if not line:
                continue

            if args.echo:
                print(line)

            if line.lower() == CONFIRM_LINE.lower():
                print("OK: flash cleared.")
                sys.exit(0)

    print("ERROR: did not see clear confirmation line.", file=sys.stderr)
    sys.exit(2)

if __name__ == "__main__":
    main()
