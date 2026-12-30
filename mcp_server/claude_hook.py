"""Run by Claude Code at the start and the end of each answer, if installed with
`python -m mcp_server.claude_hooks install`. Writes whether that session is working
in %TEMP%/stackchan_claude (see claude_state.py). Standard library only and run by
its path, so it starts fast. Prints nothing and never fails: it must not disturb Claude.
It reads only the session number and the name of the event."""

import json
import os
import re
import sys
import tempfile
import time

WORKING = {"UserPromptSubmit": True, "PostToolUse": True, "Stop": False, "SessionEnd": False}


def main() -> None:
    event = json.loads(sys.stdin.buffer.read().decode("utf-8", "replace"))
    name = event.get("hook_event_name")
    if name not in WORKING:
        return
    session = re.sub(r"[^A-Za-z0-9-]", "", str(event.get("session_id", "")))[:64] or "x"
    folder = os.path.join(tempfile.gettempdir(), "stackchan_claude")
    os.makedirs(folder, exist_ok=True)
    path = os.path.join(folder, f"code_{session}.json")
    tmp = f"{path}.{os.getpid()}.tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump({"working": WORKING[name], "at": time.time()}, f)
    for attempt in range(6):  # Windows refuses while a server reads the old one
        try:
            os.replace(tmp, path)
            return
        except OSError:
            time.sleep(0.03 * (attempt + 1))
    os.remove(tmp)


if __name__ == "__main__":
    try:
        main()
    except Exception:
        pass
