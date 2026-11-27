#!/usr/bin/env python3
"""Merge AgentMon hooks into an existing Claude Code settings.json.

Backs up the file first, then adds/updates only the "hooks" key.
"""

import json
import pathlib
import shutil
import sys

SEND = "python3 /home/mocap/.agentmon/agentmon_send.py"
MATCHER = "Bash|Edit|Write|NotebookEdit"


def entry(matcher=None):
    h = {"command": SEND, "timeout": 10}
    return [{"matcher": matcher, "hooks": [h]}] if matcher else [{"hooks": [h]}]


def main():
    path = pathlib.Path.home() / ".claude" / "settings.json"
    cfg = json.loads(path.read_text(encoding="utf-8"))
    shutil.copy2(path, path.with_suffix(".json.bak-agentmon"))

    cfg["hooks"] = {
        "UserPromptSubmit": entry(),
        "PreToolUse": entry(MATCHER),
        "PostToolUse": entry(MATCHER),
        "Notification": entry(),
        "Stop": entry(),
        "SessionStart": entry(),
        "SessionEnd": entry(),
    }
    path.write_text(json.dumps(cfg, indent=2, ensure_ascii=False) + "\n",
                    encoding="utf-8")
    print("hooks merged:", ", ".join(cfg["hooks"]))
    print("backup:", path.with_suffix(".json.bak-agentmon"))


if __name__ == "__main__":
    sys.exit(main())
