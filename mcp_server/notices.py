"""Spoken notice when Claude finishes a task or a thread (asked for on 23-dic).

One robot speaks, never both. Notices close together all come from the same
robot, and they take turns only after a pause: two threads that finished related
work at the same time sounded like one notice on both robots (24-dic). Silent in
the quiet hours and while the robots sleep. The turn and the recent notices are kept in %TEMP%, so
the two stackchan servers on the PC share them and no task text reaches the repo.
"""

import json
import os
import tempfile
import threading
import time
from typing import Any, Callable

STATE_FILE = os.path.join(tempfile.gettempdir(), "stackchan_avisos.json")
REPEAT_S = 600.0     # the same notice again within 10 min is a duplicate
SAME_ROBOT_S = 600.0  # notices closer together than this stay on one robot
CLAIM_S = 30.0       # a server speaking a notice holds the turn this long at most
WAIT_FREE_S = 40.0   # how long to wait for a robot that is talking
MAX_CHARS = 180


def _load(path: str) -> dict[str, Any]:
    try:
        with open(path, "r", encoding="utf-8") as f:
            data = json.load(f)
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def _save(path: str, data: dict[str, Any]) -> None:
    try:
        tmp = f"{path}.{os.getpid()}.tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(data, f, ensure_ascii=False)
        os.replace(tmp, path)
    except OSError:
        pass  # only the turn and the duplicate check are lost


def _clip(text: str, limit: int) -> str:
    text = " ".join(text.split())
    if len(text) <= limit:
        return text
    return text[:limit].rsplit(" ", 1)[0].rstrip(",;:") + "…"


def compose(text: str, project: str = "") -> str:
    body = _clip(text, MAX_CHARS)
    if body[-1:] not in ".!?…":
        body += "."
    where = _clip(project, 40)
    return f"Aviso de {where}. {body}" if where else f"Aviso. {body}"


def _key(text: str) -> str:
    """The notice without case, punctuation or project name, to spot repeats."""
    return " ".join("".join(c if c.isalnum() else " " for c in text.casefold()).split())


class Notices:
    def __init__(self, duo: Any, say: Callable[..., str], in_quiet_hours: Callable[[], bool],
                 names: dict[str, str], path: str = STATE_FILE,
                 clock: Callable[[], float] = time.time, sleep: Callable[[float], None] = time.sleep):
        self.duo = duo
        self.say = say
        self.in_quiet_hours = in_quiet_hours
        self.names = names
        self.path = path
        self.clock = clock
        self.sleep = sleep
        self.lock = threading.Lock()  # two notices at once: one after the other

    def _state(self, robot: str) -> str:
        """free, playing, asleep or off."""
        try:
            st = self.duo.client(robot).playback_status(timeout=self.duo.config.http_probe_timeout)
        except Exception:
            return "off"
        if st.get("sleep_mode"):
            return "asleep"
        if st.get("playing") or int(st.get("audio_queue_depth") or 0) > 0:
            return "playing"
        return "free"

    def notify(self, text: str, project: str = "") -> str:
        if not text.strip():
            return "❌ Falta text: qué se ha terminado"
        if self.in_quiet_hours():
            return "🔕 Horas de silencio: no se ha dicho nada"
        phrase = compose(text, project)
        with self.lock:
            key = _key(text)
            waited = 0.0
            while True:
                # Read again on every turn: the other server may speak meanwhile.
                data = _load(self.path)
                now = self.clock()
                said = data.get("dichos") if isinstance(data.get("dichos"), dict) else {}
                said = {k: t for k, t in said.items()
                        if isinstance(t, (int, float)) and 0 <= now - t < REPEAT_S}
                if key in said:
                    return "🔁 Ese aviso ya se dio hace un momento: no se repite"
                claim = data.get("hablando", 0)
                claimed = isinstance(claim, (int, float)) and 0 <= now - claim < CLAIM_S
                states = {r: self._state(r) for r in ("A", "B")}
                # Neither may be talking, or two voices would overlap.
                if not claimed and "playing" not in states.values():
                    break
                if waited >= WAIT_FREE_S:
                    return "⏳ Los robots siguen sonando: no se ha dicho nada"
                self.sleep(1.0)
                waited += 1.0

            last = data.get("ultimo")
            first = "B" if last == "A" else "A"
            if last in states and said and now - max(said.values()) < SAME_ROBOT_S:
                first = last
            robot = next((r for r in (first, "B" if first == "A" else "A") if states[r] == "free"), None)
            if robot is None:
                return "😴 Los robots están dormidos o apagados: no se ha dicho nada"
            # Written down BEFORE speaking, and only one try: after an error the
            # robot may have spoken anyway, and the other one would repeat it.
            said[key] = now
            _save(self.path, {"ultimo": robot, "dichos": said, "hablando": now})
            try:
                result = self.say(robot, phrase, mood="contento")
            finally:
                _save(self.path, {"ultimo": robot, "dichos": said, "hablando": 0})
            if "❌" in result:
                return f"⚠️ {self.names[robot]} puede no haberlo dicho; no lo repitas. {result}"
            return f"📣 {self.names[robot]} ha avisado: {phrase}"


def register_notices(mcp: Any, notices: Notices, safe: Callable[[Callable[[], str]], str]) -> None:
    @mcp.tool()
    def stackchan_duo_notify(text: str, project: str = "") -> str:
        """Avisa de viva voz de que Claude ha terminado una tarea o un hilo. Habla UN solo
        robot. Úsala UNA vez, al acabar un trabajo que la persona encargó,
        de cualquier proyecto; no en respuestas cortas ni en pasos intermedios.
        Si varios hilos trabajan en lo mismo, avisa solo el que hizo el trabajo.
        text: una frase corta y natural en castellano con lo terminado ("Ya está lista el acta de
        la reunión"). Se oye en la habitación: sin datos privados, claves ni rutas.
        project: nombre corto del proyecto (opcional). Calla de 23 a 8 y si duermen."""
        return safe(lambda: notices.notify(text, project))
