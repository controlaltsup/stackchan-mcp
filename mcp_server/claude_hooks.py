"""Tells Claude Code (also the Code tab of Claude Desktop) to run claude_hook.py at the
start and the end of each answer, so the robots know when it is working.

    uv run python -m mcp_server.claude_hooks install | remove | status

Changes only its own lines of ~/.claude/settings.json and first keeps a copy in
settings.json.bak-stackchan. The person runs it, never the server on its own.
"""

from __future__ import annotations

import json
import os
import shutil
import sys
from pathlib import Path
from typing import Any

SETTINGS = Path.home() / ".claude" / "settings.json"
SCRIPT = Path(__file__).resolve().with_name("claude_hook.py")
EVENTS = ("UserPromptSubmit", "PostToolUse", "Stop", "SessionEnd")


def _mine(hook: Any) -> bool:
    if not isinstance(hook, dict):
        return False
    return any(str(a).replace("\\", "/").endswith("mcp_server/claude_hook.py") for a in hook.get("args") or [])


def without_mine(settings: dict[str, Any]) -> dict[str, Any]:
    out = dict(settings)
    hooks = out.get("hooks")
    if not isinstance(hooks, dict):
        return out
    kept: dict[str, Any] = {}
    for event, groups in hooks.items():
        if not isinstance(groups, list):
            kept[event] = groups
            continue
        left = []
        for group in groups:
            inner = group.get("hooks") if isinstance(group, dict) else None
            if isinstance(inner, list) and any(_mine(h) for h in inner):
                inner = [h for h in inner if not _mine(h)]
                if not inner:
                    continue
                group = {**group, "hooks": inner}
            left.append(group)
        if left or not groups:
            kept[event] = left
    if kept:
        out["hooks"] = kept
    else:
        out.pop("hooks")
    return out


def with_mine(settings: dict[str, Any]) -> dict[str, Any]:
    out = without_mine(settings)
    hooks = dict(out.get("hooks") or {})
    for event in EVENTS:
        hook = {"type": "command", "command": sys.executable, "args": [str(SCRIPT)], "timeout": 10, "async": True}
        hooks[event] = [*(hooks.get(event) or []), {"hooks": [hook]}]
    out["hooks"] = hooks
    return out


def load(path: Path) -> dict[str, Any]:
    if not path.exists():
        return {}
    data = json.loads(path.read_text(encoding="utf-8-sig") or "{}")
    if not isinstance(data, dict) or not isinstance(data.get("hooks", {}), dict):
        raise ValueError("settings.json no tiene la forma esperada")
    return data


def save(path: Path, data: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists():
        shutil.copy2(path, path.with_name(path.name + ".bak-stackchan"))
    tmp = path.with_name(path.name + ".stackchan.tmp")
    tmp.write_text(json.dumps(data, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    os.replace(tmp, path)


def main(argv: list[str]) -> int:
    action = argv[0] if argv else "status"
    if action not in {"install", "remove", "status"}:
        print("Uso: python -m mcp_server.claude_hooks install | remove | status")
        return 2
    try:
        settings = load(SETTINGS)
    except (OSError, ValueError) as exc:
        print(f"No toco nada: no entiendo {SETTINGS} ({exc})")
        return 1
    installed = without_mine(settings) != settings
    if action == "status":
        print("Los avisos de la pestaña Code están " + ("puestos." if installed else "sin poner."))
        return 0
    new = with_mine(settings) if action == "install" else without_mine(settings)
    if new != settings:
        save(SETTINGS, new)
    print("Hecho. Abre una sesión nueva en la pestaña Code para que lo use." if action == "install"
          else "Quitados.")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
