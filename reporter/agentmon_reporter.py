#!/usr/bin/env python3
"""AgentMon reporter bridge: Claude Code hook events -> USB serial -> ESP32.

Default (hook) mode reads one Claude Code hook JSON payload from stdin,
maps it to an AgentMon state, and writes one JSON line to the device:

    {"v":1,"agent":"claude-code","sid":"a1b2c3d4","state":"RUNNING",
     "detail":"fix wifi bug","ts":1732620000}

State mapping:
    SessionStart     -> ONLINE    session started
    UserPromptSubmit -> RUNNING   first 72 chars of the prompt
    PreToolUse       -> TOOLING   tool name + key argument
    PostToolUse      -> RUNNING   tool finished
    Notification     -> WAITING   Claude needs permission / attention
    Stop             -> IDLE      response complete
    SessionEnd       -> OFFLINE   session closed

The script must never fail loudly: hooks run inline with Claude Code, so any
error is logged to reporter/events.log and exits 0.

Other modes:
    --list-ports          show candidate serial ports
    --monitor [SECONDS]   print device serial output (debug)
    --test STATE [DETAIL] send a synthetic state to the device
"""

import argparse
import json
import os
import socket
import sys
import time
from pathlib import Path

LOG_PATH = Path(__file__).with_name("events.log")
ESP_VID = 0x303A  # Espressif USB-Serial-JTAG / USB-OTG
BAUD = 115200
OPEN_TIMEOUT_S = 1.5
WRITE_TIMEOUT_S = 1.5

try:
    import serial
    from serial.tools import list_ports
except ImportError:
    # pyserial is only needed for the USB serial modes of this script.
    # The MQTT daemon imports map_event/clip/log_event from here and must
    # run on servers that do not have pyserial installed.
    serial = None
    list_ports = None


def require_serial():
    if serial is None:
        print("pyserial is required for serial modes: pip install pyserial",
              file=sys.stderr)
        sys.exit(1)


def resolve_port(explicit=None):
    """explicit arg > AGENTMON_PORT env > first Espressif VID port."""
    if explicit:
        return explicit
    env = os.environ.get("AGENTMON_PORT")
    if env:
        return env
    for port in list_ports.comports():
        if port.vid == ESP_VID:
            return port.device
    return None


def open_device(port):
    """Open with DTR/RTS released.

    Asserting DTR/RTS on open kicks an ESP32-C5 USB-Serial-JTAG into ROM
    download mode (silently bricks it until a physical reset) - see the
    project README before touching this.
    """
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = BAUD
    ser.timeout = OPEN_TIMEOUT_S
    ser.write_timeout = WRITE_TIMEOUT_S
    ser.rts = False
    ser.dtr = False
    ser.open()
    return ser


def send_message(port, message: dict):
    """Write one JSON line to the device. Returns True on success."""
    try:
        ser = open_device(port)
    except Exception as exc:  # noqa: BLE001 - never break the host agent
        log_event({"tx_error": f"open {port}: {exc}"})
        return False
    try:
        line = json.dumps(message, ensure_ascii=False, separators=(",", ":"))
        ser.write(line.encode("utf-8") + b"\n")
        ser.flush()
        return True
    except Exception as exc:  # noqa: BLE001
        log_event({"tx_error": f"write: {exc}"})
        return False
    finally:
        ser.close()


def log_event(record: dict):
    try:
        with open(LOG_PATH, "a", encoding="utf-8") as fh:
            fh.write(json.dumps(record, ensure_ascii=False) + "\n")
    except OSError:
        pass


def clip(text, limit=72):
    text = " ".join(str(text).split())
    return text[: limit - 1] + "…" if len(text) > limit else text


def tool_detail(payload):
    """Short human hint for a tool call: name + most relevant argument."""
    name = payload.get("tool_name", "?")
    tool_input = payload.get("tool_input") or {}
    hint = ""
    for key in ("file_path", "path", "pattern", "command", "url", "prompt"):
        if tool_input.get(key):
            hint = clip(tool_input[key], 48)
            break
    return clip(f"{name}: {hint}" if hint else name)


def map_event(payload):
    """Claude Code hook payload -> (state, detail) or None to ignore."""
    event = payload.get("hook_event_name", "")

    if event == "SessionStart":
        return "ONLINE", "session started"
    if event == "UserPromptSubmit":
        return "RUNNING", clip(payload.get("prompt", "new task"))
    if event == "PreToolUse":
        return "TOOLING", tool_detail(payload)
    if event == "PostToolUse":
        name = payload.get("tool_name", "tool")
        return "RUNNING", clip(f"{name} done")
    if event == "Notification":
        return "WAITING", clip(payload.get("message", "needs attention"))
    if event == "Stop":
        return "IDLE", "response complete"
    if event == "SessionEnd":
        return "OFFLINE", "session closed"
    return None


def hook_mode(port):
    payload = json.loads(sys.stdin.buffer.read().decode("utf-8", "replace"))
    log_event({"rx": payload.get("hook_event_name"),
               "tool": payload.get("tool_name"),
               "sid": str(payload.get("session_id"))[:8]})
    mapped = map_event(payload)
    if mapped is None:
        return
    state, detail = mapped
    message = {
        "v": 1,
        "agent": "claude-code",
        "host": socket.gethostname(),
        "sid": str(payload.get("session_id", ""))[:8],
        "state": state,
        "detail": detail,
        "ts": int(time.time()),
    }
    send_message(port, message)


def monitor_mode(port, seconds):
    ser = open_device(port)
    print(f"[monitor] {port} for {seconds}s", flush=True)
    start = time.time()
    while time.time() - start < seconds:
        line = ser.readline()
        if line:
            print(f"{int(time.time()-start):4d}s "
                  f"{line.decode('utf-8', 'replace').rstrip()}", flush=True)
    ser.close()


def main():
    parser = argparse.ArgumentParser(description="AgentMon USB reporter")
    parser.add_argument("--port", help="device port (default: auto-detect)")
    parser.add_argument("--list-ports", action="store_true")
    parser.add_argument("--monitor", nargs="?", type=int, const=30,
                        help="read device output for N seconds")
    parser.add_argument("--test", nargs="+", metavar=("STATE", "DETAIL"),
                        help="send a synthetic state")
    args = parser.parse_args()
    require_serial()

    if args.list_ports:
        for port in list_ports.comports():
            print(f"{port.device:8} vid={port.vid:#06x} {port.description}")
        return

    port = resolve_port(args.port)
    if not port:
        print("No device port found (set AGENTMON_PORT or pass --port)",
              file=sys.stderr)
        sys.exit(1)

    if args.monitor is not None:
        monitor_mode(port, args.monitor)
    elif args.test:
        state = args.test[0]
        detail = clip(" ".join(args.test[1:]) or "synthetic test")
        send_message(port, {"v": 1, "agent": "claude-code",
                            "host": socket.gethostname(), "sid": "test0000",
                            "state": state, "detail": detail,
                            "ts": int(time.time())})
    else:
        hook_mode(port)


if __name__ == "__main__":
    main()
