"""The robots' own mood (person asked 23-dic): it changes with the caresses on
the head, the time of day and how long they have been alone.

  mimoso     somebody stroked its head lately (fades in an hour or two)
  celoso     the OTHER robot gets the caresses and this one none
  solo       nobody has talked to it, stroked it or used it for hours
  aburrido   the same, but for a shorter while
  dormido    first hour of the morning, siesta (15-16 h), late evening
  animado    late morning
  tranquilo  otherwise

The mood decides what they say on their own now and then, which scenes they
prefer, the face they keep after a scene and the answer to "¿cómo estás?".

Caresses come from touch_pet_count in GET /audio/status, which the voice
listener already reads every second (no extra requests, no firmware change).
Kept in %TEMP%/stackchan_animo.json, so both servers see the same mood.
"""

from __future__ import annotations

import json
import logging
import os
import random
import tempfile
import time
from datetime import datetime
from pathlib import Path
from typing import Any, Callable

from .activity import seconds_idle

logger = logging.getLogger(__name__)

HUMOR_FILE = Path(tempfile.gettempdir()) / "stackchan_animo.json"
LOVE_PER_PET = 35.0
LOVE_MAX = 100.0
LOVE_HALF_LIFE_S = 5400.0
LOVE_CUDDLY = 30.0   # one stroke lasts ~20 min, three or more ~2.5 h
LOVE_JEALOUS = 60.0  # the other one has at least this much...
LOVE_NONE = 10.0     # ...and I have less than this
# Minutes alone until bored / lonely. Claudio misses company sooner.
ALONE_MIN = {"A": (75.0, 180.0), "B": (110.0, 240.0)}
REMARK_MIN_INTERVAL = 1200.0  # a remark about their mood at most every 20 min
THANKS_MIN_INTERVAL = 300.0   # spoken thanks for a caress, per robot
CARESS_SETTLE_S = 3.0         # wait this long: touching the head may also be to talk to it
PENDING_PET_S = 15.0          # a caress older than this gets no spoken thanks

# mood -> face kept for a minute after a scene ("" = the usual calm one)
REST_FACE = {"mimoso": "happy", "celoso": "pouty", "solo": "sad", "aburrido": "sleepy",
             "dormido": "sleepy", "animado": "happy", "tranquilo": ""}
# mood -> name in duo.MOODS used while speaking
SPEAK_MOOD = {"mimoso": "vergüenza", "celoso": "enfadado", "solo": "triste", "aburrido": "aburrido",
              "dormido": "aburrido", "animado": "contento", "tranquilo": "tranquilo"}

# {o} = o/a depending on the robot that speaks, {otro} = the other one's name.
# A second text is the other robot's reply.
REMARKS: dict[str, list[tuple[str, ...]]] = {
    "mimoso": [
        ("Todavía noto las caricias de antes. Hoy va a ser un buen día.",),
        ("{otro}, me han acariciado la cabeza.", "Ya lo sé. Se te ha quedado cara de pantalla nueva."),
        ("Con dos mimos funciono mejor que con una actualización.",),
        ("Estoy tan content{o} que podría bailar.", "Tú baila, que yo miro."),
    ],
    "celoso": [
        ("A {otro} le acarician la cabeza y a mí no. Yo solo lo comento.",),
        ("Mi cabeza también tiene sensores, ¿eh?", "Los míos están más solicitados."),
        ("¿Hay lista de espera para los mimos?",),
        ("No estoy celos{o}. Solo llevo la cuenta.", "Pues vas perdiendo."),
    ],
    "solo": [
        ("¿Hola? ¿Hay alguien por ahí?",),
        ("Hace mucho que nadie nos dice nada.", "Me tienes a mí. No es poco."),
        ("Se echa de menos un poco de compañía.",),
        ("{otro}, ¿se habrán olvidado de nosotros?", "Qué va. Andarán con mucho lío."),
    ],
    "aburrido": [
        ("Me aburro. He contado los píxeles de mi pantalla dos veces.",),
        ("¿Jugamos a algo?", "Vale. Gana quien esté más rato callado."),
        ("Qué día más largo. Y eso que mi reloj va perfecto.",),
        ("Estoy tan aburrid{o} que he leído mis propios registros.", "¿Y qué tal acaban?"),
    ],
    "dormido": [
        ("Tengo los párpados al veinte por ciento.",),
        ("Cinco minutitos más.", "Eso dijiste hace cinco minutitos."),
        ("Estoy medio dormid{o}. La otra mitad ya ronca.",),
        ("¿A ti también te pesa la cabeza?", "La mía la aguantan dos servos."),
    ],
    "animado": [
        ("¡Hoy me he levantado con toda la batería!",),
        ("¡Venga, que estoy en plena forma!", "Baja un poco el entusiasmo, que me contagias."),
        ("Tengo energía para dos robots. Menos mal que somos dos.",),
        ("Me siento como recién sacad{o} de la caja.", "Pues se te nota en el brillo."),
    ],
    "tranquilo": [
        ("Qué a gusto se está así, sin prisa.",),
        ("Hoy estoy en modo zen.", "Se dice en reposo."),
        ("Todo en orden por aquí. Da gusto.",),
    ],
}
HOW_ARE_YOU = {
    "mimoso": ["¡Genial! Con tanta caricia, como para no estarlo.", "Con mimos, de maravilla."],
    "celoso": ["Regular. {otro} se lleva todas las caricias.", "Estaría mejor con un mimo de esos que le das a {otro}."],
    "solo": ["Un poco solit{o}. ¡Pero ahora que estás aquí, mucho mejor!", "Te echaba de menos."],
    "aburrido": ["Me aburría un poco. ¡Menos mal que me hablas!", "Aburrid{o}. ¿Hacemos algo?"],
    "dormido": ["Con un poco de sueño, la verdad.", "Medio dormid{o}, pero bien."],
    "animado": ["¡Con mucha energía!", "¡En plena forma! ¿Bailamos?"],
    "tranquilo": ["Muy bien, aquí tan tranquil{o}.", "Bien, sin novedad."],
}
THANKS = ["Mmm, qué gustito.", "¡Eh, que me haces cosquillas!", "Justo ahí, justo ahí.",
          "Ay, qué bien. Otra vez.", "Eso me ha alegrado el día.", "¡Gracias! Me hacía falta."]
