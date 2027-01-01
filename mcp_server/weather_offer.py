"""One robot asks the person if they want the weather forecast and,
if they say yes, tells today's and tomorrow's (person asked 31-dic).

It asks by itself from the first hour of the window, never in the person's
working hours (the robots must be silent then) nor in the quiet hours of the
autopilot. The forecast is read first: without it, the question is not asked.
Once it has told it, it does not ask again until the next day. While it has not
(a "no", nobody there, not understood), it asks again, at most once an hour, like
the headlines (person asked 1-ene).
Before telling each day, an animated icon of its weather fills the screen for
about three seconds (person asked 1-ene): short clips in weather_icons/, sent
as a video (video.py). Without them, it just tells it.

  STACKCHAN_WEATHER_ASK="1"            0 = never ask
  STACKCHAN_WEATHER_ASK_PLACE="Lugo"   town, or "name: latitude, longitude";
                                       empty = STACKCHAN_WEATHER_PLACE; none = never ask.
                                       It can also be a line of .env.tiempo, next
                                       to .env (git ignores both: this repository is public)
  STACKCHAN_WEATHER_METEOGALICIA="27028"  INE code of a Galician municipality, in .env or
                                       .env.tiempo: MeteoGalicia's forecast (1-ene), and
                                       Open-Meteo's for the place above only if it fails
  STACKCHAN_WEATHER_ASK_HOURS="10-22"  hours in which it may ask
"""

from __future__ import annotations

import contextlib
import json
import logging
import os
import random
import re
import tempfile
import time
from collections.abc import Callable
from datetime import date, datetime, timedelta
from pathlib import Path
from typing import Any

from . import video, weather
from .morning import parse_hours
from .voice_commands import voice_log

logger = logging.getLogger("stackchan.weather_offer")

ENV_FILE = Path(__file__).resolve().parents[1] / ".env.tiempo"
STATE_FILE = os.path.join(tempfile.gettempdir(), "stackchan_tiempo.json")
RETRY_S = 3600.0        # between questions while the forecast has not been told
NO_FORECAST_S = 1800.0
EVENING = 16            # from this hour, "today" is only what is left of it
# End of the working day, in minutes, for Monday to Friday; it starts at 8:00.
WORK_START = 8 * 60
WORK_END = {0: 1050, 1: 1050, 2: 1050, 3: 1050, 4: 900}
# Public holidays (month, day): national, regional and local. Keep in
# step with firmware/src/audio_volume.cpp.
HOLIDAYS = {(1, 1), (1, 6), (5, 1), (5, 17), (6, 24), (7, 25), (8, 15), (10, 12), (11, 1), (12, 6), (12, 8), (12, 25)}
EXTRA_HOLIDAYS = {date(2027, 3, 19)}  # only some years (published every autumn): add them here
ICON_DIR = Path(__file__).resolve().parent / "weather_icons"
ICON_FPS, ICON_LOOPS = 8, 3      # clips of 8 pictures: 3 seconds
ICON_WAIT_S = 4.0                # the robot refuses them while it still listens or plays
WINDY = 60                       # km/h
YES_NO = "Dime: sí, sí. O: no, no."


