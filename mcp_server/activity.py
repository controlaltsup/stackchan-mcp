"""Tracks when the robots were last used, so the duo autopilot never talks over
the person.

Claude Desktop runs TWO stackchan servers (chat tab + Code tab) and only one of
them runs the autopilot, so the "last used" time is also shared between the
processes through a small JSON file in %TEMP% (stackchan_activity.json):
  last  - wall time of the last tool call made by the person (any process)
  busy  - {pid: wall time until which that process has a tool still running}
A long tool (a 60 s dialogue) keeps its process "busy" until it ends, so the
autopilot never starts a scene on top of it, and a running autopilot dialogue
stops at the next line when the person starts something.
"""

import json
import os
import sys
import tempfile
import threading
import time

ACTIVITY_FILE = os.path.join(tempfile.gettempdir(), "stackchan_activity.json")
BUSY_MAX_S = 300.0  # a crashed process stops counting as busy after 5 min

_last_activity = time.monotonic()
_local = threading.local()
_lock = threading.Lock()
_running = 0  # tool calls of the person still running in this process


def pid_alive(pid: int) -> bool:
    """True if a process with this pid exists. Never signals or kills it."""
    if pid <= 0:
        return False
    if sys.platform == "win32":
        import ctypes
        from ctypes import wintypes
        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel32.OpenProcess.restype = wintypes.HANDLE
        kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
        kernel32.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
        kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
        handle = kernel32.OpenProcess(0x00100000 | 0x1000, False, pid)  # SYNCHRONIZE | QUERY_LIMITED
        if not handle:
            return ctypes.get_last_error() == 5  # access denied: it exists
        try:
            return kernel32.WaitForSingleObject(handle, 0) == 0x102  # WAIT_TIMEOUT = still running
        finally:
            kernel32.CloseHandle(handle)
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    return True


def _still_busy(busy: object, now: float) -> dict:
    """Marks still valid. One left by a server that was closed with a tool running
    does not count: after a restart the robots did not listen for minutes (25-dic)."""
    if not isinstance(busy, dict):
        return {}
    return {k: v for k, v in busy.items()
            if isinstance(v, (int, float)) and v > now and str(k).isdigit() and pid_alive(int(k))}


def _read() -> dict:
    try:
        with open(ACTIVITY_FILE, "r", encoding="utf-8") as f:
            data = json.load(f)
        return data if isinstance(data, dict) else {}
    except Exception:
        return {}


def _write(busy_until: float | None) -> None:
    """Record a tool call now; busy_until None = leave this process's busy mark alone."""
    try:
        data = _read()
        now = time.time()
        data["last"] = now
        busy = _still_busy(data.get("busy"), now)
        if busy_until is not None:
            if busy_until > now:
                busy[str(os.getpid())] = busy_until
            else:
                busy.pop(str(os.getpid()), None)
        data["busy"] = busy
        tmp = f"{ACTIVITY_FILE}.{os.getpid()}.tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(data, f)
        os.replace(tmp, ACTIVITY_FILE)
    except Exception:
        pass  # never let bookkeeping break a tool call


def is_autopilot_thread() -> bool:
    return bool(getattr(_local, "autopilot", False))


def note_activity() -> None:
    """Called on every MCP tool call. Calls made by the autopilot itself do not count."""
    global _last_activity
    if is_autopilot_thread():
        return
    _last_activity = time.monotonic()
    _write(None)


class tool_in_use:
    """Wraps a (possibly long) tool call of the person: busy until it ends."""

    def __enter__(self):
        global _running
        if is_autopilot_thread():
            self.counted = False
            return self
        self.counted = True
        note_activity()
        with _lock:
            _running += 1
        _write(time.time() + BUSY_MAX_S)
        return self

    def __exit__(self, *exc):
        global _running, _last_activity
        if not self.counted:
            return False
        with _lock:
            _running -= 1
            left = _running
        _last_activity = time.monotonic()
        _write(None if left > 0 else 0.0)
        return False


def seconds_idle() -> float:
    """Seconds since the person last used the robots, from ANY stackchan server.
    0 while one of their tool calls is still running."""
    local = time.monotonic() - _last_activity
    if _running > 0:
        return 0.0
    data = _read()
    now = time.time()
    if _still_busy(data.get("busy"), now):
        return 0.0
    last = data.get("last")
    if isinstance(last, (int, float)):
        return max(0.0, min(local, now - last))
    return local


def person_busy(recent_s: float = 3.0) -> bool:
    """True while the person has a tool running, or used one in the last seconds."""
    return seconds_idle() < recent_s


class autopilot_context:
    """Marks the current thread as the autopilot while inside the `with` block."""

    def __enter__(self):
        _local.autopilot = True
        return self

    def __exit__(self, *exc):
        _local.autopilot = False
        return False
