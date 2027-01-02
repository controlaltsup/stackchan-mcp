"""Random dances for the two robots: figures picked at random, danced in time.

Each dance is a list of figures (sway, circle, eight...). In every figure the
two heads start and stop together, and Leti either does exactly what David
does or the inverse movement:

  igual     both heads do the same
  espejo    left and right swapped
  inverso   left/right and up/down swapped

Servo safety (the person's rule: the heads never turn fast): the duration of a
figure comes from its path, so no head goes over PEAK_DPS, and DancePlayer
never sends a step longer than MAX_STEP_DEG. A slow network makes the dance
slower, never faster.
"""

from __future__ import annotations

import json
import logging
import math
import os
import random
import sys
import tempfile
import threading
import time
from contextlib import contextmanager
from dataclasses import dataclass
from typing import Any, Callable, Iterable

logger = logging.getLogger(__name__)

Point = tuple[float, float]

CENTRE: Point = (0.0, 40.0)  # figures move around here: pitch stays within 10-80
PEAK_DPS = 36.0              # brisk but smooth; Duo.glide peaks at 30 deg/s
TICK_S = 0.1
MAX_LAG_S = 0.105            # a late tick advances the dance this much at most
MAX_STEP_DEG = 4.0           # 40 deg/s, also while catching up
MIN_LINE_S = 0.5             # short stretches keep a soft start and stop
STEP_SPEED = 40              # firmware speed of each small step (as Duo.glide)
SHOW_LAG_S = 0.6             # written choreographies: the beeps do not wait for a late head,
SHOW_DPS = 30.0              # so there a longer wait allows a longer step, never a faster one,
SHOW_STEP_S = 0.25           # up to the step of this wait; the head catches up little by little
MAX_MISSES = 5               # failed steps in a row before giving up
SLOW_MISS_S = 1.0            # a failed step this slow also keeps the partner waiting: one is enough
REJOIN_S = 3.0               # how often a robot that dropped out of the dance is looked for

MODES: dict[str, Point] = {"igual": (1, 1), "espejo": (-1, 1), "inverso": (-1, -1)}

# Style -> (modes it uses, description shown by the tool).
RANDOM_DANCES: dict[str, tuple[tuple[str, ...], str]] = {
    "aleatorio": (("igual", "espejo", "inverso"), "mezcla figuras a la vez y al revés"),
    "gemelos": (("igual",), "los dos hacen siempre lo mismo a la vez"),
    "reflejo": (("espejo",), "uno va a la izquierda cuando el otro va a la derecha"),
    "contrarios": (("inverso",), "movimiento inverso completo: izquierda/derecha y arriba/abajo"),
}

# Styles danced a bit faster than the rest (asked by the owner, 24-dic).
STYLE_TEMPO = {"reflejo": 1.05}


def _smooth(u: float) -> float:
    return u * u * (3 - 2 * u)


@dataclass(frozen=True)
class Path:
    """A head path as offsets from CENTRE; starts and ends at (0, 0)."""
    seconds: float
    at: Callable[[float], Point]


def _line(*points: Point) -> Path:
    """Straight stretches with a soft start and stop on each one."""
    stops: list[Point] = [(0.0, 0.0), *points, (0.0, 0.0)]
    parts = [(a, b, max(MIN_LINE_S, 1.5 * math.dist(a, b) / PEAK_DPS)) for a, b in zip(stops, stops[1:])]

    def at(t: float) -> Point:
        for a, b, length in parts:
            if t < length:
                e = _smooth(max(0.0, t) / length)
                return a[0] + (b[0] - a[0]) * e, a[1] + (b[1] - a[1]) * e
            t -= length
        return 0.0, 0.0
    return Path(sum(p[2] for p in parts), at)


def _curve(shape: Callable[[float], Point]) -> Path:
    """One continuous curve, shape(0..1), with a soft start and stop."""
    n = 400
    points = [shape(_smooth(i / n)) for i in range(n + 1)]
    seconds = max(math.dist(a, b) for a, b in zip(points, points[1:])) * n / PEAK_DPS

    def at(t: float) -> Point:
        return shape(_smooth(min(1.0, max(0.0, t / seconds))))
    return Path(seconds, at)


_TURN = 2 * math.pi

