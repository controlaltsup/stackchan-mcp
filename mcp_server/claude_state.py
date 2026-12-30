"""Is Claude working on this PC? The robots look focused while it does and happy
when it finishes (person asked 30-dic).

What can be seen from here:
  * the tools of this server that Claude calls (the chat and the Code tab). While
    Claude only writes, without tools, nothing tells this server;
  * the Code tab from the moment you send a message until the answer ends, if its
    hooks are installed: python -m mcp_server.claude_hooks install

Each source keeps its own small file in %TEMP%/stackchan_claude, so that several
servers and sessions never write the same one:
  tool_<pid>.json       {"running": n, "at": wall time, "code": bool}
  code_<session>.json   {"working": bool, "at": wall time}   (claude_hook.py)
Only times are kept, nothing about what is being done.
"""

from __future__ import annotations

import json
import logging
import os
import tempfile
import threading
import time
from pathlib import Path
from typing import Any, Callable

import requests

logger = logging.getLogger(__name__)

STATE_DIR = Path(tempfile.gettempdir()) / "stackchan_claude"
TOOL_MAX_S = 300.0    # a tool still running after this does not count (closed server)
TOOL_LINGER_S = 30.0  # after a tool Claude is usually still at it
CODE_MAX_S = 240.0    # no sign from the Code tab this long: it was interrupted
FORGET_S = 86400.0    # files this old are deleted

TICK_S = 1.0
RENEW_S = 10.0        # the robots are told again this often...
SHOW_S = 25           # ...and keep the face this long if nobody does
OFFLINE_S = 60.0      # a robot that is off, or with older firmware, is left alone this long
BUSY_S = 5.0          # one that was only slow to answer

IN_CLAUDE_CODE = bool(os.environ.get("CLAUDECODE") or os.environ.get("CLAUDE_CODE_ENTRYPOINT"))

_lock = threading.Lock()
_running = 0


def write_state(name: str, data: dict[str, Any]) -> None:
    """Never raises: this must not break a tool call."""
    tmp = STATE_DIR / f"{name}.{os.getpid()}.{threading.get_ident()}.tmp"
    try:
        STATE_DIR.mkdir(exist_ok=True)
        tmp.write_text(json.dumps(data), encoding="utf-8")
        for _ in range(5):  # Windows refuses while the other server reads the old one
            try:
                os.replace(tmp, STATE_DIR / name)
                return
            except PermissionError:
                time.sleep(0.005)
        tmp.unlink()
    except OSError:
        pass


class tool_call:
    """Wraps every tool call that Claude makes (server.py)."""

    def _note(self, change: int) -> None:
        global _running
        with _lock:
            _running += change
            write_state(f"tool_{os.getpid()}.json",
                        {"running": _running, "at": time.time(), "code": IN_CLAUDE_CODE})

    def __enter__(self):
        self._note(1)
        return self

    def __exit__(self, *exc):
        self._note(-1)
        return False


def read_state(now: float | None = None) -> dict[str, Any]:
    """{"working": bool, "robots": when a tool of the robots was last used (0 = never)}"""
    now = time.time() if now is None else now
    tools, code = [], []
    try:
        files = list(STATE_DIR.glob("*.json"))
    except OSError:
        files = []
    for path in files:
        try:
            data = json.loads(path.read_text(encoding="utf-8"))
            at = float(data["at"])
        except (OSError, ValueError, KeyError, TypeError):
            continue
        if now - at > FORGET_S:
            try:
                path.unlink()
            except OSError:
                pass
            continue
        (code if path.name.startswith("code_") else tools).append((data, now - at))
    working = any(d.get("working") and age < CODE_MAX_S for d, age in code)
    for data, age in tools:
        running = int(data.get("running") or 0) > 0
        # With the hooks on, the Code tab says itself when it ends.
        if age < (TOOL_MAX_S if running else (0 if data.get("code") and code else TOOL_LINGER_S)):
            working = True
    return {"working": working, "robots": max([now - age for _, age in tools], default=0.0)}


class ClaudeWatch:
    """Tells both robots. Its own thread, so it also works while they play a scene;
    only one server does it (`lease`, an AutopilotLock)."""

    def __init__(self, clients: Callable[[str], Any], lease: Any, read: Callable[[], dict[str, Any]] = read_state):
        self.clients = clients
        self.lease = lease
        self.read = read
        self.stop_event = threading.Event()
        self.thread: threading.Thread | None = None
        self.working = False
        self.told_at = 0.0
        self.robots_used = time.time()  # not the uses before this server started
        self.unseen: set[str] = set()   # robots still to be told that they were used
        self.offline_until: dict[str, float] = {}

    def start(self) -> None:
        if self.thread is None or not self.thread.is_alive():
            self.thread = threading.Thread(target=self._loop, name="duo-claude", daemon=True)
            self.thread.start()

    def _loop(self) -> None:
        while not self.stop_event.wait(TICK_S):
            try:
                self.tick()
            except Exception as exc:
                logger.debug("Claude watch: %s", exc)

    def tick(self) -> None:
        state = self.read()
        now = time.monotonic()
        body: dict[str, Any] = {}
        if state["working"]:
            if not self.working or now - self.told_at >= RENEW_S:
                body = {"working": True, "seconds": SHOW_S}
        elif self.working:
            body = {"working": False, "done": True}
        if body and state["robots"] > self.robots_used:
            self.robots_used = state["robots"]
            self.unseen = {"A", "B"}  # somebody is using them: "I missed you"
        self.working = state["working"]
        if not body:
            return
        self.told_at = now
        if self.lease.try_acquire("cara de Claude"):
            self.tell(body)

    def tell(self, body: dict[str, Any]) -> None:
        for robot in ("A", "B"):
            client = self.clients(robot)
            if client is None or time.monotonic() < self.offline_until.get(robot, 0.0):
                continue
            try:
                client.claude_state({**body, "seen": True} if robot in self.unseen else body)
                self.unseen.discard(robot)
            except Exception as exc:
                slow = isinstance(exc, requests.Timeout) and not isinstance(exc, requests.ConnectTimeout)
                self.offline_until[robot] = time.monotonic() + (BUSY_S if slow else OFFLINE_S)
                logger.debug("Claude watch: %s does not answer: %s", robot, exc)
