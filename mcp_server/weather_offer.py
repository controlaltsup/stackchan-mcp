"""Once a day one robot asks the person if they want the weather forecast and,
if they say yes, tells today's and tomorrow's (person asked 31-dic).

It asks by itself from the first hour of the window, never in the person's
working hours (the robots must be silent then) nor in the quiet hours of the
autopilot. The forecast is read first: without it, the question is not asked.
If nobody answers, it asks once more an hour later and no more that day.

  STACKCHAN_WEATHER_ASK="1"            0 = never ask
  STACKCHAN_WEATHER_ASK_PLACE="Lugo"   town, or "name: latitude, longitude";
                                       empty = STACKCHAN_WEATHER_PLACE; none = never ask.
                                       It can also be the only line of .env.tiempo, next
                                       to .env (git ignores both: this repository is public)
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

from . import weather
from .morning import parse_hours
from .voice_commands import voice_log

logger = logging.getLogger("stackchan.weather_offer")

ENV_FILE = Path(__file__).resolve().parents[1] / ".env.tiempo"
STATE_FILE = os.path.join(tempfile.gettempdir(), "stackchan_tiempo.json")
MAX_ASKS = 2            # the second one only if nobody answered the first
RETRY_S = 3600.0
NO_FORECAST_S = 1800.0
EVENING = 16            # from this hour, "today" is only what is left of it
# End of the working day, in minutes, for Monday to Friday; it starts at 8:00.
WORK_START = 8 * 60
WORK_END = {0: 1050, 1: 1050, 2: 1050, 3: 1050, 4: 900}
YES_NO = "Dime: sí, sí. O: no, no."


def in_work_hours(now: datetime) -> bool:
    return WORK_START <= now.hour * 60 + now.minute < WORK_END.get(now.weekday(), 0)


def configured_place() -> str:
    value = os.environ.get("STACKCHAN_WEATHER_ASK_PLACE", "").strip()
    if not value:
        with contextlib.suppress(OSError, UnicodeDecodeError):
            for line in ENV_FILE.read_text(encoding="utf-8-sig").splitlines():
                key, _, rest = line.partition("=")
                if key.strip() == "STACKCHAN_WEATHER_ASK_PLACE":
                    value = rest.strip().strip("\"'")
    return value or os.environ.get("STACKCHAN_WEATHER_PLACE", "")


def parse_place(value: str) -> tuple[str, str]:
    """ "Lugo: 43.01, -7.56" -> (name to say, place for weather.locate) """
    name, sep, where = value.partition(":")
    if sep and where.strip():
        return name.strip(), where.strip()
    value = value.strip()
    return ("" if re.fullmatch(r"[-\d.,\s]+", value) else value.split(",")[0].strip()), value


def describe_hours(when: str, hours: list[tuple]) -> str:
    """One spoken text from (code, temperature, rain %, gusts km/h) of some hours."""
    temps = [h[1] for h in hours if h[1] is not None]
    if not temps:
        raise ValueError("previsión incompleta")
    codes = [int(h[0]) for h in hours if h[0] is not None]
    sky, wet = weather.SKY.get(max(codes), ("", False)) if codes else ("", False)
    low, high = weather.degrees(min(temps)), weather.degrees(max(temps))
    degrees = f"unos {low} grados" if low == high else f"entre {low} y {high} grados"
    text = f"{when}, {sky}, {degrees}." if sky else f"{when}, {degrees}."
    if wet or max((h[2] or 0 for h in hours), default=0) >= 50:
        text += " Llévate el paraguas."
    if max((h[3] or 0 for h in hours), default=0) >= 60:
        text += " Y ojo, que sopla mucho viento."
    return text


def describe(hourly: dict, now: datetime) -> list[str]:
    """Today (what is left of it) and tomorrow, from an Open-Meteo "hourly" block."""
    rows = list(zip(hourly["time"], hourly["weather_code"], hourly["temperature_2m"],
                    hourly["precipitation_probability"], hourly["wind_gusts_10m"], strict=True))
    this_hour = now.strftime("%Y-%m-%dT%H:00")
    today = now.date().isoformat()
    tomorrow = (now.date() + timedelta(days=1)).isoformat()
    return [
        describe_hours("Lo que queda de hoy" if now.hour >= EVENING else "Hoy",
                       [r[1:] for r in rows if r[0].startswith(today) and r[0] >= this_hour]),
        describe_hours("Mañana", [r[1:] for r in rows if r[0].startswith(tomorrow)]),
    ]


def forecast(place: str, now: datetime, timeout: float = weather.WEATHER_TIMEOUT) -> list[str]:
    lat, lon = weather.locate(place, timeout)
    resp = weather.requests.get(weather.FORECAST_URL, timeout=timeout, params={
        "latitude": lat, "longitude": lon, "timezone": "auto", "forecast_days": 2,
        "hourly": "weather_code,temperature_2m,precipitation_probability,wind_gusts_10m"})
    resp.raise_for_status()
    return describe(resp.json().get("hourly") or {}, now)


class WeatherOffer:
    """`auto` is the autopilot: it lends the question and answer of the headlines."""

    def __init__(self, auto: Any, parse: Callable[[str], str | None], state_file: str = STATE_FILE):
        self.auto = auto
        self.parse = parse
        self.state_file = state_file
        self.enabled = os.environ.get("STACKCHAN_WEATHER_ASK", "1").strip().lower() not in {"0", "false", "no"}
        self.name, self.place = parse_place(configured_place())
        self.hours = parse_hours(os.environ.get("STACKCHAN_WEATHER_ASK_HOURS", ""), (10, 22))
        self.next_try = 0.0  # monotonic

    # ---- once a day -----------------------------------------------------------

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
            asked = int(state.get("asked", 0))
            if (not state.get("answered") and asked < MAX_ASKS
                    and (not asked or time.time() - float(state.get("at", 0)) >= RETRY_S)):
                return True
        self.postpone(30.0)  # look at the clock and the file less often
        return False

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
            texts = forecast(self.place, datetime.now())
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
        self._save(answered=True)
        if answer == "yes":
            for text in texts:
                auto._speak(robot, text, "tranquilo")
            return f"tiempo ({robot}): contado"
        auto._speak(robot, "Vale, nada de tiempo." if answer == "no" else
                    "No te he entendido. Mañana te lo vuelvo a preguntar.", "tranquilo")
        return f"tiempo ({robot}): respuesta «{transcript}» → {'no' if answer == 'no' else 'no entendida'}"

    def describe(self) -> str:
        state = self._load()
        asked = int(state.get("asked", 0))
        if not self.enabled:
            when = "apagado"
        elif not self.place:
            when = "falta STACKCHAN_WEATHER_ASK_PLACE en .env.tiempo"
        elif state.get("answered"):
            when = "ya preguntado y contestado hoy"
        elif asked >= MAX_ASKS:
            when = "hoy nadie ha contestado, mañana otra vez"
        elif asked:
            when = "preguntado sin respuesta, lo intentará una vez más"
        else:
            when = "pendiente de preguntar hoy"
        return (f"🌦️ Ofrecer el tiempo{f' de {self.name}' if self.name else ''}: {when} "
                f"(de {self.hours[0]} a {self.hours[1]} h, fuera del horario laboral).")
