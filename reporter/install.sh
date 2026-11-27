#!/usr/bin/env bash
# Deploy the AgentMon reporter on this machine (Linux servers; for macOS see
# the README for a nohup alternative).
#
#   ./install.sh <broker-ip> [broker-port]
#
# What it does:
#   1. copies the reporter to ~/.agentmon
#   2. pip-installs paho-mqtt (user site)
#   3. installs + starts a systemd user service (agentmon.service)
#   4. prints the Claude Code hooks block to paste into ~/.claude/settings.json

set -euo pipefail

BROKER="${1:?usage: install.sh <broker-ip> [broker-port]}"
PORT="${2:-1884}"
HERE="$(cd "$(dirname "$0")" && pwd)"
DEST="$HOME/.agentmon"

mkdir -p "$DEST"
cp "$HERE/agentmon_reporter.py" "$HERE/agentmon_daemon.py" \
   "$HERE/agentmon_send.py" "$DEST/"
python3 -m pip install --user paho-mqtt

if command -v systemctl >/dev/null 2>&1; then
    UNIT_DIR="$HOME/.config/systemd/user"
    mkdir -p "$UNIT_DIR"
    sed "s/@BROKER@/$BROKER/; s/@PORT@/$PORT/" \
        "$HERE/agentmon.service" > "$UNIT_DIR/agentmon.service"
    systemctl --user daemon-reload
    systemctl --user enable --now agentmon
    # keep the daemon alive after logout on headless servers
    loginctl enable-linger "$USER" 2>/dev/null || true
    systemctl --user status agentmon --no-pager || true
else
    echo "systemctl not found - start the daemon manually:"
    echo "  nohup python3 $DEST/agentmon_daemon.py --broker $BROKER --port $PORT \\"
    echo "      >> $DEST/agentmon.log 2>&1 &"
fi

SEND="$DEST/agentmon_send.py"
cat <<EOF

== Claude Code hooks ================================================
Merge this into ~/.claude/settings.json (adjust "matcher" to taste):

{
  "hooks": {
    "UserPromptSubmit": [{"hooks": [{"command": "python3 $SEND", "timeout": 10}]}],
    "PreToolUse": [{"matcher": "Bash|Edit|Write|NotebookEdit",
                    "hooks": [{"command": "python3 $SEND", "timeout": 10}]}],
    "PostToolUse": [{"matcher": "Bash|Edit|Write|NotebookEdit",
                     "hooks": [{"command": "python3 $SEND", "timeout": 10}]}],
    "Notification": [{"hooks": [{"command": "python3 $SEND", "timeout": 10}]}],
    "Stop": [{"hooks": [{"command": "python3 $SEND", "timeout": 10}]}],
    "SessionStart": [{"hooks": [{"command": "python3 $SEND", "timeout": 10}]}],
    "SessionEnd": [{"hooks": [{"command": "python3 $SEND", "timeout": 10}]}]
  }
}

== Verify ===========================================================
Any agent session on this machine should now appear on the board. Check
locally with:
  mosquitto_sub -h $BROKER -p $PORT -t 'agentmon/v1/#' -v
====================================================================
EOF
