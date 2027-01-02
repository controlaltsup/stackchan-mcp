"""Written choreographies for the two robots, with lights and beeps (person asked 2-ene).

  reloj      two pendulums, tic and tac, faster and faster; cuckoo and alarm
  pajaros    one sings and the other answers, then they fly together
  marcianos  one talks in beeps, the other answers higher, with spaceship lights
  cohete     countdown, lift-off, an orbit and a soft landing

They move by the same rules as the random dances (dances.py): never over
PEAK_DPS, with a soft start and stop. Every scene starts and ends at CENTRE.

Beeps (the person's rule): none in working hours and none from 23 to 8. Then
any dance, old or new, is danced with lights only (Duo.play_fx asks here).
"""

from __future__ import annotations

import math
from collections.abc import Callable
from dataclasses import dataclass
from datetime import datetime

from .dances import FIGURES, MIN_LINE_S, MODES, PEAK_DPS, CENTRE, Path, Point, _smooth
from .weather_offer import in_work_hours

# The real robots take about 0.2 s per command, and with such long steps a head
# goes some 20 % faster than its path at times. Smaller paths leave room for it.
SIZE = 0.85

Notes = tuple[tuple[float, float], ...]  # (Hz, seconds); 0 Hz = silence


def beeps_allowed(now: datetime | None = None) -> bool:
    now = now or datetime.now()
    return 8 <= now.hour < 23 and not in_work_hours(now)


@dataclass(frozen=True)
class Cue:
    """Something a robot does while its head moves, `at` seconds into the scene."""
    at: float
    robot: str          # "A" or "B"
    notes: Notes = ()
    light: str = ""     # colour, or effect and colour: "green", "wave green", "rainbow"
    low: bool = False   # the colour very dim
    face: str = ""


@dataclass(frozen=True)
class Scene:
    a: Path
    b: Path
    cues: tuple[Cue, ...]

    @property
    def seconds(self) -> float:
        return max(self.a.seconds, self.b.seconds)

    def targets(self, t: float) -> dict[str, Point]:
        return {robot: (CENTRE[0] + SIZE * dx, CENTRE[1] + SIZE * dy)
                for robot, (dx, dy) in (("A", self.a.at(t)), ("B", self.b.at(t)))}

    def timeline(self, perform: Callable[[Cue], None]) -> list[tuple[float, Callable[[str], None]]]:
        """(second, what each robot does then), in order, for DancePlayer."""
        def at(moment: float) -> Callable[[str], None]:
            def run(robot: str) -> None:
                for cue in self.cues:
                    if cue.at == moment and cue.robot == robot:
                        perform(cue)
            return run
        return [(moment, at(moment)) for moment in sorted({cue.at for cue in self.cues})]


def route(*stops: tuple[float, float, float]) -> Path:
    """Goes to each (x, y) in the given seconds, or slower if that were too fast.
    The same point twice = stay there. It starts at (0, 0) and has to end there."""
    parts, here = [], (0.0, 0.0)
    for x, y, seconds in stops:
        dist = math.dist(here, (x, y))
        parts.append((here, (x, y), max(seconds, MIN_LINE_S, 1.5 * dist / PEAK_DPS) if dist else seconds))
        here = (x, y)
    assert here == (0.0, 0.0)

    def at(t: float) -> Point:
        for a, b, length in parts:
            if t < length:
                e = _smooth(max(0.0, t) / length)
                return a[0] + (b[0] - a[0]) * e, a[1] + (b[1] - a[1]) * e
            t -= length
        return 0.0, 0.0
    return Path(sum(p[2] for p in parts), at)


def partner(path: Path, mode: str) -> Path:
    """The same path for the other robot: igual, espejo or inverso."""
    sx, sy = MODES[mode]
    return Path(path.seconds, lambda t: (path.at(t)[0] * sx, path.at(t)[1] * sy))


def _stay(seconds: float) -> Path:
    return route((0, 0, seconds))


def _slide(start: float, end: float, seconds: float) -> Notes:
    """A whistle that goes up or down."""
    n = max(2, round(seconds / 0.05))
    return tuple((start * (end / start) ** (i / (n - 1)), seconds / n) for i in range(n))


