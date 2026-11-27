#!/usr/bin/env python3
"""Thin hook-side client: forward Claude Code hook JSON (stdin) to the
AgentMon daemon over UDP on localhost. Exits in milliseconds - unlike the
serial writer it never opens the device port, so it cannot disturb the
ESP32 and adds no noticeable latency to tool calls.

If the daemon is not running the datagram is simply dropped (ICMP on
localhost is swallowed); hooks stay harmless.
"""

import os
import socket
import sys

UDP_PORT = int(os.environ.get("AGENTMON_UDP_PORT", "39771"))


def main():
    try:
        data = sys.stdin.buffer.read()
    except OSError:
        return
    if not data:
        return
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.sendto(data[:65507], ("127.0.0.1", UDP_PORT))
    except OSError:
        pass
    finally:
        sock.close()


if __name__ == "__main__":
    main()