def easter(year: int) -> date:
    a, b, c = year % 19, year // 100, year % 100
    h = (19 * a + b - b // 4 - (b - (b + 8) // 25 + 1) // 3 + 15) % 30
    l = (32 + 2 * (b % 4) + 2 * (c // 4) - h - c % 4) % 7  # noqa: E741
    n = h + l - 7 * ((a + 11 * h + 22 * l) // 451) + 114
    return date(year, n // 31, n % 31 + 1)


def is_holiday(day: date) -> bool:
    """Carnival Tuesday, Holy Thursday and Good Friday move with Easter."""
    return ((day.month, day.day) in HOLIDAYS or day in EXTRA_HOLIDAYS
            or (day - easter(day.year)).days in {-47, -3, -2})


def in_work_hours(now: datetime) -> bool:
    return not is_holiday(now.date()) and WORK_START <= now.hour * 60 + now.minute < WORK_END.get(now.weekday(), 0)


def setting(name: str) -> str:
    """From .env or, if it is not there, from .env.tiempo."""
    value = os.environ.get(name, "").strip()
    if not value:
        with contextlib.suppress(OSError, UnicodeDecodeError):
            for line in ENV_FILE.read_text(encoding="utf-8-sig").splitlines():
                key, _, rest = line.partition("=")
                if key.strip() == name:
                    value = rest.strip().strip("\"'")
    return value


def parse_place(value: str) -> tuple[str, str]:
    """ "Lugo: 43.01, -7.56" -> (name to say, place for weather.locate) """
    name, sep, where = value.partition(":")
    if sep and where.strip():
        return name.strip(), where.strip()
    value = value.strip()
    return ("" if re.fullmatch(r"[-\d.,\s]+", value) else value.split(",")[0].strip()), value


def icon_for(hours: list[tuple]) -> str:
    """Name of the drawing, from the same hours and the same code as the text."""
    code = max((int(h[0]) for h in hours if h[0] is not None), default=3)
    night = all(h[4] == 0 for h in hours)
    if code <= 3 and max((h[3] or 0 for h in hours), default=0) >= WINDY:
        return "viento"
    if code == 0:
        return "luna" if night else "sol"
    if code <= 2:
        return "luna_nube" if night else "sol_nube"
    if code == 3:
        return "nube"
    if code <= 48:
        return "niebla"
    if code <= 57:
        return "llovizna"
    if 71 <= code <= 77 or code in (85, 86):
        return "nieve"
    if code >= 95:
        return "tormenta"
    return "chubascos" if code >= 80 and not night else "lluvia"


def describe_hours(when: str, hours: list[tuple]) -> str:
    """One spoken text from (code, temperature, rain %, gusts km/h, is day) of some hours."""
    temps = [h[1] for h in hours if h[1] is not None]
    if not temps:
        raise ValueError("previsión incompleta")
    codes = [int(h[0]) for h in hours if h[0] is not None]
    sky, wet = weather.SKY.get(max(codes), ("", False)) if codes else ("", False)
    low, high = weather.degrees(min(temps)), weather.degrees(max(temps))
    mean = weather.degrees(sum(temps) / len(temps))
    degrees = f"unos {low} grados" if low == high else f"entre {low} y {high} grados, con {mean} de media"
    text = f"{when}, {sky}, {degrees}." if sky else f"{when}, {degrees}."
    if wet or max((h[2] or 0 for h in hours), default=0) >= 50:
        text += " Llévate el paraguas."
    if max((h[3] or 0 for h in hours), default=0) >= WINDY:
        text += " Y ojo, que sopla mucho viento."
    return text


def describe(hourly: dict, now: datetime) -> list[tuple[str, str]]:
    """(text, icon clip) of today (what is left of it) and tomorrow, from an
    Open-Meteo "hourly" block."""
    rows = list(zip(hourly["time"], hourly["weather_code"], hourly["temperature_2m"],
                    hourly["precipitation_probability"], hourly["wind_gusts_10m"], hourly["is_day"],
                    strict=True))
    this_hour = now.strftime("%Y-%m-%dT%H:00")
    today = now.date().isoformat()
    tomorrow = (now.date() + timedelta(days=1)).isoformat()
    left = [r[1:] for r in rows if r[0].startswith(today) and r[0] >= this_hour]
    next_day = [r[1:] for r in rows if r[0].startswith(tomorrow)]
    when = "Lo que queda de hoy" if now.hour >= EVENING else "Hoy"
    return [(describe_hours(when, left), f"{icon_for(left)}_hoy"),
            (describe_hours("Mañana", next_day), f"{icon_for(next_day)}_manana")]


def forecast(place: str, now: datetime, timeout: float = weather.WEATHER_TIMEOUT) -> list[tuple[str, str]]:
    lat, lon = weather.locate(place, timeout)
    resp = weather.requests.get(weather.FORECAST_URL, timeout=timeout, params={
        "latitude": lat, "longitude": lon, "timezone": "auto", "forecast_days": 2,
        "hourly": "weather_code,temperature_2m,precipitation_probability,wind_gusts_10m,is_day"})
    resp.raise_for_status()
    return describe(resp.json().get("hourly") or {}, now)


class WeatherOffer:
    """`auto` is the autopilot: it lends the question and answer of the headlines."""

    def __init__(self, auto: Any, parse: Callable[[str], str | None], state_file: str = STATE_FILE):
        self.auto = auto
        self.parse = parse
        self.state_file = state_file
        self.enabled = os.environ.get("STACKCHAN_WEATHER_ASK", "1").strip().lower() not in {"0", "false", "no"}
        self.name, self.place = parse_place(setting("STACKCHAN_WEATHER_ASK_PLACE")
                                            or os.environ.get("STACKCHAN_WEATHER_PLACE", ""))
        self.concello = setting("STACKCHAN_WEATHER_METEOGALICIA")
        self.source = "MeteoGalicia" if self.concello else "Open-Meteo"
        self.hours = parse_hours(os.environ.get("STACKCHAN_WEATHER_ASK_HOURS", ""), (10, 22))
        self.next_try = 0.0  # monotonic

    # ---- told once a day -----------------------------------------------------------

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
            logger.warning("Weather offer: could not save the state: %s", exc)

    def postpone(self, seconds: float = 60.0) -> None:
        self.next_try = time.monotonic() + seconds

    def due(self) -> bool:
        if not self.enabled or not self.place or time.monotonic() < self.next_try:
            return False
        now = datetime.now()
        if self.hours[0] <= now.hour < self.hours[1] and not in_work_hours(now):
            state = self._load()
            if not state.get("told") and time.time() - float(state.get("at", 0)) >= RETRY_S:
                return True
        self.postpone(30.0)  # look at the clock and the file less often
        return False

    # ---- the forecast ---------------------------------------------------------

    def read(self) -> list[tuple[str, str]]:
        """Both days, from MeteoGalicia if it is set up; Open-Meteo if it fails."""
        now = datetime.now()
        if self.concello:
            try:
                days = describe(weather.meteogalicia_hourly(self.concello), now)
                self.source = "MeteoGalicia"
                return days
            except Exception as exc:  # noqa: BLE001 - off, or it changed its format
                voice_log(f"tiempo: MeteoGalicia no responde bien ({type(exc).__name__}: {str(exc)[:120]}), "
                          "uso Open-Meteo")
        self.source = "Open-Meteo"
        return forecast(self.place, now)

    # ---- the icon -------------------------------------------------------------

    def show_icon(self, robot: str, icon: str) -> bool:
        """The icon on the whole screen; returns when it is over. Never raises:
        without it the forecast is told all the same."""
        try:
            clip = (ICON_DIR / f"{icon}.mjpg").read_bytes()
            url = self.auto.duo.client(robot).base_url
            deadline = time.monotonic() + ICON_WAIT_S
            while True:
                try:
                    reply = video.send(url, clip, ICON_FPS, ICON_LOOPS)
                    break
                except video.VideoError:  # still recording or playing the last words
                    if time.monotonic() >= deadline:
                        raise
                    time.sleep(0.4)
            time.sleep(float(reply.get("duration_ms", 0)) / 1000)
            return True
        except Exception as exc:  # noqa: BLE001
            voice_log(f"tiempo: sin icono {icon} ({type(exc).__name__}: {exc})")
            return False

    # ---- telling it -------------------------------------------------------------

    def _tell_days(self, robot: str, days: list[tuple[str, str]]) -> str:
        shown = 0
        for text, icon in days:
            self.auto._make_ahead(robot, text)  # the voice is made while the icon shows
            shown += self.show_icon(robot, icon)
            self.auto._speak(robot, text, "tranquilo")
        self._save(told=True)
        return (f"tiempo ({robot}): contado, {shown} de {len(days)} iconos "
                f"({', '.join(i for _, i in days)}), de {self.source}")

    def tell(self, robot: str, day: str) -> str:
        """The spoken order, with no question before (1-ene). `day`: "hoy", "manana",
        "los dos" or "otro". The robots do not offer it again that day."""
        if day == "otro":
            self.auto._speak(robot, "Solo me sé el tiempo de hoy y el de mañana.", "tranquilo")
            return f"tiempo ({robot}): otro día, no lo sabe"
        try:
            if not self.place and not self.concello:
                raise ValueError("falta STACKCHAN_WEATHER_ASK_PLACE en .env.tiempo")
            days = self.read()
        except Exception as exc:  # noqa: BLE001 - no internet, odd answer...
            voice_log(f"tiempo: sin previsión ({type(exc).__name__}: {str(exc)[:120]})")
            self.auto._speak(robot, "Uy, ahora mismo no consigo la previsión del tiempo.", "triste")
            return f"tiempo ({robot}): sin previsión"
        return self._tell_days(robot, {"hoy": days[:1], "manana": days[1:]}.get(day, days))

    # ---- the scene ------------------------------------------------------------

    def play(self, robot: str = "") -> str:
        """Ask, listen and, if the answer is yes, tell it."""
        auto = self.auto
        robot = robot or random.choice("AB")  # noqa: S311
        if not self.place:
            return "tiempo: falta STACKCHAN_WEATHER_ASK_PLACE en .env.tiempo"
        if not auto.mic_idle(robot):
            self.postpone(300.0)
            return f"tiempo omitido ({robot}: micro ocupado)"
        try:
            days = self.read()
        except Exception as exc:  # noqa: BLE001 - no internet, odd answer...
            self.postpone(NO_FORECAST_S)
            voice_log(f"tiempo: sin previsión ({type(exc).__name__})")
            return "tiempo: sin previsión, no se ha preguntado"
        # Before speaking: never over and over, even if this fails half way.
        self._save(asked=int(self._load().get("asked", 0)) + 1, at=time.time())
        where = f" en {self.name}" if self.name else ""
        transcript, answer = "", None
        for question in (f"¿Quieres saber qué tiempo va a hacer hoy y mañana{where}? {YES_NO}",
                         f"Perdona, no te he entendido. {YES_NO}"):
            auto.ask_quietly(robot, question)
            transcript = auto.wait_answer(robot)
            answer = self.parse(transcript)
            if answer is not None or not transcript.strip():
                break
        with contextlib.suppress(Exception):
            auto.duo.led(robot, (0, 0, 0))  # it was green: "speak now"
        if not transcript.strip():
            return f"tiempo ({robot}): nadie ha contestado"
        if answer == "yes":
            return self._tell_days(robot, days)
        auto._speak(robot, "Vale, otro rato." if answer == "no" else
                    "No te he entendido. Luego te lo vuelvo a preguntar.", "tranquilo")
        return f"tiempo ({robot}): respuesta «{transcript}» → {'no' if answer == 'no' else 'no entendida'}"

    def describe(self) -> str:
        state = self._load()
        asked = int(state.get("asked", 0))
        if not self.enabled:
            when = "apagado"
        elif not self.place:
            when = "falta STACKCHAN_WEATHER_ASK_PLACE en .env.tiempo"
        elif state.get("told"):
            when = "ya contado hoy, mañana otra vez"
        elif asked:
            when = f"preguntado {asked} {'vez' if asked == 1 else 'veces'} hoy, aún sin contar"
        else:
            when = "pendiente de preguntar hoy"
        return (f"🌦️ Ofrecer el tiempo{f' de {self.name}' if self.name else ''}: {when} "
                f"(de {self.hours[0]} a {self.hours[1]} h, fuera del horario laboral). Previsión de {self.source}.")
