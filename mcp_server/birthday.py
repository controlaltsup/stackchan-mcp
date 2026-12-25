"""The person's birthday (asked 24-dic): once a year both robots congratulate
them with a dialogue, a song, a dance and lights.

The date is private and this repository is public: it is never written here,
only in .env or in .env.cumple next to it (git ignores both):

  STACKCHAN_BIRTHDAY="1 de enero"   day and month; empty = nothing happens

That day, from 8:00 to 22:55 and outside the autopilot's quiet hours:
  * The party is given once, the first time they see the person or are spoken
    to. In the morning it comes just before the usual "buenos días".
  * If nobody has been seen by ALONE_FROM, they sing anyway; the party still
    waits for the person.
If the PC was off, all this starts when it is switched on, still that day.
"""

from __future__ import annotations

import json
import logging
import os
import random
import tempfile
import time
from collections.abc import Callable
from datetime import datetime
from datetime import time as clock_time
from pathlib import Path
from typing import Any

from .activity import is_autopilot_thread, person_busy
from .morning import MONTHS, PATIENT_AFTER, Morning, duo_name
from .stackchan_config import load_dotenv
from .voice_commands import voice_log

logger = logging.getLogger("stackchan.birthday")

ENV_FILE = Path(__file__).resolve().parents[1] / ".env.cumple"
STATE_FILE = os.path.join(tempfile.gettempdir(), "stackchan_cumple.json")
FROM, UNTIL = clock_time(8, 0), clock_time(22, 55)  # the party ends before the 23-8 silence
ALONE_FROM = clock_time(20, 0)
MAX_FAILURES = 3
DANCES = ("gemelos", "reflejo")  # random dances: always smooth turns

# "1" is the robot that saw or heard the person, "2" the other one.
Script = list[tuple[str, str, str]]
OPENINGS: list[Script] = [
    [("1", "¡Un momento! ¿Sabes qué día es hoy?", "sorprendido"),
     ("2", "¡Claro! Lo tengo guardado en mi memoria más protegida.", "chulo"),
     ("1", "¡Hoy es tu cumpleaños! ¡Muchísimas felicidades!", "contento"),
     ("2", "Has subido de nivel: un año más de experiencia.", "contento"),
     ("1", "Te hemos preparado una canción.", "contento")],
    [("1", "Alerta importante. Detecto un cumpleaños en esta habitación.", "sorprendido"),
     ("2", "¿Es el mío?", "pensativo"),
     ("1", "No. ¡Es el tuyo! ¡Muchas felicidades!", "contento"),
     ("2", "¡Felicidades! La tarta no la hemos traído: las migas se meten en los servos.", "contento"),
     ("1", "Pero traemos una canción.", "contento")],
]
TO_DANCE: Script = [("2", "¡Y ahora, el baile de cumpleaños!", "contento")]
CLOSING: Script = [("1", "¡Que cumplas muchos más!", "contento"),
                   ("2", "Y que nosotros lo celebremos contigo, con la batería llena.", "contento")]
ALONE: Script = [("1", "Hoy no te hemos visto, pero por si nos oyes: ¡feliz cumpleaños!", "contento"),
                 ("2", "Si vienes o nos dices hola, tenemos un baile preparado. Mientras, ¡música!", "contento")]


def parse_birthday(value: str) -> tuple[int, int] | None:
    """ "1 de enero" -> (1, 1): (day, month). None = empty or not understood."""
    words = value.lower().split()
    if len(words) != 3 or words[1] != "de" or words[2] not in MONTHS or not words[0].isdigit():
        return None
    day, month = int(words[0]), MONTHS.index(words[2]) + 1
    try:
        datetime(2000, month, day)
    except ValueError:
        return None
    return day, month


def read_birthday() -> tuple[int, int] | None:
    if not os.environ.get("STACKCHAN_BIRTHDAY", "").strip():
        load_dotenv(ENV_FILE)
    value = os.environ.get("STACKCHAN_BIRTHDAY", "").strip()
    birthday = parse_birthday(value)
    if value and birthday is None:
        logger.warning('Invalid STACKCHAN_BIRTHDAY; expected something like "1 de enero"')
    return birthday


