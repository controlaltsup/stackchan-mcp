"""The robots say that a phone notice has arrived (person asked 31-dic).

The phone sends its notices to the robots (POST /phone, MacroDroid). They have no
voice of their own, so this asks them (GET /phone) and one of them speaks, never
both. What is said is chosen in /status, each robot its own: nothing, only the kind
("Tienes un WhatsApp") or who it is from and the message. From 23 to 8 and asleep the
robots do not hand the notice over. Nothing of a notice is written in the logs; to be
spoken it goes to the voice service, like everything the robots say.
"""

from __future__ import annotations

import logging
import re
import threading
import time
from typing import Any, Callable

import requests

from .activity import person_busy

logger = logging.getLogger(__name__)

TICK_S = 1.5
TICK_BUSY_S = 4.0    # while they talk or play: requests in the middle of a voice may crackle
OFFLINE_S = 60.0     # a robot that is off, or with older firmware, is left alone this long
BUSY_S = 5.0         # one that was only slow to answer
MAX_AGE_S = 60.0     # an older notice is not news any more
MAX_AGE_CALL_S = 18.0
REPEAT_S = 30.0      # a chat with many messages: the same sentence every 30 s at most
REPEAT_CALL_S = 20.0
MIC_WAIT_S = 6.0     # somebody may be giving an order; a television never stops
MIC_BUSY = ("trigger", "record", "send")
MAX_CHARS = 160
MAX_TEXT = 300       # of the message: about twenty seconds


def _split(app: str, sender: str) -> tuple[str, str]:
    """A macro may send everything in the first line: "WhatsApp: Ana"."""
    if not sender and ":" in app:
        app, sender = app.split(":", 1)
    return app.strip(" :"), sender.strip()


def _clean(text: str, limit: int = MAX_CHARS) -> str:
    text = re.sub(r"\(\d+ mensajes?[^)]*\)", "", text)  # "Ana (3 mensajes)"
    text = " ".join(re.sub(r"https?://\S+", "un enlace", text).split())
    if len(text) > limit:
        text = text[:limit].rsplit(" ", 1)[0].rstrip(",;:")
    return text.rstrip(".")


def is_call(app: str) -> bool:
    return app.casefold().startswith("llamada")


def _message(sender: str, text: str) -> str:
    """The message ready to be said: without the name in front if it has it already."""
    text = _clean(text, MAX_TEXT)
    if sender and text.casefold().startswith(sender.casefold() + ":"):
        text = text[len(sender) + 1:].strip()
    if not text or text.casefold() == sender.casefold():
        return ""
    return text if text[-1] in "?!…" else text + "."


def phrase(app: str, sender: str = "", read: bool = False, text: str = "") -> str:
    """What the robot says. read: also who it is from and the message."""
    app, sender = _split(app, sender)
    what = _clean(sender) if read else ""
    message = _message(what, text) if read else ""
    key = app.casefold()
    if key.startswith("llamada perdida"):
        return f"Tienes una llamada perdida de {what}." if what else "Tienes una llamada perdida."
    if key.startswith("llamada"):
        return f"Te está llamando {what}." if what else "Te están llamando."
    for start, one in (("whatsapp", "un WhatsApp"), ("telegram", "un Telegram"),
                       ("gmail", "un correo"), ("correo", "un correo")):
        if key.startswith(start):
            if message:
                return f"{one[3:][0].upper()}{one[4:]} de {what}: {message}" if what else f"Tienes {one}: {message}"
            return f"Tienes {one} de {what}." if what else f"Tienes {one}."
    rest = " ".join(part for part in (f"{what}." if what else "", message) if part)
    if key.startswith("banco"):
        return f"Aviso del banco. {rest}" if rest else "Tienes un aviso del banco."
    app = _clean(app)[:40]
    return f"Aviso de {app}. {rest}" if rest else f"Tienes un aviso de {app}."