FIGURES: dict[str, Path] = {
    "balanceo": _line((-18, 0), (18, 0), (-18, 0)),
    "cabeceo": _line((0, 14), (0, -10), (0, 14)),
    "diagonal": _line((-16, -12), (16, 14), (-16, -12)),
    "zigzag": _line((-12, 6), (12, 12), (-12, 18), (12, 24)),
    "cuadro": _line((-14, 0), (-14, 14), (14, 14), (14, 0)),
    "reverencia": _line((0, -22), (0, -22)),
    "miradita": _line((20, 0), (20, 9), (20, -3)),
    "circulo": _curve(lambda u: (10 * math.sin(2 * _TURN * u), 10 * (1 - math.cos(2 * _TURN * u)))),
    "ocho": _curve(lambda u: (20 * math.sin(_TURN * u), 9 * math.sin(2 * _TURN * u))),
    "serpiente": _curve(lambda u: (20 * math.sin(_TURN * u), 7 * math.sin(3 * _TURN * u))),
    "espiral": _curve(lambda u: (14 * math.sin(math.pi * u) * math.sin(2 * _TURN * u),
                                 14 * math.sin(math.pi * u) * math.cos(2 * _TURN * u))),
}

FACES = ("happy", "smug", "shy", "calm")
# Same movement: same colour. Inverse movement: opposite colours.
COLOUR_PAIRS = (("red", "cyan"), ("yellow", "blue"), ("green", "pink"), ("orange", "purple"))


@dataclass(frozen=True)
class Step:
    figure: str
    mode: str
    flip: Point            # the whole figure turned around, so it is not always the same
    colours: tuple[str, str]
    face: str
    tempo: float = 1.0     # 1.05 = 5 % faster

    @property
    def seconds(self) -> float:
        return FIGURES[self.figure].seconds / self.tempo

    def targets(self, t: float) -> dict[str, Point]:
        """Where both heads are t seconds into the figure."""
        dx, dy = FIGURES[self.figure].at(t * self.tempo)
        dx, dy = dx * self.flip[0], dy * self.flip[1]
        sx, sy = MODES[self.mode]
        return {"A": (CENTRE[0] + dx, CENTRE[1] + dy), "B": (CENTRE[0] + sx * dx, CENTRE[1] + sy * dy)}

    def colour(self, robot: str, swapped: bool) -> str:
        second = swapped != (robot == "B" and self.mode != "igual")
        return self.colours[1 if second else 0]


def parse_figure(style: str) -> tuple[str, str] | None:
    """"circulo-espejo" -> ("circulo", "espejo"); None if it is not a figure."""
    figure, _, mode = style.partition("-")
    return (figure, mode or "igual") if figure in FIGURES and (mode or "igual") in MODES else None


def one_figure(figure: str, mode: str) -> list[Step]:
    return [Step(figure, mode, (1, 1), random.choice(COLOUR_PAIRS), "happy")]


def make_dance(style: str, figures: int = 5, rng: Any = random) -> list[Step]:
    """A new dance: no figure twice, and every mode of the style shows up."""
    modes = list(RANDOM_DANCES[style][0])
    figures = max(len(modes), min(len(FIGURES), figures))
    order = modes + [rng.choice(modes) for _ in range(figures - len(modes))]
    rng.shuffle(order)
    return [Step(name, mode, (rng.choice((1, -1)), rng.choice((1, -1))),
                 rng.choice(COLOUR_PAIRS), rng.choice(FACES), STYLE_TEMPO.get(style, 1.0))
            for name, mode in zip(rng.sample(list(FIGURES), figures), order)]