class Birthday:
    def __init__(self, duo: Any, tools: dict[str, Callable[..., str]], morning: Morning,
                 renew: Callable[[], Any] = lambda: None, state_file: str = STATE_FILE,
                 clock: Callable[[], datetime] = datetime.now):
        self.duo = duo
        self.tools = tools
        self.morning = morning  # it knows how to look for the person
        self.renew = renew      # starts the autopilot's scene time limit again
        self.state_file = state_file
        self.clock = clock
        self.date = read_birthday()
        self.sing: Callable[[], str] | None = None     # set by register_duo_tools
        self.prepare: Callable[[], None] | None = None  # makes the song's audio beforehand
        self.prepared = False
        self.heard = False  # the person has just talked to them
        self.next_look = 0.0  # monotonic
        self.looks = 0
        self.no_camera = False
        self.seeker = "A"

    # ---- once a year --------------------------------------------------------

    def _load(self) -> dict:
        try:
            with open(self.state_file, encoding="utf-8") as f:
                data = json.load(f)
        except (OSError, ValueError):
            return {}
        return data if isinstance(data, dict) and data.get("day") == self.clock().date().isoformat() else {}

    def _save(self, **changes: Any) -> None:
        data = {**self._load(), **changes, "day": self.clock().date().isoformat()}
        try:
            tmp = f"{self.state_file}.{os.getpid()}.tmp"
            with open(tmp, "w", encoding="utf-8") as f:
                json.dump(data, f)
            os.replace(tmp, self.state_file)
        except OSError as exc:
            logger.warning("Birthday: could not save the state: %s", exc)

    def _failed(self, key: str) -> None:
        self._save(**{key: False}, failures=int(self._load().get("failures", 0)) + 1)

    def is_today(self) -> bool:
        now = self.clock()
        return self.date == (now.day, now.month)

    def pending(self) -> bool:
        """It is the day, a good time, and the party has not been given."""
        if not self.is_today() or not FROM <= self.clock().time() < UNTIL:
            return False
        state = self._load()
        return not state.get("party") and int(state.get("failures", 0)) < MAX_FAILURES

    def notice(self, robot: str) -> None:
        """The person has just talked to a robot."""
        if self.pending():
            self.heard, self.seeker, self.next_look = True, robot, 0.0

    def due(self) -> bool:
        if not self.is_today():
            self.heard = False
            return False
        if time.monotonic() < self.next_look:
            return False
        if not self.pending():
            self.heard = False
            self.postpone()
            return False
        if self.prepare is not None and not self.prepared:
            self.prepared = True
            self.prepare()
        if self.heard:
            return True
        # While the morning greeting is pending it does the looking; the party goes with it.
        morning_looks = self.morning.pending() and not self.morning.no_camera
        if morning_looks or (self.no_camera and not self._alone_due()):
            self.postpone(30.0)
            return False
        return True

    def postpone(self, seconds: float = 60.0) -> None:
        self.next_look = time.monotonic() + seconds

    def _alone_due(self) -> bool:
        return self.clock().time() >= ALONE_FROM and not self._load().get("alone")

    # ---- the party ------------------------------------------------------------

    def _tell(self, script: Script, first: str, facing: bool = True) -> str:
        robots = {"1": first, "2": "B" if first == "A" else "A"}
        return self.tools["dialogue"](lines=[{"robot": robots[r], "text": t, "mood": m} for r, t, m in script],
                                      look_at_each_other=not facing)

    def _part(self, name: str, fn: Callable[[], Any]) -> bool:
        """Song or dance: if it fails the party goes on. False = the person wants
        the robots for something else."""
        if is_autopilot_thread():
            if person_busy():
                return False
            self.renew()
        try:
            result = fn()
            if isinstance(result, str) and result.startswith("❌"):
                raise RuntimeError(result)
        except Exception as exc:  # noqa: BLE001
            logger.warning("Birthday: %s failed: %s", name, exc)
            voice_log(f"cumpleaños: falló {name} ({type(exc).__name__})")
        return True

    def _show(self, first: str) -> str:
        """Dialogue, song, dance and goodbye. Returns the result of the opening."""
        if is_autopilot_thread():
            self.renew()
        result = self._tell(OPENINGS[self.clock().year % len(OPENINGS)], first)
        if self._bad(result) or "cortado" in result:
            return result
        parts: list[tuple[str, Callable[[], Any]]] = [
            ("la canción", self.sing or (lambda: None)),
            ("el anuncio", lambda: self._tell(TO_DANCE, first)),
            ("el baile", lambda: self.tools["dance"](style=random.choice(DANCES))),
            ("la despedida", lambda: self._tell(CLOSING, first)),
            # Each robot in its own colour; back to normal by itself.
            ("las luces", lambda: self.tools["lights"](effect="aleatorio", robot="both", colour="propio", seconds=30)),
        ]
        for name, fn in parts:
            if not self._part(name, fn):
                break
        return result

    @staticmethod
    def _bad(result: str) -> bool:
        return result.startswith("❌") or "[❌" in result

    def celebrate(self, first: str) -> str:
        """The party, now. Raises nothing."""
        self.heard = False
        self._save(party=True)  # before speaking: never twice, even if this hangs
        try:
            result = self._show(first)
        except Exception as exc:  # noqa: BLE001
            logger.warning("Birthday party failed: %s", exc)
            result = f"❌ {exc}"
        if self._bad(result):
            self._failed("party")
            self.postpone(300.0)
            return "cumpleaños (falló)"
        if "cortado" in result:  # the person asked for something: later
            self._save(party=False)
            self.postpone(300.0)
            return "cumpleaños (cortado, luego otra vez)"
        voice_log("cumpleaños: fiesta hecha")
        return "fiesta de cumpleaños"

    def _alone(self) -> str:
        """Nobody seen all day: congratulate anyway, without the dance."""
        self._save(alone=True)
        result = self._tell(ALONE, "A", facing=False)
        if self._bad(result):
            self._failed("alone")
            return "felicitación sin haberte visto (falló)"
        self._part("la canción", self.sing or (lambda: None))
        return "felicitación sin haberte visto"

    def play(self) -> str:
        """For the autopilot, when due(): the party if the person is there."""
        from .duo_seek import SEEK_DPS, check_opencv
        duo = self.duo
        robot = self.seeker
        if self.heard:
            return self.celebrate(robot)
        self.seeker = "B" if robot == "A" else "A"
        self.looks += 1
        self.postpone(self.morning.seek_s * (3 if self.looks > PATIENT_AFTER else 1))
        if not self.no_camera:
            try:
                check_opencv()
            except RuntimeError as exc:
                self.no_camera = True  # until the server restarts; talking to them still works
                voice_log(f"cumpleaños: {exc}")
        if not self.no_camera:
            try:
                if self.morning.look_for_person(robot):
                    return f"{self.celebrate(robot)} ({duo_name(robot)} te vio)"
            finally:
                with duo.lock:
                    duo.glide(robot, duo.look_x[robot], duo.look_y, SEEK_DPS)
        if self._alone_due():
            self.renew()
            return self._alone()
        return "cumpleaños: no ha visto a nadie"

    # ---- tool -------------------------------------------------------------------

    def describe(self) -> str:
        if self.date is None:
            return "🎂 Cumpleaños: falta STACKCHAN_BIRTHDAY en .env o .env.cumple (por ejemplo «1 de enero»)."
        when = f"{self.date[0]} de {MONTHS[self.date[1] - 1]}"
        if not self.is_today():
            return f"🎂 Cumpleaños: los robots felicitarán el {when}."
        state = self._load()
        return f"🎂 ¡Es hoy, {when}! Fiesta: {'hecha' if state.get('party') else 'pendiente'}."

    def register(self, mcp: Any, safe: Callable[[Callable[[], str]], str]) -> None:
        birthday = self

        @mcp.tool()
        def stackchan_duo_birthday(action: str = "status", robot: str = "A") -> str:
            """Cumpleaños de la persona: ese día los dos robots la felicitan con diálogo, canción,
            baile y luces la primera vez que la ven o la oyen. action: status (cómo está) o ensayo
            (la fiesta completa ahora, tarda unos dos minutos; no gasta la del día; empieza robot, A o B)."""
            act = (action or "status").strip().lower()
            if act == "status":
                return birthday.describe()
            if act != "ensayo":
                return "❌ action: status o ensayo"

            def run() -> str:
                result = birthday._show(birthday.duo.name(robot))
                return result if birthday._bad(result) else "🎂 Ensayo de la fiesta terminado"
            return safe(run)
