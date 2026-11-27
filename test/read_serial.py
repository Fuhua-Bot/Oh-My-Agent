"""Read a serial port for N seconds with elapsed-time stamps.

Used to capture firmware diagnostics during a test run:

    python read_serial.py --port COM7 --seconds 90
"""

import argparse
import sys
import time

try:
    import serial
except ImportError:
    print("pyserial is required: pip install pyserial")
    sys.exit(1)


def main():
    parser = argparse.ArgumentParser(description="Timed serial port reader")
    parser.add_argument("--port", required=True)
    parser.add_argument("--seconds", type=int, default=90)
    parser.add_argument("--baud", type=int, default=115200)
    parser.add_argument("--reset", action="store_true",
                        help="pulse RTS to reset the board after opening")
    args = parser.parse_args()

    try:
        ser = serial.Serial()
        ser.port = args.port
        ser.baudrate = args.baud
        ser.timeout = 1
        # Asserting DTR/RTS on open holds an ESP32 USB-Serial-JTAG in
        # reset/bootloader mode and silences it. Release both lines.
        ser.rts = False
        ser.dtr = False
        ser.open()
    except Exception as exc:  # noqa: BLE001 - report and exit
        print(f"Cannot open {args.port}: {exc}")
        sys.exit(1)

    print(f"[read_serial] {args.port} @ {args.baud} for {args.seconds}s", flush=True)
    if args.reset:
        # RTS asserted pulls EN low (reset). DTR stays released so the BOOT
        # strap samples high and the chip boots the application.
        ser.rts = True
        time.sleep(0.1)
        ser.rts = False
        print("[read_serial] reset pulse sent", flush=True)
    start = time.time()
    while time.time() - start < args.seconds:
        line = ser.readline()
        if not line:
            continue
        text = line.decode("utf-8", "replace").rstrip()
        if text:
            print(f"{int(time.time() - start):4d}s {text}", flush=True)
    ser.close()
    print("[read_serial] done", flush=True)


if __name__ == "__main__":
    main()
