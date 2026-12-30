"""The last things the robots heard, for the card "Lo último que han oído" in /status.

The autopilot (the only one that listens for orders) records here every
transcript, understood or not; the loop that attends the /status buttons
(radio.py) sends it to both robots with POST /heard. The list lives in a small
file so that it survives a restart and any stackchan server can send it.
"""
from __future__ import annotations

import json
import logging
import os
import re
import tempfile
import threading
import time
from typing import Any

import requests

from .voice_commands import is_hallucination

logger = logging.getLogger(__name__)

HEARD_FILE = os.path.join(tempfile.gettempdir(), "stackchan_oido.json")
MAX_ITEMS = 10
MAX_TEXT = 110
MAX_RESULT = 70
MAX_BODY = 3900  # the firmware takes up to 4000 bytes
REPEAT_S = 30.0  # the robot shows "PC desconectado" when this stops coming
STATE_WRITE_S = 20.0  # how often the listening state is refreshed in the file
STATE_STALE_S = 50.0  # older than this: the listener is doing something else, or closed

ROBOT_NAMES = {r: os.environ.get(f"STACKCHAN_DUO_NAME_{r}", name).strip() or name  # as in duo.py
               for r, name in (("A", "David"), ("B", "Leti"))}

_lock = threading.Lock()
_mic_off: set[str] = set()
_state: tuple[Any, float] = (None, 0.0)  # last state written by this process, and when


def _read() -> dict[str, Any] | None:
    """The saved list, or None when it cannot be read right now (on Windows,
    while another server is replacing it)."""
    for _ in range(5):
        try:
            with open(HEARD_FILE, encoding="utf-8") as f:
                data = json.load(f)
            if isinstance(data, dict) and isinstance(data.get("items"), list):
                data["items"] = [i for i in data["items"] if isinstance(i, dict)]
                return data
            return {"items": []}
        except (FileNotFoundError, ValueError):  # none yet, or damaged: start over
            return {"items": []}
        except OSError:
            time.sleep(0.01)
    return None


def _update(change) -> None:
    """Read, change and write back. Never raises: this is only for showing, and
    the thread that calls it is the one that listens."""
    try:
        with _lock:
            data = _read()
            if data is None:
                return
            change(data)
            tmp = f"{HEARD_FILE}.{os.getpid()}.tmp"
            with open(tmp, "w", encoding="utf-8", errors="replace") as f:
                json.dump(data, f, ensure_ascii=False)
            deadline = time.monotonic() + 1.0
            while True:
                try:
                    os.replace(tmp, HEARD_FILE)
                    return
                except PermissionError:  # Windows: another server is reading it
                    if time.monotonic() > deadline:
                        raise
                    time.sleep(0.01)
    except Exception as exc:
        logger.warning("Heard log not saved: %s", exc)


def _short(text: str, limit: int) -> str:
    text = " ".join(str(text).split())
    return text if len(text) <= limit else text[: limit - 1].rstrip() + "…"


def record(robot: str, text: str, touch: bool, kind: str) -> float:
    """Add what a robot heard and return its id for finish().

    kind: "wait" (an order being carried out) or "other" (not for them).
    Noises without words are joined into one line with a count."""
    now = time.time()
    if kind == "other" and (not text.strip() or is_hallucination(text)):
        kind, text = "noise", ""
    item = {"id": now, "robot": robot, "text": _short(text, MAX_TEXT), "touch": touch, "kind": kind, "result": ""}

    def change(data):
        items = data["items"]
        if kind == "noise" and items and items[0].get("kind") == "noise" and items[0].get("robot") == robot:
            items[0].update(id=now, touch=touch, count=int(items[0].get("count") or 1) + 1)
        else:
            items.insert(0, item)
        del items[MAX_ITEMS:]
    _update(change)
    return now


def finish(item_id: float, result: str) -> None:
    """What came of an order ("chiste", "no entendida", "falló (...)")."""
    failed = result.startswith(("no entendida", "falló", "orden desconocida")) or "❌" in result or " falló" in result
    clean = re.sub(r"\((?:[A-Za-z]:\\|/)[^)]*\)", "", result).replace("❌", "")  # no paths of the PC in the page

    def change(data):
        for item in data["items"]:
            if item.get("id") == item_id:
                item.update(kind="no" if failed else "ok", result=_short(clean, MAX_RESULT))
    _update(change)


def mic_off(robot: str, off: bool) -> None:
    """The robot answers, but its microphone is switched off (booth mode)."""
    if off:
        _mic_off.add(robot)
    else:
        _mic_off.discard(robot)


def listening(why_not: str = "", deaf: tuple[str, ...] = ()) -> None:
    """Called at every check of the microphones. why_not: "" = listening,
    "noche" or "ocupados". deaf: robots that do not answer."""
    global _state
    deaf = tuple(sorted({*deaf, *_mic_off}))
    now = time.monotonic()
    if _state[0] == (why_not, deaf) and now - _state[1] < STATE_WRITE_S:
        return
    _state = ((why_not, deaf), now)
    _update(lambda data: data.update(why_not=why_not, deaf=list(deaf), checked=time.time()))


def payload() -> dict[str, Any] | None:
    """What /status shows. It only changes when there is something new to
    show. None: the file cannot be read right now."""
    data = _read()
    if data is None:
        return None
    age = time.time() - float(data.get("checked") or 0.0)
    why_not = str(data.get("why_not") or "") if 0 <= age <= STATE_STALE_S else "ocupados"
    today = time.strftime("%d-%m")
    items = []
    for item in data["items"][:MAX_ITEMS]:
        when = time.localtime(float(item.get("id") or 0.0))
        day = time.strftime("%d-%m", when)
        items.append({
            "at": time.strftime("%H:%M:%S", when) if day == today else f"{day} {time.strftime('%H:%M', when)}",
            "robot": ROBOT_NAMES.get(str(item.get("robot")), ""),
            "text": item.get("text") or "",
            "touch": bool(item.get("touch")),
            "kind": item.get("kind") or "other",
            "result": item.get("result") or "",
            "count": int(item.get("count") or 1),
        })
    deaf = [ROBOT_NAMES[r] for r in data.get("deaf") or [] if r in ROBOT_NAMES and not why_not]
    out = {"why_not": why_not, "deaf": deaf, "items": items}
    while items and len(json.dumps(out)) > MAX_BODY:
        items.pop()
    return out


class HeardSender:
    """Sends the list to the robots; run() is called about once a second."""

    def __init__(self) -> None:
        self.sent: dict[str, tuple[str, float]] = {}
        self.retry_at: dict[str, float] = {}

    def run(self, robot: str, client: Any) -> None:
        now = time.monotonic()
        if now < self.retry_at.get(robot, 0.0):
            return
        body = payload()
        if body is None:
            return
        key = json.dumps(body, sort_keys=True)
        last, when = self.sent.get(robot, ("", 0.0))
        if key == last and now - when < REPEAT_S:
            return
        try:
            resp = client.request("post", f"{client.base_url}/heard", json_body=body, timeout=1.5)
        except (requests.RequestException, ValueError):
            self.retry_at[robot] = now + 10.0
            return
        if resp.status_code == 200:
            self.sent[robot] = (key, now)
        else:  # 404: firmware without this card
            self.retry_at[robot] = now + 60.0