class DancePlayer:
    """Plays a dance on both robots. The caller holds duo.lock and sends the heads home after."""

    def __init__(self, duo: Any, colour: Callable[[str], tuple[int, int, int]],
                 beep: Callable[[str, int], Any] | None = None,
                 wait: Callable[[float], None] = time.sleep, carry_on: bool = False,
                 missing: Iterable[str] = ()):
        self.duo = duo
        self.colour = colour
        self.beep = beep     # beep(robot, figure number), or None for a silent dance
        self.wait = wait     # wait(seconds) between steps; it may raise DanceStopped
        self.misses = {"A": 0, "B": 0}
        self.max_lag = MAX_LAG_S  # a late tick advances the dance this much at most
        self.stepped: dict[str, float] = {}  # robot -> when its last step was sent
        # carry_on: a robot that stops answering (weak Wi-Fi) sits out while its partner
        # keeps dancing, and joins in again when it answers. False = give up.
        self.carry_on = carry_on
        self.out: dict[str, float] = dict.fromkeys(missing, time.monotonic() + REJOIN_S)  # robot sitting out -> when to look for it next
        self.looking: dict[str, Any] = {}    # robot -> Future reading where its head is
        self.dropped: set[str] = set(self.out)  # robots that missed part of the dance

    def _drop(self, robot: str, error: Any) -> None:
        self.out[robot] = time.monotonic() + REJOIN_S
        self.dropped.add(robot)
        logger.warning("Dance goes on without %s: %s", robot, error)
        if len(self.out) == 2:
            raise RuntimeError(f"ningún robot responde: {error}")

    def _look_for(self, robot: str) -> None:
        """Without waiting: is the robot back? It joins in from where its head really is."""
        looking = self.looking.get(robot)
        if looking is None:
            if time.monotonic() >= self.out[robot]:
                self.duo.pos[robot] = None  # it may have moved by itself: read it, don't guess
                self.looking[robot] = self.duo.pool.submit(self.duo.position, robot)
        elif looking.done():
            del self.looking[robot]
            if looking.exception() is None and looking.result() is not None:
                del self.out[robot]
                self.misses[robot] = 0
            else:
                self.out[robot] = time.monotonic() + REJOIN_S

    def _longest_step(self, robot: str) -> float:
        if self.max_lag <= MAX_LAG_S:
            return MAX_STEP_DEG
        waited = time.monotonic() - self.stepped.get(robot, -math.inf)
        return SHOW_DPS * min(SHOW_STEP_S, waited)

    def _step(self, robot: str, target: Point) -> None:
        # Bounded from the last position the robot confirmed: after a lost
        # command the head catches up slowly instead of jumping.
        known = self.duo.pos.get(robot)
        if known is None:
            raise RuntimeError("no sé dónde está la cabeza")
        x0, y0 = known
        dist = math.dist((x0, y0), target)
        k = min(1.0, self._longest_step(robot) / dist) if dist else 1.0
        self.stepped[robot] = time.monotonic()
        self.duo._move(robot, x0 + (target[0] - x0) * k, y0 + (target[1] - y0) * k, STEP_SPEED)

    def _tick(self, targets: dict[str, Point], extra: Callable[[str], None] | None) -> None:
        took = {}

        def job(robot: str) -> dict:
            began = time.monotonic()
            try:
                self._step(robot, targets[robot])
            finally:
                took[robot] = time.monotonic() - began
            if extra is not None:
                try:
                    extra(robot)
                except Exception:
                    pass  # lights, faces and beeps are only decoration
            return {"success": True}

        for robot in list(self.out):
            self._look_for(robot)
        results = self.duo.both({r: (lambda r=r: job(r)) for r in ("A", "B") if r not in self.out})
        for robot, result in results.items():
            self.misses[robot] = 0 if result.get("success") else self.misses[robot] + 1
            if self.carry_on and self.misses[robot] and (
                    self.misses[robot] >= MAX_MISSES or took.get(robot, 0.0) >= SLOW_MISS_S):
                self._drop(robot, result.get("error"))
            elif self.misses[robot] >= MAX_MISSES:
                raise RuntimeError(f"el robot {robot} no responde: {result.get('error')}")

    def _to_centre(self) -> None:
        # The caller has just read where the heads really are (Duo.locate).
        self.duo.both({r: (lambda r=r: self.duo.glide(r, *CENTRE)) for r in ("A", "B") if r not in self.out})

    def play(self, dance: list[Step]) -> None:
        self._to_centre()
        for number, step in enumerate(dance):
            self._figure(number, step)

    def show(self, scenes: Iterable[Any], perform: Callable[[Any], None]) -> None:
        """A written choreography (dance_shows.py); perform(cue) does its lights, beeps and faces."""
        self.max_lag = SHOW_LAG_S
        self._to_centre()
        for scene in scenes:
            self._follow(scene.seconds, scene.targets, scene.timeline(perform))

    def _figure(self, number: int, step: Step) -> None:
        seconds = step.seconds

        def start(robot: str) -> None:
            self.duo.led(robot, self.colour(step.colour(robot, False)))
            self.duo.face(robot, step.face)
            if self.beep is not None:
                self.beep(robot, number)

        def halfway(robot: str) -> None:
            self.duo.led(robot, self.colour(step.colour(robot, True)))

        self._follow(seconds, step.targets, [(0.0, start), (seconds / 2, halfway)])

    def _follow(self, seconds: float, targets: Callable[[float], dict[str, Point]],
                cues: list[tuple[float, Callable[[str], None]]]) -> None:
        """Both heads along their paths; cues: (second, what each robot does then), in order."""
        t, last = 0.0, time.monotonic()
        while True:
            extra = cues.pop(0)[1] if cues and t >= cues[0][0] else None
            self._tick(targets(t), extra)
            if t >= seconds:
                return
            self.wait(max(0.0, last + TICK_S - time.monotonic()))
            now = time.monotonic()
            t = min(seconds, t + min(now - last, self.max_lag))
            last = now


