"""Messages in Morse with the LEDs (person asked 1-ene): now and then a robot sends
one in its own colour (David blue, Leti pink) and the other one answers.

Without a sound. The robot itself keys the LEDs (POST /morse, led_service.cpp) and
shows the message on its screen, unless that is switched off in /status. With only
one robot on, the message is for the person.

Setting in .env:
  STACKCHAN_MORSE_EVERY_MIN="30"   at most once in this many minutes; 0 = never
"""

from __future__ import annotations

import random
import time
import unicodedata
from collections.abc import Callable
from typing import Any

from .stackchan_config import env_float

DOT_MS = 126          # a dot; a dash is three (5 % slower: person, 1-ene)
PAUSE_S = 0.8         # before the other one answers
RETRY_S = 300.0       # it could not be: not again before this

# Who starts ("A" David, "B" Leti, "" either of them) and what they say, in turns.
EXCHANGES: list[tuple[str, tuple[str, ...]]] = [
    # Cariñosos
    ("A", ("Ánimo, Leti", "Ánimo, David")),
    ("", ("Te quiero", "Yo también te quiero")),
    ("", ("Te quiero", "Lo sé")),
    ("", ("Eres mi sol", "Y tú mi wifi")),
    ("A", ("Qué guapa estás", "Son los LED")),
    ("", ("¿Me echas de menos?", "Estás enfrente")),
    ("", ("Beso", "Beso doble")),
    ("", ("Buen trabajo", "Somos equipo")),
    # Graciosos
    ("", ("SOS", "¿Qué pasa?", "Me aburro")),
    ("", ("SOS", "¿Qué pasa?", "Un gato")),
    ("", ("Hay churus", "Voy", "Era broma")),
    ("", ("Gato a la vista", "Disimula")),
    ("", ("Salva un cojín", "Llego tarde")),
    ("", ("¿Sigues ahí?", "No tengo piernas")),
    ("", ("Tengo hambre", "Come voltios")),
    # Frikis
    ("", ("¿Me lees?", "No sé morse")),
    ("", ("Habla más bajo", "Son luces")),
    ("", ("Tu punto fue raya", "Perdón")),
    ("", ("Dame la clave", "1234", "Madre mía")),
    ("", ("¿Hay alguien?", "Error 404")),
    ("", ("Que la fuerza te acompañe", "Y a ti")),
]
# Only one robot on: for the person.
ALONE = ("Ánimo", "Tú puedes", "Bebe agua", "Te quiero", "Buen trabajo", "Estira la espalda", "Dame un churu")

LETTERS = "ABCDEFGHIJKLMNÑOPQRSTUVWXYZ0123456789?"
SIGNS = """.- -... -.-. -.. . ..-. --. .... .. .--- -.- .-.. -- -. --.-- --- .--. --.- .-. ... - ..- ...- .-- -..- -.-- --..
    ----- .---- ..--- ...-- ....- ..... -.... --... ---.. ----. ..--.."""
CODE = dict(zip(LETTERS, SIGNS.split(), strict=True))


def encode(text: str) -> str:
    """Dots and dashes, " " between letters and " / " between words. Accents go
    without them; what Morse does not have (¿ , !) is left out."""
    words = []
    for word in text.upper().split():
        plain = (c if c == "Ñ" else unicodedata.normalize("NFD", c)[0] for c in unicodedata.normalize("NFC", word))
        letters = [CODE[c] for c in plain if c in CODE]
        if letters:
            words.append(" ".join(letters))
    return " / ".join(words)


