"""Poll-open serial reader for crash-looping boards.

Reopens the port every cycle so each fresh handle can catch output right
after a USB re-enumeration (device reset), which invalidates stale handles.

    python poll_reader.py --port COM7 --seconds 60
"""

import argparse
import sys
import time

import serial


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", required=True)
    parser.add_argument("--seconds", type=int, default=60)
    parser.add_argument("--baud", type=int, default=115200)
    parser.add_argument("--cycle", type=float, default=1.5,
                        help="seconds per open/read cycle")
    args = parser.parse_args()

    start = time.time()
    total_lines = 0
    while time.time() - start < args.seconds:
        try:
            ser = serial.Serial()
            ser.port = args.port
            ser.baudrate = args.baud
            ser.timeout = args.cycle
            ser.rts = False
            ser.dtr = False
            ser.open()
        except Exception:  # noqa: BLE001 - port may be flapping
            time.sleep(0.2)
            continue

        deadline = time.time() + args.cycle
        while time.time() < deadline:
            line = ser.readline()
            if line:
                text = line.decode("utf-8", "replace").rstrip()
                if text:
                    print(f"{int(time.time()-start):4d}s {text}", flush=True)
                    total_lines += 1
        ser.close()

    print(f"[poll_reader] done, {total_lines} lines", flush=True)


if __name__ == "__main__":
    main()
