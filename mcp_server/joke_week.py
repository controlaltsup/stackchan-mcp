"""Are this week's jokes on this PC? (person asked 24-dic)

Every time the server starts it checks that dialogos_semana.json belongs to the
current week, and notes the result in voz.log. This program cannot write jokes
itself: Claude does it every Monday morning. If they are still missing, one
robot says so, at most once a week, and the check is repeated every hour.

It also keeps which ones the robots have told (2-ene, "revisa que estén contando
los nuevos"): each one is noted in voz.log and counted in the same check.
"""

from __future__ import annotations

import json
import os
import tempfile
import threading
from datetime import datetime, timedelta
from pathlib import Path
from typing import Any, Callable

Scene = list[tuple[str, str, str]]

JOKES_FILE = Path(__file__).resolve().parent.parent / "dialogos_semana.json"
STATE_FILE = Path(tempfile.gettempdir()) / "stackchan_bromas.json"
TOLD_FILE = Path(tempfile.gettempdir()) / "stackchan_bromas_contadas.json"
SILENT_S = 2 * 3600.0  # this long running without telling any: worth a warning
READY_HOUR = 12        # on Monday the new ones may arrive until noon
FIRST_CHECK_S = 60.0   # after the start, once the robots answer
RECHECK_S = 3600.0
ASK = "Las bromas de esta semana todavía no han llegado. Pídele a Claude que las renueve."


def expected_week(now: datetime) -> str:
    """Monday whose jokes should be here by now, as YYYY-MM-DD."""
    monday = now - timedelta(days=now.weekday())
    if now.weekday() == 0 and now.hour < READY_HOUR:
        monday -= timedelta(days=7)
    return monday.strftime("%Y-%m-%d")


def week_on_disk(path: Path = JOKES_FILE) -> str:
    """The "semana" of the file, or "" if it is missing, broken or has no jokes."""
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return ""
    if not isinstance(data, dict) or not data.get("dialogos"):
        return ""
    return str(data.get("semana") or "")


def up_to_date(now: datetime, path: Path = JOKES_FILE) -> bool:
    return week_on_disk(path) >= expected_week(now)


class WeekJokes:
    """The jokes of the week and which ones have been told. Kept in %TEMP%, so
    both servers and the next start know it."""

    def __init__(self, load: Callable[[], list[Scene]], log: Callable[[str], None],
                 path: Path = JOKES_FILE, told_path: Path = TOLD_FILE,
                 now: Callable[[], datetime] = datetime.now):
        self.load = load
        self.log = log
        self.path = path
        self.told_path = told_path
        self.now = now

    @staticmethod
    def _key(scene: Scene) -> str:
        return " / ".join(line[1] for line in scene)

    def _told(self) -> dict[str, Any]:
        """{"semana", "contadas", "ultima"}, empty if it belongs to another week."""
        week = week_on_disk(self.path)
        try:
            data = json.loads(self.told_path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            data = None
        if (not isinstance(data, dict) or data.get("semana") != week
                or not isinstance(data.get("contadas"), list)):
            return {"semana": week, "contadas": [], "ultima": ""}
        return data

    def pending(self) -> list[Scene]:
        told = set(self._told()["contadas"])
        return [scene for scene in self.load() if self._key(scene) not in told]

    def counts(self) -> tuple[int, int, str]:
        """(told, total, when the last one was told)."""
        told = self._told()
        keys = {self._key(scene) for scene in self.load()}
        return len(keys & set(told["contadas"])), len(keys), str(told.get("ultima") or "")

    def played(self, scene: Scene, result: Any) -> None:
        """Note it if it was one of the week and was told to the end."""
        text = str(result)
        if "❌" in text or "cortado" in text.split("\n")[-1]:
            return
        key = self._key(scene)
        if key not in {self._key(s) for s in self.load()}:
            self.log(f"broma fija contada: «{scene[0][1]}»")
            return
        data = self._told()
        if key not in data["contadas"]:
            data["contadas"].append(key)
        data["ultima"] = self.now().strftime("%Y-%m-%d %H:%M")
        try:
            tmp = self.told_path.with_name(f"{self.told_path.name}.{os.getpid()}.tmp")
            tmp.write_text(json.dumps(data, ensure_ascii=False), encoding="utf-8")
            os.replace(tmp, self.told_path)
        except OSError as exc:
            self.log(f"bromas de la semana: no se pudo apuntar la contada ({exc})")
            return
        told, total, _ = self.counts()
        self.log(f"broma de la semana contada ({told} de {total}): «{scene[0][1]}»")


class JokeCheck:
    def __init__(self, notify: Callable[[str], str], active: Callable[[], bool], log: Callable[[str], None],
                 path: Path = JOKES_FILE, state: Path = STATE_FILE,
                 now: Callable[[], datetime] = datetime.now, week: WeekJokes | None = None):
        self.week = week
        self.started = now()
        self.notify = notify
        self.active = active  # only the server that runs the autopilot speaks
        self.log = log
        self.path = path
        self.state = state
        self.now = now
        self.last_logged = ""

    def _told(self) -> str:
        try:
            return str(json.loads(self.state.read_text(encoding="utf-8")).get("avisada") or "")
        except (OSError, ValueError, AttributeError):
            return ""

    def describe(self) -> str:
        week = week_on_disk(self.path) or "ninguna"
        if up_to_date(self.now(), self.path):
            return f"😄 Bromas de la semana al día (semana del {week}).{self._being_told()}"
        return f"⚠️ Bromas de la semana sin renovar: están las de {week}, tocan las del {expected_week(self.now())}."

    def _being_told(self) -> str:
        if self.week is None:
            return ""
        told, total, last = self.week.counts()
        text = f" Contadas {told} de {total}" + (f", la última el {last}." if last else ".")
        since = (self.now() - self.started).total_seconds()
        if told < total and since > SILENT_S and last < self.started.strftime("%Y-%m-%d %H:%M"):
            text += " ⚠️ Ninguna nueva desde que arrancó el programa."
        return text

    def check(self) -> bool:
        """True if they are up to date. Otherwise a robot says so, once a week."""
        text = self.describe()
        if text != self.last_logged:
            self.log(text)
            self.last_logged = text
        now = self.now()
        if up_to_date(now, self.path):
            return True
        week = expected_week(now)
        if self.active() and self._told() != week and "📣" in self.notify(ASK):
            try:
                self.state.write_text(json.dumps({"avisada": week}), encoding="utf-8")
            except OSError:
                pass  # it may be said again after the next start
        return False

    def start(self) -> None:
        threading.Thread(target=self._loop, name="joke-week", daemon=True).start()

    def _loop(self) -> None:
        pause = threading.Event()
        pause.wait(FIRST_CHECK_S)
        while True:  # goes on for ever: the PC may stay on into the next week
            try:
                self.check()
            except Exception as exc:
                self.log(f"bromas de la semana: no se pudo comprobar ({exc})")
            pause.wait(RECHECK_S)
