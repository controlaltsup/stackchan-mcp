"""Good morning: the first time the robots see the person in the morning, they
tell the weather, today's agenda and a headline (person asked 23-dic).

The autopilot thread asks due() between scenes. While today's greeting is
pending, one robot slowly looks around for a face every few minutes; a face
must show up in two photos before they speak. Saying "buenos días" to a robot
works too. The greeting is given once a day (shared file, both servers).

  STACKCHAN_MORNING="1"             0 = no greeting on their own
  STACKCHAN_MORNING_HOURS="8-13"    hours in which they look for the person
  STACKCHAN_MORNING_SEEK_MIN="5"    minutes between looks (3x slower after an hour)
  STACKCHAN_WEATHER_PLACE="Lugo"    town for the forecast (see weather.py)
  STACKCHAN_AGENDA_ICS="https://…"  calendars (see agenda.py)
Without a town or a calendar, that part is left out.
"""

from __future__ import annotations

import contextlib
import json
import logging
import os
import tempfile
import time
from collections.abc import Callable
from datetime import date, datetime
from typing import Any

from . import agenda, weather
from .activity import is_autopilot_thread, person_busy
from .news import DEFAULT_NEWS_RSS, fetch_random_headline
from .stackchan_config import env_float
from .voice_commands import time_in_words, voice_log

logger = logging.getLogger("stackchan.morning")

STATE_FILE = os.path.join(tempfile.gettempdir(), "stackchan_buenos_dias.json")
MAX_EVENTS = 4
SEEK_LIMIT_S = 90.0        # longest look around (the autopilot lease is 240 s)
PATIENT_AFTER = 12         # looks without seeing anyone before slowing down
MAX_FAILURES = 3           # greetings that failed today before giving up

DAYS = ("lunes", "martes", "miércoles", "jueves", "viernes", "sábado", "domingo")
MONTHS = ("enero", "febrero", "marzo", "abril", "mayo", "junio", "julio", "agosto",
          "septiembre", "octubre", "noviembre", "diciembre")
COUNT_WORDS = {1: "una cosa", 2: "dos cosas", 3: "tres cosas", 4: "cuatro cosas", 5: "cinco cosas"}


def parse_hours(value: str, default: tuple[int, int] = (8, 13)) -> tuple[int, int]:
    try:
        start, end = (int(v) for v in value.split("-"))
    except ValueError:
        return default
    return (start, end) if 0 <= start < end <= 24 else default


def clock(when: datetime) -> str:
    """ "a las cinco y cuarto de la tarde" """
    words = time_in_words(when.hour, when.minute).rstrip(".")
    return words.replace("Son las", "a las", 1).replace("Es la", "a la", 1)


def agenda_text(events: list[agenda.Event], now: datetime) -> str:
    """What is left of today, as one spoken text."""
    left = [e for e in events if e.start is None or (e.end or e.start) >= now]
    if not left:
        return "No tienes nada en la agenda. ¡Día libre!" if not events else "Ya no te queda nada en la agenda."
    parts = [(f"{clock(e.start)}, " if e.start else "todo el día, ") + e.title.rstrip(" .")
             for e in left[:MAX_EVENTS]]
    more = len(left) - len(parts)
    if more:
        parts.append(f"y {more} más" if more > 1 else "y otra más")
    count = COUNT_WORDS.get(len(left), f"{len(left)} cosas")
    return f"En la agenda tienes {count}: {'; '.join(parts)}."