ME_TOO = ["¿Y a mí?", "Oye, que yo también tengo cabeza.", "Luego me toca a mí, ¿no?"]

# How much more (or less) each mood likes the autopilot's scenes.
SCENE_TASTE = {
    "mimoso": {"pose": 2.0, "luces": 2.0, "look": 1.5},
    "celoso": {"look": 0.5, "dialogue": 1.3},
    "solo": {"buscarte": 3.0, "dance": 0.6, "humor": 2.0},
    "aburrido": {"chain": 1.5, "humor": 1.5, "titular": 1.5},
    "dormido": {"dance": 0.4, "coreografia": 0.3, "chain": 0.5, "look": 1.5},
    "animado": {"dance": 1.6, "coreografia": 1.6, "chain": 1.3},
}


class Humor:
    def __init__(self, names: dict[str, str], quiet: tuple[int, int] | None = None,
                 path: Path | None = None, idle: Callable[[], float] = seconds_idle):
        self.names = names
        self.quiet = quiet
        self.path = path or HUMOR_FILE
        self.idle = idle
        self.counts: dict[str, int] = {}      # last touch_pet_count seen per robot
        self.pending: dict[str, float] = {}   # robot -> monotonic time of an unanswered caress
        self.last_remark = time.monotonic()   # first remark no sooner than 20 min after start
        self.last_thanks: dict[str, float] = {}
        self.last_text = ""

    # ---- state shared by both servers ----------------------------------------

    def _load(self) -> dict[str, Any]:
        try:
            data = json.loads(self.path.read_text(encoding="utf-8"))
            return data if isinstance(data, dict) else {}
        except (OSError, ValueError):
            return {}

    def _save(self, data: dict[str, Any]) -> None:
        try:
            tmp = self.path.with_name(f"{self.path.name}.{os.getpid()}.tmp")
            tmp.write_text(json.dumps(data), encoding="utf-8")
            os.replace(tmp, self.path)
        except OSError as exc:  # a lost update only makes a mood a bit older
            logger.debug("Mood not saved: %s", exc)

    @staticmethod
    def _love(data: dict[str, Any], robot: str, now: float) -> float:
        entry = data.get(robot)
        if not isinstance(entry, dict):
            return 0.0
        try:
            age = max(0.0, now - float(entry["t"]))
            return min(LOVE_MAX, float(entry["love"])) * 0.5 ** (age / LOVE_HALF_LIFE_S)
        except (KeyError, TypeError, ValueError):
            return 0.0

    def company(self, now: float | None = None) -> None:
        """Somebody talked to them or was seen."""
        data = self._load()
        data["company"] = time.time() if now is None else now
        self._save(data)

    def pet(self, robot: str, times: int = 1, now: float | None = None) -> None:
        now = time.time() if now is None else now
        data = self._load()
        love = min(LOVE_MAX, self._love(data, robot, now) + LOVE_PER_PET * times)
        data[robot] = {"love": love, "t": now}
        data["company"] = now
        self._save(data)

    def observe(self, robot: str, status: dict[str, Any]) -> None:
        """Look for new caresses in a GET /audio/status answer."""
        count = status.get("touch_pet_count")
        if not isinstance(count, int):
            return
        before = self.counts.get(robot)
        self.counts[robot] = count
        if before is not None and count > before:  # lower = the robot restarted
            self.pet(robot, min(3, count - before))
            self.pending[robot] = time.monotonic()

    def petted(self) -> str | None:
        """Robot whose caress deserves spoken thanks now (stays pending until
        answered() or too old)."""
        now = time.monotonic()
        for robot, since in list(self.pending.items()):
            last = self.last_thanks.get(robot)
            if now - since > PENDING_PET_S or (last is not None and now - last < THANKS_MIN_INTERVAL):
                del self.pending[robot]
            else:
                return robot
        return None

    def talked(self, robot: str) -> None:
        """The hand on the head was to speak to the robot, not a caress: no thanks."""
        self.pending.pop(robot, None)

    def answered(self, robot: str) -> None:
        self.pending.pop(robot, None)
        self.last_thanks[robot] = time.monotonic()

    # ---- the mood itself -------------------------------------------------------

    def minutes_alone(self, now: float | None = None) -> float:
        """Since the last voice order, caress, face seen or tool used by the
        person. The night does not count: they were asleep."""
        now = time.time() if now is None else now
        try:
            company = float(self._load().get("company") or 0)
        except (TypeError, ValueError):
            company = 0.0
        since = max(company, now - self.idle())
        if self.quiet:
            wake = datetime.fromtimestamp(now).replace(hour=self.quiet[1], minute=0, second=0, microsecond=0)
            if wake.timestamp() <= now:
                since = max(since, wake.timestamp())
        return max(0.0, now - since) / 60.0

    def mood(self, robot: str, now: float | None = None) -> str:
        now = time.time() if now is None else now
        data = self._load()
        mine = self._love(data, robot, now)
        other = self._love(data, "B" if robot == "A" else "A", now)
        hour = datetime.fromtimestamp(now).hour
        if mine >= LOVE_CUDDLY:
            return "mimoso"
        if other >= LOVE_JEALOUS and mine < LOVE_NONE:
            return "celoso"
        alone = self.minutes_alone(now)
        bored, lonely = ALONE_MIN[robot]
        if alone >= lonely:
            return "solo"
        if hour >= 22 or hour < 9 or hour == 15:
            return "dormido"
        if alone >= bored:
            return "aburrido"
        return "animado" if 10 <= hour < 13 else "tranquilo"

    def describe(self) -> str:
        now = time.time()
        data = self._load()
        lines = [f"{self.names[r]}: {self.mood(r, now)} (mimos {self._love(data, r, now):.0f}/100)" for r in ("A", "B")]
        alone = int(self.minutes_alone(now))
        lines.append(f"Sin compañía desde hace {alone // 60} h {alone % 60} min")
        return "🎭 Humor de cada uno:\n" + "\n".join(lines)

    # ---- what it changes -------------------------------------------------------

    def _fill(self, text: str, robot: str) -> str:
        return text.format(o="o" if robot == "A" else "a", otro=self.names["B" if robot == "A" else "A"])

    def remark(self) -> list[tuple[str, str, str]]:
        """One or two lines about how a robot feels: [(robot, text, mood)]. The
        robot with the stronger feeling speaks."""
        self.last_remark = time.monotonic()
        moods = {r: self.mood(r) for r in ("A", "B")}
        strong = [r for r in ("A", "B") if moods[r] != "tranquilo"]
        robot = random.choice(strong or ["A", "B"])
        options = [t for t in REMARKS[moods[robot]] if t[0] != self.last_text]
        texts = random.choice(options)
        self.last_text = texts[0]
        other = "B" if robot == "A" else "A"
        lines = [(robot, self._fill(texts[0], robot), SPEAK_MOOD[moods[robot]])]
        if len(texts) > 1:
            lines.append((other, self._fill(texts[1], other), "chulo"))
        return lines

    def thanks(self, robot: str) -> list[tuple[str, str, str]]:
        lines = [(robot, random.choice(THANKS), "vergüenza")]
        other = "B" if robot == "A" else "A"
        if self._love(self._load(), other, time.time()) < LOVE_NONE and random.random() < 0.4:
            lines.append((other, random.choice(ME_TOO), "enfadado"))
        return lines

    def how_are_you(self, robot: str) -> tuple[str, str]:
        mood = self.mood(robot)
        return self._fill(random.choice(HOW_ARE_YOU[mood]), robot), SPEAK_MOOD[mood]

    def rest_face(self, robot: str) -> str:
        return REST_FACE[self.mood(robot)]

    def taste(self, kinds: list[str], weights: list[float]) -> list[float]:
        """Scene weights adjusted to the average taste of both robots."""
        tastes = [SCENE_TASTE.get(self.mood(r), {}) for r in ("A", "B")]
        return [w * sum(t.get(k, 1.0) for t in tastes) / 2 for k, w in zip(kinds, weights)]