class PhoneVoice:
    """Its own thread; only one server does it (`lease`, an AutopilotLock)."""

    def __init__(self, clients: Callable[[str], Any], say: Callable[..., str], lease: Any,
                 in_scene: Callable[[], bool], in_quiet_hours: Callable[[], bool],
                 clock: Callable[[], float] = time.monotonic, sleep: Callable[[float], None] = time.sleep):
        self.clients = clients
        self.say = say
        self.lease = lease
        self.in_scene = in_scene
        self.in_quiet_hours = in_quiet_hours
        self.clock = clock
        self.sleep = sleep
        self.stop_event = threading.Event()
        self.thread: threading.Thread | None = None
        self.seen: dict[str, int] = {}          # robot -> last notice looked at
        self.said: dict[str, float] = {}        # sentence -> when
        self.offline_until: dict[str, float] = {}
        self.last_robot = "B"

    def start(self) -> None:
        if self.thread is None or not self.thread.is_alive():
            self.thread = threading.Thread(target=self._loop, name="duo-phone", daemon=True)
            self.thread.start()

    def _loop(self) -> None:
        wait = TICK_S
        while not self.stop_event.wait(wait):
            try:
                wait = TICK_BUSY_S if self.in_scene() or person_busy(0.5) else TICK_S
                if self.in_quiet_hours():
                    wait = 20.0
                elif self.lease.try_acquire("avisos del móvil"):
                    self.tick()
            except Exception as exc:
                logger.debug("Phone voice: %s", type(exc).__name__)

    def _ask(self, robot: str, after: int = 0) -> dict[str, Any]:
        client = self.clients(robot)
        if client is None or self.clock() < self.offline_until.get(robot, 0.0):
            return {}
        try:
            return client.phone_info(after) or {}
        except Exception as exc:
            slow = isinstance(exc, requests.Timeout) and not isinstance(exc, requests.ConnectTimeout)
            self.offline_until[robot] = self.clock() + (BUSY_S if slow else OFFLINE_S)
            return {}

    def tick(self) -> None:
        order = ("A", "B") if self.last_robot == "B" else ("B", "A")  # they take turns
        for robot in order:
            info = self._ask(robot, self.seen.get(robot, 0))
            notice = info.get("notice")
            if not isinstance(notice, dict) or not notice.get("app"):
                continue
            number = int(notice.get("id") or 0)
            if self.seen.get(robot) == number:
                continue
            self.seen[robot] = number
            app, sender = str(notice["app"]), str(notice.get("from") or "")
            call = is_call(app)
            age = float(notice.get("age_ms") or 0) / 1000.0
            until = self.clock() + (MAX_AGE_CALL_S if call else MAX_AGE_S) - age
            full = info.get("speak") == "all"
            text = phrase(app, sender, read=full, text=str(notice.get("text") or ""))
            # The same notice reaches both robots. If each says it in its own words,
            # what counts is its first line; if both read it, the sentence is enough.
            key = "app:" + app.casefold()
            other_robot = "B" if robot == "A" else "A"
            now = self.clock()
            self.said = {k: t for k, t in self.said.items() if now - t < MAX_AGE_S}
            if now - self.said.get(f"{robot}|{text}", -1e9) < (REPEAT_CALL_S if call else REPEAT_S):
                continue
            # One that could not be reached for a while may get it late: as long as it keeps it.
            if now - self.said.get(f"{other_robot}|{text}", -1e9) < (REPEAT_CALL_S if call else MAX_AGE_S):
                continue
            other = max(self.said.get(f"{key}:{other_robot}:{mode}", -1e9)
                        for mode in (True, False) if not (mode and full))
            if now - other < MAX_AGE_CALL_S:
                continue  # the other robot has just said it
            if self.speak(robot, text, until):
                now = self.clock()
                self.said[f"{robot}|{text}"] = now
                self.said[f"{key}:{robot}:{full}"] = now
                self.last_robot = robot

    def _free(self, ignore_mic: bool) -> bool:
        """Neither robot sounds, nor is anybody talking to them."""
        for robot in ("A", "B"):
            client = self.clients(robot)
            if client is None or self.clock() < self.offline_until.get(robot, 0.0):
                continue
            try:
                st = client.playback_status(timeout=2.0)
            except Exception:
                continue  # the one that speaks says so itself
            if st.get("playing") or int(st.get("audio_queue_depth") or 0) > 0:
                return False
            if not ignore_mic:
                mic = str(st.get("mic_state") or "").lower()
                if any(word in mic for word in MIC_BUSY):
                    return False
                try:
                    if client.audio_status(timeout=2.0).get("ready"):
                        return False  # an order that nobody has collected yet
                except Exception:
                    pass
        return True

    def speak(self, robot: str, text: str, until: float) -> bool:
        """Waits for its turn, without a sign to the others: a game or an order would
        take it for the person using the robots. False if the moment passed."""
        mic_since = None
        while True:
            if self.clock() >= until:
                return False
            if not person_busy(0.5) and not self.in_scene():
                mic_since = self.clock() if mic_since is None else mic_since
                if self._free(self.clock() - mic_since > MIC_WAIT_S):
                    break
            else:
                mic_since = None
            self.sleep(1.0)
        info = {r: self._ask(r) for r in ("A", "B")}
        if any(i.get("music") for i in info.values()):  # not over a song of the card
            return False
        # Meanwhile it may have gone to sleep, or the notices or the voice been turned off.
        if not info[robot].get("notice") or self.in_quiet_hours():
            return False
        # Only one try: after an error the robot may have spoken anyway.
        self.say(robot, text)
        return True
