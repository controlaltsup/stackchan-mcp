"""The robots say that a phone notice has arrived (person asked 31-dic).

The phone sends its notices to the robots (POST /phone, MacroDroid). They have no
voice of their own, so this asks them (GET /phone) and one of them speaks, never
both. What is said is chosen in /status, each robot its own: nothing, only the kind
("Tienes un WhatsApp") or also what the notice shows. From 23 to 8 and asleep the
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
REPEAT_S = 60.0      # a chat with many messages: the same sentence once a minute
REPEAT_CALL_S = 20.0
MIC_WAIT_S = 6.0     # somebody may be giving an order; a television never stops
MIC_BUSY = ("trigger", "record", "send")
MAX_CHARS = 160


def _split(app: str, sender: str) -> tuple[str, str]:
    """A macro may send everything in the first line: "WhatsApp: Ana"."""
    if not sender and ":" in app:
        app, sender = app.split(":", 1)
    return app.strip(" :"), sender.strip()


def _clean(text: str) -> str:
    text = re.sub(r"\(\d+ mensajes?[^)]*\)", "", text)  # "Ana (3 mensajes)"
    text = " ".join(re.sub(r"https?://\S+", "un enlace", text).split())
    if len(text) > MAX_CHARS:
        text = text[:MAX_CHARS].rsplit(" ", 1)[0].rstrip(",;:")
    return text.rstrip(".")


def is_call(app: str) -> bool:
    return app.casefold().startswith("llamada")


def phrase(app: str, sender: str = "", read: bool = False) -> str:
    """What the robot says. read: also what the notice shows."""
    app, sender = _split(app, sender)
    what = _clean(sender) if read else ""
    key = app.casefold()
    if key.startswith("llamada perdida"):
        return f"Tienes una llamada perdida de {what}." if what else "Tienes una llamada perdida."
    if key.startswith("llamada"):
        return f"Te está llamando {what}." if what else "Te están llamando."
    for start, one in (("whatsapp", "un WhatsApp"), ("telegram", "un Telegram"),
                       ("gmail", "un correo"), ("correo", "un correo")):
        if key.startswith(start):
            return f"Tienes {one} de {what}." if what else f"Tienes {one}."
    if key.startswith("banco"):
        return f"Aviso del banco. {what}." if what else "Tienes un aviso del banco."
    app = _clean(app)[:40]
    return f"Aviso de {app}. {what}." if what else f"Tienes un aviso de {app}."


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

    def _ask(self, robot: str) -> dict[str, Any]:
        client = self.clients(robot)
        if client is None or self.clock() < self.offline_until.get(robot, 0.0):
            return {}
        try:
            return client.phone_info() or {}
        except Exception as exc:
            slow = isinstance(exc, requests.Timeout) and not isinstance(exc, requests.ConnectTimeout)
            self.offline_until[robot] = self.clock() + (BUSY_S if slow else OFFLINE_S)
            return {}

    def tick(self) -> None:
        order = ("A", "B") if self.last_robot == "B" else ("B", "A")  # they take turns
        for robot in order:
            info = self._ask(robot)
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
            text = phrase(app, sender, read=info.get("speak") == "all")
            # The same notice reaches both robots, and they may say it in
            # different words: what counts is its first line.
            keys = (text, "app:" + app.casefold())
            now = self.clock()
            self.said = {k: t for k, t in self.said.items() if now - t < REPEAT_S}
            if now - self.said.get(text, -1e9) < (REPEAT_CALL_S if call else REPEAT_S):
                continue
            other = self.said.get(f"{keys[1]}:{'B' if robot == 'A' else 'A'}", -1e9)
            if now - other < MAX_AGE_CALL_S:
                continue  # the other robot has just said it
            if self.speak(robot, text, until):
                now = self.clock()
                self.said[text] = now
                self.said[f"{keys[1]}:{robot}"] = now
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