class Morning:
    def __init__(self, duo: Any, tools: dict[str, Callable[..., str]], state_file: str = STATE_FILE):
        self.duo = duo
        self.tools = tools
        self.state_file = state_file
        self.enabled = os.environ.get("STACKCHAN_MORNING", "1").strip().lower() not in {"0", "false", "no"}
        self.hours = parse_hours(os.environ.get("STACKCHAN_MORNING_HOURS", ""))
        self.seek_s = max(60.0, env_float("STACKCHAN_MORNING_SEEK_MIN", 5.0) * 60)
        self.next_seek = 0.0  # monotonic
        self.looks = 0
        self.looks_day = ""
        self.seeker = "A"
        self.no_camera = False
        self.birthday: Any = None  # birthday.py: that day the party comes first
        self.sources: tuple[float, str | None, str | None] | None = None  # (when, weather, agenda)

    # ---- once a day -----------------------------------------------------

    def _load(self) -> dict:
        try:
            with open(self.state_file, encoding="utf-8") as f:
                data = json.load(f)
        except (OSError, ValueError):
            return {}
        return data if isinstance(data, dict) and data.get("day") == date.today().isoformat() else {}

    def _save(self, **changes: Any) -> None:
        data = {**self._load(), **changes, "day": date.today().isoformat()}
        try:
            tmp = f"{self.state_file}.{os.getpid()}.tmp"
            with open(tmp, "w", encoding="utf-8") as f:
                json.dump(data, f)
            os.replace(tmp, self.state_file)
        except OSError as exc:
            logger.warning("Morning: could not save the state: %s", exc)

    def pending(self) -> bool:
        """Today's greeting has not been given and it is still morning."""
        start, end = self.hours
        if not self.enabled or not start <= time.localtime().tm_hour < end:
            return False
        state = self._load()
        return not state.get("done") and int(state.get("failures", 0)) < MAX_FAILURES

    def due(self) -> bool:
        if self.no_camera or time.monotonic() < self.next_seek:
            return False
        if self.pending():
            return True
        self.postpone(30.0)  # nothing to do now: look at the clock and the file less often
        return False

    def postpone(self, seconds: float = 60.0) -> None:
        self.next_seek = time.monotonic() + seconds

    # ---- what they tell ---------------------------------------------------

    def _gather(self) -> tuple[str | None, str | None]:
        """Weather and agenda texts, kept for half an hour. None = not set up."""
        if self.sources is not None and time.monotonic() - self.sources[0] < 1800:
            return self.sources[1], self.sources[2]
        sky = plans = None
        failed = False
        place = os.environ.get("STACKCHAN_WEATHER_PLACE", "").strip()
        if place:
            try:
                sky = weather.today(place)
            except Exception as exc:  # noqa: BLE001
                failed = True
                voice_log(f"buenos días: sin el tiempo ({type(exc).__name__})")
        urls = os.environ.get("STACKCHAN_AGENDA_ICS", "").strip()
        if urls:
            try:
                plans = agenda_text(agenda.fetch_today(urls), datetime.now())
            except Exception as exc:  # noqa: BLE001 - fetch_today hides the address
                failed = True
                plans = "Hoy no he podido abrir tu agenda."
                voice_log(f"buenos días: sin agenda ({exc})")
        self.sources = None if failed else (time.monotonic(), sky, plans)
        return sky, plans

    def lines(self, first: str) -> list[dict[str, str]]:
        """The dialogue; `first` is the robot that saw or heard the person."""
        second = "B" if first == "A" else "A"
        now = datetime.now()
        sky, plans = self._gather()
        out = [{"robot": first, "mood": "contento",
                "text": f"¡Buenos días! Hoy es {DAYS[now.weekday()]}, {now.day} de {MONTHS[now.month - 1]}."}]
        if sky:
            out.append({"robot": first, "text": sky, "mood": "tranquilo"})
        if plans:
            out.append({"robot": second, "text": plans, "mood": "pensativo"})
        try:
            title = fetch_random_headline(os.environ.get("STACKCHAN_NEWS_RSS", "").strip() or DEFAULT_NEWS_RSS)
        except Exception as exc:  # noqa: BLE001
            logger.warning("Morning: could not read news: %s", exc)
            title = None
        if title:
            out.append({"robot": second, "mood": "tranquilo", "text": f"Y un titular: {title.rstrip(' .')}."})
        out.append({"robot": first, "text": "¡Que tengas muy buen día!", "mood": "contento"})
        return out

    def greet(self, first: str) -> str:
        """Tell it all now. Raises nothing the autopilot would have to handle."""
        self._save(done=True)  # before speaking: never twice, even if this hangs
        if self.birthday is not None and self.birthday.pending():
            party = self.birthday.celebrate(first)
            if is_autopilot_thread():
                if person_busy():
                    self._save(done=False)  # they want something else now: greet later
                    return party
                self.birthday.renew()
        result = self.tools["dialogue"](lines=self.lines(first), look_at_each_other=False)
        # A robot that did not answer: allow another try later.
        if result.startswith("❌") or "[❌" in result:
            self._save(done=False, failures=int(self._load().get("failures", 0)) + 1)
            return f"buenos días (falló: {result.splitlines()[0][:80]})"
        return "buenos días"

    # ---- looking for the person ---------------------------------------------

    def _confirm_face(self, robot: str) -> bool:
        """A face in 2 of 3 more photos: one false detection must not use up
        today's greeting in an empty room."""
        from .duo_seek import photo, start_camera
        from .face_follow import get_detector
        client = self.duo.client(robot)
        if not start_camera(self.duo, robot):
            return False
        hits = 0
        try:
            for _ in range(3):
                jpeg = photo(self.duo, robot)
                if jpeg is not None and get_detector().detect(jpeg)[0]:
                    hits += 1
                if hits == 2:
                    return True
                time.sleep(0.3)
        finally:
            with contextlib.suppress(Exception):
                client.stop_camera_session()
        return False

    def look_for_person(self, robot: str) -> bool:
        """Look around with one robot. Leaves it facing the person: the caller
        glides the head back."""
        from .duo_seek import seek_person
        with self.duo.lock:
            return seek_person(self.duo, robot, SEEK_LIMIT_S) is not None and self._confirm_face(robot)

    def play(self) -> str:
        """Look for the person with one robot; greet if they are there."""
        from .duo_seek import SEEK_DPS, check_opencv
        duo = self.duo
        today = date.today().isoformat()
        if self.looks_day != today:
            self.looks_day, self.looks = today, 0
        self.looks += 1
        self.postpone(self.seek_s * (3 if self.looks > PATIENT_AFTER else 1))
        try:
            check_opencv()
        except RuntimeError as exc:
            self.no_camera = True  # until the server restarts; "buenos días" by voice still works
            voice_log(f"buenos días: {exc}")
            return "buenos días (falta OpenCV)"
        robot = self.seeker
        self.seeker = "B" if robot == "A" else "A"
        self._gather()  # so they do not go quiet once they have seen you
        try:
            if not self.look_for_person(robot):
                return f"buenos días: {duo_name(robot)} no ha visto a nadie"
            return f"{self.greet(robot)} ({duo_name(robot)} te vio)"
        finally:
            with duo.lock:
                duo.glide(robot, duo.look_x[robot], duo.look_y, SEEK_DPS)

    def describe(self) -> str:
        state = self._load()
        if not self.enabled:
            when = "apagado"
        elif state.get("done"):
            when = "ya dado hoy"
        elif int(state.get("failures", 0)) >= MAX_FAILURES:
            when = "hoy ha fallado varias veces, mañana otra vez"
        else:
            when = "pendiente" if self.pending() else "esperando a la mañana"
        place = os.environ.get("STACKCHAN_WEATHER_PLACE", "").strip()
        calendars = len(os.environ.get("STACKCHAN_AGENDA_ICS", "").split())
        return (f"☀️ Buenos días: {when} (de {self.hours[0]} a {self.hours[1]} h). "
                f"Tiempo: {place or 'falta STACKCHAN_WEATHER_PLACE en .env'}. "
                f"Agenda: {f'{calendars} calendario(s)' if calendars else 'falta STACKCHAN_AGENDA_ICS en .env'}.")


def duo_name(robot: str) -> str:
    from .duo import robot_label
    return robot_label(robot)