def _both(at: float, notes: Notes = (), light: str = "", face: str = "") -> tuple[Cue, Cue]:
    return Cue(at, "A", notes, light, face=face), Cue(at, "B", notes, light, face=face)


# ---- reloj -------------------------------------------------------------------

def _pendulum(swings: int, width: float, beat: float) -> Scene:
    path = route(*((-width if i % 2 == 0 else width, 0, beat) for i in range(swings)), (0, 0, beat))
    cues = []
    for i in range(swings):  # one sounds at each end of the swing, and lights up
        robot, other = ("A", "B") if i % 2 == 0 else ("B", "A")
        cues += [Cue((i + 1) * beat, robot, ((1500 if robot == "A" else 1000, 0.05),), "orange"),
                 Cue((i + 1) * beat, other, light="orange", low=True)]
    return Scene(path, partner(path, "espejo"), (*_both(0, light="orange", face="thinking"), *cues))


def _reloj() -> list[Scene]:
    bow = route((0, -14, 0.7), (0, 0, 0.7), (0, -14, 0.7), (0, 0, 0.7))
    cuckoo: Notes = ((784, 0.18), (0, 0.06), (622, 0.36))

    def bird(robot: str) -> tuple[Cue, ...]:
        other = "B" if robot == "A" else "A"
        return (Cue(0, robot, cuckoo, "green", face="happy"), Cue(0, other, light="green", low=True),
                Cue(1.4, robot, cuckoo))

    shake = route(*((-6 if i % 2 == 0 else 6, 0, 0.5) for i in range(7)), (0, 0, 0.5))
    ring: Notes = ((1568, 0.06), (1319, 0.06)) * 6
    return [_pendulum(8, 11, 1.0), _pendulum(10, 6.5, 0.6),
            Scene(bow, _stay(bow.seconds), bird("A")), Scene(_stay(bow.seconds), bow, bird("B")),
            Scene(shake, partner(shake, "espejo"),
                  (*_both(0, light="rainbow", face="happy"), Cue(0.2, "A", ring), Cue(1.2, "B", ring),
                   Cue(2.2, "A", ring), Cue(3.2, "B", ring)))]


# ---- pajaros -----------------------------------------------------------------

def _pajaros() -> list[Scene]:
    chirps: tuple[Notes, ...] = (
        ((2093, 0.06), (0, 0.03), (2349, 0.06), (0, 0.03), (2637, 0.12)),
        ((2637, 0.05), (2349, 0.05)) * 4,
        ((1760, 0.08), (0, 0.04), *_slide(1760, 2800, 0.3)),
    )
    singer = route((8, 8, 0.7), (-8, 12, 0.8), (6, 4, 0.8), (0, 0, 0.7))
    listener = route((0, 6, 1.0), (0, 6, 1.0), (0, 0, 1.0))

    def song(robot: str) -> Scene:
        other = "B" if robot == "A" else "A"
        cues = (Cue(0, robot, chirps[0], "green", face="happy"), Cue(0, other, light="yellow", low=True, face="shy"),
                Cue(1.5, robot, chirps[1]))
        return Scene(singer if robot == "A" else listener, listener if robot == "A" else singer, cues)

    hop = route((7, 6, 0.8), (-7, 6, 0.8), (7, 6, 0.8), (-7, 6, 0.8), (0, 0, 0.8))
    talk = [cue for i in range(4) for cue in (
        Cue(i * 1.0, "A" if i % 2 == 0 else "B", chirps[i % 2], "yellow" if i % 2 else "green"),
        Cue(i * 1.0, "B" if i % 2 == 0 else "A", light="yellow" if i % 2 else "green", low=True))]
    flight = FIGURES["ocho"]
    turns = [Cue(0.4 + i * 1.6, "A" if i % 2 == 0 else "B", chirps[2 if i % 2 == 0 else 0]) for i in range(4)]
    bow = FIGURES["reverencia"]
    return [song("A"), song("B"), Scene(hop, partner(hop, "inverso"), tuple(talk)),
            Scene(flight, partner(flight, "espejo"),
                  (Cue(0, "A", light="wave green", face="happy"), Cue(0, "B", light="wave yellow", face="happy"), *turns)),
            Scene(bow, bow, _both(0, chirps[1], "green"))]


