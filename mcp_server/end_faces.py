"""The faces at the end of a Morse message, a joke or a tease (1-ene, asked by the
person): in love, laughing, bored, angry... for a moment, and then as before."""

from __future__ import annotations

import logging
import random
import re
import threading
import time
from collections.abc import Callable
from typing import Any

from .stackchan_config import VALID_FACES

logger = logging.getLogger(__name__)

HOLD_S = 6.0
# "amor" depends on the style, see put_faces. Without "shy": it is the heart eyes.
FACES = {"risa": "happy", "aburrido": "sleepy", "enfado": "pouty", "chulo": "smug",
         "triste": "sad", "mareado": "dizzy", "pensativo": "thinking"}

LOVE_WORDS = re.compile(r"\b(te quiero|te am[oa]|amor|cariño|besos?|besit|abraz|guap[oa]|ánimo|te echo de menos)",
                        re.IGNORECASE)

# Tone of the punchline -> face of the one who said it, and faces the other may put on.
_AFTER_JOKE: dict[str, tuple[str, tuple[str, ...]]] = {
    "chulo": ("chulo", ("enfado", "aburrido", "risa")),
    "contento": ("risa", ("aburrido", "enfado")),
    "triste": ("triste", ("risa", "chulo")),
    "enfadado": ("enfado", ("risa", "chulo")),
    "en desacuerdo": ("enfado", ("risa", "chulo")),
    "vergüenza": ("triste", ("risa", "chulo")),
    "verguenza": ("triste", ("risa", "chulo")),
    "aburrido": ("aburrido", ("enfado", "triste")),
    "sorprendido": ("mareado", ("risa", "chulo")),
    "mareado": ("mareado", ("risa", "aburrido")),
    "confundido": ("mareado", ("risa", "aburrido")),
    "pensativo": ("pensativo", ("aburrido", "mareado")),
}
_ANY_JOKE = ("chulo", ("aburrido", "enfado", "mareado"))


def after_joke(last_robot: str, tone: str) -> dict[str, str]:
    """What each robot's face says about the joke that last_robot has just finished."""
    own, other = _AFTER_JOKE.get(tone, _ANY_JOKE)
    return {last_robot: own, "B" if last_robot == "A" else "A": random.choice(other)}  # noqa: S311


def put_faces(duo: Any, wanted: dict[str, str], rest: str = "") -> dict[str, tuple[str, str]]:
    """{robot: key of FACES or "amor"}. Returns {robot: (face put, face to go back to)}.
    Never raises: it is only decoration."""
    done = {}
    for robot, name in wanted.items():
        try:
            client = duo.client(robot)
            if client.playback_status(timeout=3.0).get("sleep_mode"):
                continue  # /face would wake it up
            now = client.get_face()
            if name == "amor":  # hearts in the eyes of the animals; the official face has its heart in "happy"
                face = "happy" if now.get("style") == "official" else "shy"
            else:
                face = FACES[name]
            before = rest or str(now.get("face"))
            client.set_face(face)
            done[robot] = (face, before if before in VALID_FACES else "calm")
        except Exception as exc:
            logger.warning("Final face of %s: %s", robot, exc)
    return done


def hold(duo: Any, done: dict[str, tuple[str, str]], keep_going: Callable[[], bool] = lambda: True) -> None:
    """Wait a moment and go back, unless something else has changed the face."""
    end = time.monotonic() + (HOLD_S if done else 0)
    while time.monotonic() < end and keep_going():
        time.sleep(0.25)
    for robot, (face, before) in done.items():
        try:
            client = duo.client(robot)
            if client.get_face().get("face") == face and not client.playback_status(timeout=3.0).get("sleep_mode"):
                client.set_face(before)
        except Exception as exc:
            logger.warning("Final face of %s: %s", robot, exc)


def hold_in_background(duo: Any, done: dict[str, tuple[str, str]]) -> None:
    """For a tool: it answers at once. If the robots are doing something else by
    then (duo.lock), that decides their faces."""
    def run() -> None:
        end = time.monotonic() + HOLD_S
        while time.monotonic() < end:
            time.sleep(0.25)
            if duo.lock.locked():
                return
        if duo.lock.acquire(blocking=False):
            try:
                hold(duo, done, lambda: False)
            finally:
                duo.lock.release()
    threading.Thread(target=run, name="final-faces", daemon=True).start()
