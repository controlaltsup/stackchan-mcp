"""Tracks when the robots were last used, so the duo autopilot never interrupts."""

import threading
import time

_last_activity = time.monotonic()
_local = threading.local()


def note_activity() -> None:
    """Called on every MCP tool call. Calls made by the autopilot itself do not count."""
    global _last_activity
    if getattr(_local, "autopilot", False):
        return
    _last_activity = time.monotonic()


def seconds_idle() -> float:
    return time.monotonic() - _last_activity


class autopilot_context:
    """Marks the current thread as the autopilot while inside the `with` block."""

    def __enter__(self):
        _local.autopilot = True
        return self

    def __exit__(self, *exc):
        _local.autopilot = False
        return False