# ---- marcianos ---------------------------------------------------------------

def _marcianos() -> list[Scene]:
    ufo: Notes = (*_slide(500, 900, 0.5), *_slide(900, 500, 0.5))
    words: Notes = ((440, 0.16), (0, 0.04), (554, 0.16), (0, 0.04), (415, 0.16), (0, 0.04), (622, 0.16), (0, 0.04), (330, 0.4))
    answer: Notes = tuple((f * 2, s) for f, s in reversed(words))
    saucer, snake, nod = FIGURES["circulo"], FIGURES["serpiente"], FIGURES["cabeceo"]
    speak = route((9, 6, 0.7), (-9, 6, 0.9), (0, 0, 0.7))

    def line(robot: str, text: Notes) -> Scene:
        other = "B" if robot == "A" else "A"
        quiet = _stay(speak.seconds)
        return Scene(speak if robot == "A" else quiet, quiet if robot == "A" else speak,
                     (Cue(0, robot, text, "green" if robot == "A" else "purple", face="smug"),
                      Cue(0, other, light="purple" if robot == "A" else "green", low=True, face="thinking")))

    return [Scene(saucer, partner(saucer, "inverso"),
                  (Cue(0, "A", ufo, "breathe green", face="thinking"), Cue(0, "B", light="breathe purple", face="thinking"),
                   Cue(2.0, "B", ufo))),
            line("A", words), line("B", answer), line("A", answer), line("B", words),
            Scene(snake, partner(snake, "inverso"),
                  (Cue(0, "A", light="wave green", face="happy"), Cue(0, "B", light="wave purple", face="happy"),
                   *(Cue(0.5 + i * 1.7, "A" if i % 2 == 0 else "B", ufo) for i in range(4)))),
            Scene(nod, nod, _both(0, _slide(900, 300, 0.7), "random"))]


# ---- cohete ------------------------------------------------------------------

def _cohete() -> list[Scene]:
    path = route(*((0, -4 * (i + 1), 1.0) for i in range(5)),               # countdown, sinking
                 (0, 30, 2.4),                                             # lift-off
                 (-15, 26, 1.6), (0, 22, 1.6), (15, 26, 1.6), (0, 30, 1.6),  # one orbit
                 (0, 0, 2.4), (0, -6, 0.5), (0, 0, 0.6))                   # landing
    cues: list[Cue] = []
    for i, colour in enumerate(("red", "red", "orange", "orange", "yellow")):
        beeper = "A" if i % 2 == 0 else "B"
        cues += [Cue(i * 1.0, r, ((880, 0.12),) if r == beeper else (), colour, face="thinking" if i == 0 else "")
                 for r in ("A", "B")]
    cues += _both(5.0, _slide(250, 1600, 1.6), "wave orange", "smug")
    cues += _both(7.4, light="breathe blue", face="happy")
    pip: Notes = ((1760, 0.05), (0, 0.2), (1760, 0.05))
    cues += [Cue(7.8 + i * 1.6, "A" if i % 2 == 0 else "B", pip) for i in range(4)]
    cues += _both(13.8, _slide(1000, 250, 1.6), "wave blue")
    cues += _both(16.2, ((180, 0.15),), "green")
    return [Scene(path, partner(path, "espejo"), tuple(cues))]


SHOWS: dict[str, list[Scene]] = {
    "reloj": _reloj(), "pajaros": _pajaros(), "marcianos": _marcianos(), "cohete": _cohete(),
}

# Name -> one-line description, for CHOREOGRAPHIES in duo.py.
SHOW_TEXTS = {
    "reloj": "reloj: dos péndulos en espejo con su tic-tac, cada vez más rápido, el cuco y el despertador",
    "pajaros": "pájaros: uno canta y el otro le contesta, charlan deprisa y acaban volando juntos",
    "marcianos": "marcianos: se hablan con pitidos, pregunta y respuesta, con luces de platillo volante",
    "cohete": "cohete: cuenta atrás, despegue, una vuelta en órbita y aterrizaje suave",
}