class Morse:
    def __init__(self, duo: Any, names: dict[str, str]):
        self.duo = duo
        self.names = names
        self.every_s = max(0.0, env_float("STACKCHAN_MORSE_EVERY_MIN", 30.0)) * 60
        self.next_at = time.monotonic() + self.every_s / 2  # first one ~15 min after start
        self.used: set[Any] = set()

    def due(self) -> bool:
        return self.every_s > 0 and time.monotonic() >= self.next_at

    def _pick(self, options: Any) -> Any:
        """None repeats until all of them have been sent."""
        fresh = [o for o in options if o not in self.used]
        if not fresh:
            self.used -= set(options)
            fresh = list(options)
        choice = random.choice(fresh)  # noqa: S311
        self.used.add(choice)
        return choice

    def send(self, robot: str, text: str, keep_going: Callable[[], bool] = lambda: True) -> bool:
        """One message, until its last dot. False: cut, the person asked for something."""
        client = self.duo.client(robot)
        with self.duo.lock:
            res = client.morse(text, encode(text), self.duo.normal_colour[robot], DOT_MS)
        if not res.get("success"):
            raise RuntimeError(f"{self.names[robot]}: {res.get('error')}")
        end = time.monotonic() + res.get("ms", 0) / 1000
        while (left := end - time.monotonic()) > 0:
            if not keep_going():
                client.morse("", "", (0, 0, 0))
                return False
            time.sleep(min(left, 0.25))
        return True

    def scene(self, keep_going: Callable[[], bool] = lambda: True) -> str:
        """Both robots: one sends a message and the other one answers."""
        self.next_at = time.monotonic() + RETRY_S
        starter, lines = self._pick(EXCHANGES)
        robot = starter or random.choice("AB")  # noqa: S311
        for i, text in enumerate(lines):
            if i:
                time.sleep(PAUSE_S)
            if not keep_going() or not self.send(robot, text, keep_going):
                return "morse cortado: la persona pidió algo"
            robot = self.duo.other(robot)
        self.next_at = time.monotonic() + self.every_s
        return "morse: " + " → ".join(f"«{t}»" for t in lines)

    def who_is_on(self) -> dict[str, bool]:
        """The robots that answer, and whether each one is free (awake and quiet)."""
        on = {}
        for robot in ("A", "B"):
            try:
                status = self.duo.client(robot).playback_status(timeout=3.0)
            except Exception:  # noqa: S112  # off, or there is no second robot
                continue
            mic = str(status.get("mic_state", "")).lower()
            on[robot] = not (status.get("sleep_mode") or status.get("playing")
                             or int(status.get("audio_queue_depth") or 0) > 0
                             or any(word in mic for word in ("record", "listen", "captur")))
        return on

    def only_one(self) -> str | None:
        """The robot that is on and free while the other one does not answer."""
        on = self.who_is_on()
        return next((r for r, free in on.items() if free), None) if len(on) == 1 else None

    def alone(self, robot: str, keep_going: Callable[[], bool] = lambda: True) -> str:
        """One robot: a message for the person."""
        self.next_at = time.monotonic() + RETRY_S
        text = self._pick(ALONE)
        if not self.send(robot, text, keep_going):
            return "morse cortado: la persona pidió algo"
        self.next_at = time.monotonic() + self.every_s
        return f"morse de {self.names[robot]}: «{text}»"


def register_morse(mcp: Any, morse: Morse, safe: Callable[[Callable[[], str]], str]) -> None:
    @mcp.tool()
    def stackchan_duo_morse(text: str = "", robot: str = "A") -> str:
        """Mensajes en morse con las luces (y en la pantalla, si está activado en /status).
        Sin text: una conversación al azar entre David y Leti, o un mensaje para la persona
        si solo hay un robot encendido. Con text (corto): lo emite ese robot, A (David) o B (Leti)."""
        def run() -> str:
            time.sleep(0.6)  # a message of the autopilot stops first
            if text.strip():
                if not encode(text):
                    return "❌ ese texto no tiene letras que existan en morse"
                name = morse.duo.name(robot)
                morse.send(name, text.strip())
                return f"💡 {morse.names[name]}: «{text.strip()}»"
            on = morse.who_is_on()
            if not on:
                return "❌ no contesta ningún robot"
            busy = [morse.names[r] for r, free in on.items() if not free]
            if busy:
                return f"❌ dormido u ocupado: {', '.join(busy)}"
            return "💡 " + (morse.scene() if len(on) == 2 else morse.alone(next(iter(on))))
        return safe(run)
