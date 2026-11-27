#!/usr/bin/env python3
"""AgentMon reporter daemon: local IPC -> MQTT, with heartbeat and LWT.

Claude Code hooks are one-shot processes; MQTT connections must stay up so
the broker can report our death via Last Will. This daemon owns the
connection:

    hooks --stdin JSON--> agentmon_send.py --UDP 127.0.0.1:AM_UDP_PORT--> daemon
    daemon --MQTT publish (retained)--> agentmon/v1/status/<host>/<sid>
    daemon heartbeat every 25s republishes known session states
    daemon dies  -> broker publishes LWT agentmon/v1/will/<host> (host OFFLINE)

Remote servers run this same daemon with --broker pointing at the shared
broker; the ESP32 subscribes to agentmon/v1/#.
"""

import argparse
import json
import socket
import sys
import threading
import time
from pathlib import Path

import paho.mqtt.client as mqtt

sys.path.insert(0, str(Path(__file__).parent))
from agentmon_reporter import clip, log_event, map_event  # noqa: E402

DEFAULT_BROKER = "127.0.0.1"
DEFAULT_PORT = 1884
UDP_PORT = 39771
HEARTBEAT_S = 25.0


class Daemon:
    def __init__(self, broker, port, udp_port):
        self.host = socket.gethostname()
        self.sessions = {}  # sid -> message dict (last published state)
        self.lock = threading.Lock()
        self.connected = threading.Event()

        self.mqtt = mqtt.Client(
            mqtt.CallbackAPIVersion.VERSION2,
            client_id=f"agentmon-reporter-{self.host}",
        )
        self.mqtt.on_connect = self._on_connect
        self.mqtt.on_disconnect = self._on_disconnect
        self.mqtt.connect_async(broker, port, keepalive=30)
        # Last Will: if this daemon dies, the broker tells the world.
        will = json.dumps({"v": 1, "host": self.host, "state": "OFFLINE"})
        self.mqtt.will_set(f"agentmon/v1/will/{self.host}", will, qos=1,
                           retain=True)
        self.broker, self.port = broker, port
        self.udp_port = udp_port

    def _on_connect(self, client, userdata, flags, reason_code, *args):
        ok = reason_code == 0 or getattr(reason_code, "is_failure", False) is False
        print(f"[mqtt] connect -> {reason_code}", flush=True)
        if ok:
            self.connected.set()

    def _on_disconnect(self, client, userdata, *args):
        print("[mqtt] disconnected, retrying", flush=True)
        self.connected.clear()

    def status_topic(self, sid):
        return f"agentmon/v1/status/{self.host}/{sid}"

    def publish_state(self, message):
        topic = self.status_topic(message["sid"])
        payload = json.dumps(message, ensure_ascii=False, separators=(",", ":"))
        info = self.mqtt.publish(topic, payload, qos=1, retain=True)
        info.wait_for_publish(timeout=2)

    def handle_hook(self, payload):
        mapped = map_event(payload)
        if mapped is None:
            return
        state, detail = mapped
        message = {
            "v": 1,
            "agent": "claude-code",
            "host": self.host,
            "sid": str(payload.get("session_id", ""))[:8],
            "state": state,
            "detail": detail,
            "ts": int(time.time()),
        }
        with self.lock:
            self.sessions[message["sid"]] = message
        if self.connected.is_set():
            self.publish_state(message)
            print(f"[pub] {message['state']:8} {message['sid']} "
                  f"{message['detail'][:40]}", flush=True)

    def udp_loop(self):
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.bind(("127.0.0.1", self.udp_port))
        print(f"[udp ] listening on 127.0.0.1:{self.udp_port}", flush=True)
        while True:
            data, _ = sock.recvfrom(65535)
            try:
                payload = json.loads(data.decode("utf-8", "replace"))
            except json.JSONDecodeError:
                continue
            log_event({"rx": payload.get("hook_event_name"),
                       "tool": payload.get("tool_name"),
                       "sid": str(payload.get("session_id"))[:8]})
            self.handle_hook(payload)

    def heartbeat_loop(self):
        while True:
            time.sleep(HEARTBEAT_S)
            if not self.connected.is_set():
                continue
            with self.lock:
                stale = []
                for sid, message in self.sessions.items():
                    # ts is the last EVENT time; do not refresh it here, or
                    # finished sessions would be kept alive forever.
                    age = time.time() - message["ts"]
                    if message["state"] in ("OFFLINE",) or age > 3600:
                        stale.append(sid)
                for sid in stale:
                    del self.sessions[sid]
                live = list(self.sessions.values())
            for message in live:
                self.publish_state(message)

    def run(self):
        self.mqtt.loop_start()
        threading.Thread(target=self.udp_loop, daemon=True).start()
        threading.Thread(target=self.heartbeat_loop, daemon=True).start()
        print(f"[main] daemon up: broker={self.broker}:{self.port} "
              f"udp={self.udp_port} host={self.host}", flush=True)
        while True:
            time.sleep(10)


def main():
    parser = argparse.ArgumentParser(description="AgentMon reporter daemon")
    parser.add_argument("--broker", default=DEFAULT_BROKER)
    parser.add_argument("--port", type=int, default=DEFAULT_PORT)
    parser.add_argument("--udp-port", type=int, default=UDP_PORT)
    args = parser.parse_args()
    Daemon(args.broker, args.port, args.udp_port).run()


if __name__ == "__main__":
    main()