# ---- buttons in /status and stopping a dance ---------------------------------
# Claude Desktop runs two stackchan servers: one may dance while the other one
# picks up the button, so the stop order and the text shown in /status are files.

STOP_FILE = os.path.join(tempfile.gettempdir(), "stackchan_dance_stop.txt")
LOCK_FILE = os.path.join(tempfile.gettempdir(), "stackchan_heads.lock")
STATE_FILE = os.path.join(tempfile.gettempdir(), "stackchan_dance.json")


class DanceStopped(Exception):
    """Someone pressed stop (or another dance) in /status."""


def _replace(path: str, text: str) -> None:
    tmp = f"{path}.{os.getpid()}.{threading.get_ident()}.tmp"
    error: OSError | None = None
    for _ in range(40):  # Windows refuses while the other server is reading the file
        try:
            with open(tmp, "w", encoding="utf-8") as f:
                f.write(text)
            os.replace(tmp, path)
            return
        except OSError as exc:
            error = exc
            time.sleep(0.015)
    logger.warning("Dance file %s: %s", path, error)
    try:
        os.remove(tmp)
    except OSError:
        pass


def request_stop() -> None:
    _replace(STOP_FILE, repr(time.time()))


def stop_requested(since: float) -> bool:
    try:
        with open(STOP_FILE, encoding="utf-8") as f:
            return float(f.read()) > since
    except (OSError, ValueError):
        return False


def wait_or_stop(seconds: float, since: float) -> None:
    """Sleep, but raise DanceStopped soon after a stop request."""
    until = time.monotonic() + seconds
    while True:
        if stop_requested(since):
            raise DanceStopped
        left = until - time.monotonic()
        if left <= 0:
            return
        time.sleep(min(left, 0.2))


@contextmanager
def heads_lock(seconds: float, since: float):
    """One dance or movement at a time on this PC, whichever server runs it (duo.lock
    only covers one process). The OS frees it if a server dies. A stop ends the wait."""
    handle = open(LOCK_FILE, "a+b")  # noqa: SIM115
    try:
        deadline = time.monotonic() + seconds
        while True:
            try:
                if sys.platform == "win32":
                    import msvcrt
                    handle.seek(0)
                    msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
                else:
                    import fcntl
                    fcntl.flock(handle.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except OSError:
                if time.monotonic() > deadline:
                    raise RuntimeError("los robots están ocupados con otro baile") from None
                wait_or_stop(0.1, since)
        try:
            yield
        finally:
            if sys.platform == "win32":
                import msvcrt
                handle.seek(0)
                msvcrt.locking(handle.fileno(), msvcrt.LK_UNLCK, 1)
            else:
                import fcntl
                fcntl.flock(handle.fileno(), fcntl.LOCK_UN)
    finally:
        handle.close()


def show_state(text: str, seconds: float = 120.0) -> None:
    """Text for the dances card in /status; it goes away by itself after `seconds`."""
    _replace(STATE_FILE, json.dumps({"text": text[:80], "until": time.time() + seconds}))


def current_state() -> str:
    try:
        with open(STATE_FILE, encoding="utf-8") as f:
            data = json.load(f)
        return str(data["text"]) if float(data["until"]) > time.time() else ""
    except (OSError, ValueError, KeyError, TypeError):
        return ""


_button = threading.local()


def order_time() -> float:
    """When the order being run was given: the button press, or now for a tool call."""
    return getattr(_button, "since", None) or time.time()


class DanceButtons:
    """Runs what is pressed in /status, one thing at a time; the last press wins."""

    def __init__(self, run: Callable[[str], str]):
        self.run = run  # run(order) -> result text; an error starts with ❌
        self.wanted: tuple[str, float] | None = None  # order, when it was pressed
        self.ready = threading.Condition()
        self.thread = threading.Thread(target=self._loop, name="dance-buttons", daemon=True)
        self.thread.start()

    def press(self, order: str) -> str:
        with self.ready:
            request_stop()  # also ends the dance that is running now
            self.wanted = None if order == "parar" else (order, time.time())
            self.ready.notify()
        return f"baile: {order}"

    def _loop(self) -> None:
        while True:
            with self.ready:
                while self.wanted is None:
                    self.ready.wait()
                (order, _button.since), self.wanted = self.wanted, None
            try:
                result = self.run(order)
            except DanceStopped:
                result = ""
            except Exception as exc:
                logger.exception("Dance button %s failed", order)
                result = f"❌ {exc}"
            if result.startswith("❌"):
                show_state(result, 20)
