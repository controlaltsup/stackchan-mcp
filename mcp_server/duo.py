"""Coordinated interactions between two Stack-chan robots.

Robot A is the robot in STACKCHAN_IP (the normal one). Robot B is the robot in
STACKCHAN_IP_B. Both must run the stackchan-mcp firmware. The same MCP server
drives both by calling their HTTP endpoints.

Optional settings in .env:
  STACKCHAN_IP_B="192.168.1.x"           IP of the second robot (required for B)
  STACKCHAN_DUO_VOICE_A="es-ES-AlvaroNeural"
  STACKCHAN_DUO_VOICE_B="es-ES-ElviraNeural"
  STACKCHAN_DUO_LOOK_X_A="40"            yaw that makes A look at B (sign depends on placement)
  STACKCHAN_DUO_LOOK_X_B="-40"           yaw that makes B look at A
  STACKCHAN_DUO_LOOK_Y="25"              tilt used while they look at each other
  STACKCHAN_DUO_LED_A="cyan"             "speaking" LED colour for A
  STACKCHAN_DUO_LED_B="pink"             "speaking" LED colour for B
  STACKCHAN_DUO_AUTO="1"                 autopilot on at start (0 = off)
  STACKCHAN_DUO_AUTO_MIN_SEC="60"        autopilot waits a random time between
  STACKCHAN_DUO_AUTO_MAX_SEC="180"       these two values of no activity
  STACKCHAN_DUO_AUTO_QUIET="23-8"        optional hours when the autopilot stays quiet

Hard rule of this project: tilt (Y) is always clamped to 10-80 degrees.
"""

from __future__ import annotations

import logging
import math
import os
import random
import re
import struct
import threading
import time
import uuid
import wave
from concurrent.futures import ThreadPoolExecutor
from dataclasses import replace
from typing import Any, Callable

import requests

from .activity import autopilot_context, note_activity, seconds_idle
from .audio_server import AUDIO_DIR, audio_url, start_audio_server
from .stackchan_client import StackchanClient
from .stackchan_config import PCM_SAMPLE_RATE, VALID_FACES, StackchanConfig

logger = logging.getLogger(__name__)

X_MIN, X_MAX = -128.0, 128.0
Y_MIN, Y_MAX = 10.0, 80.0  # docs say 5-85; the person wants a 5 degree margin
MAX_DIALOGUE_LINES = 30

NAMED_COLOURS = {
    "off": (0, 0, 0), "red": (255, 0, 0), "green": (0, 255, 0),
    "blue": (0, 0, 255), "yellow": (255, 200, 0), "orange": (255, 100, 0),
    "purple": (160, 0, 255), "pink": (255, 60, 150), "cyan": (0, 255, 255),
    "white": (255, 255, 255), "warm": (255, 150, 60),
}
SPANISH_COLOURS = {
    "apagado": "off", "apaga": "off", "negro": "off", "rojo": "red",
    "verde": "green", "azul": "blue", "amarillo": "yellow", "naranja": "orange",
    "morado": "purple", "lila": "purple", "violeta": "purple", "rosa": "pink",
    "cian": "cyan", "blanco": "white", "calido": "warm", "cálido": "warm",
}

# mood -> (face, gesture or None, LED colour)
MOODS = {
    "contento": ("happy", "nod", "yellow"),
    "sorprendido": ("shy", None, "white"),
    "pensativo": ("thinking", None, "blue"),
    "enfadado": ("pouty", "shake", "red"),
    "vergüenza": ("shy", None, "pink"),
    "verguenza": ("shy", None, "pink"),
    "chulo": ("smug", None, "purple"),
    "aburrido": ("sleepy", None, "warm"),
    "tranquilo": ("calm", None, "green"),
    "de acuerdo": ("happy", "nod", "green"),
    "en desacuerdo": ("pouty", "shake", "orange"),
    "triste": ("sad", None, "blue"),
    "mareado": ("dizzy", None, "white"),
    "confundido": ("dizzy", None, "white"),
}

# When a line has no mood, guess it from the words and punctuation so the
# face (Stack-chan face: heart, anger mark, sweat, blush...) follows the tone.
# Whole words only; a trailing "*" means "starts with" (aburr* = aburro,
# aburrido...). A guessed mood only changes the face, never LEDs or gestures.
TONE_WORDS = [
    ("enfadado", ("odio", "harto", "harta", "fastidio", "qué rabia", "que rabia", "basta ya", "déjame", "dejame",
                  "tonto", "tonta", "grr*", "me enfada*", "enfadad*")),
    ("triste", ("triste*", "qué pena", "que pena", "lo siento", "llor*", "echo de menos", "qué lástima",
                "que lastima", "snif*")),
    ("vergüenza", ("vergüenza", "verguenza", "gracias", "qué mono", "que mono", "guapa", "guapo",
                   "estupend*", "me sonrojo", "jiji*", "te quiero")),
    ("mareado", ("mare*", "no entiendo", "qué lío", "que lio", "vueltas")),
    ("aburrido", ("aburr*", "qué sueño", "que sueño", "tengo sueño", "dormir", "bostez*", "cansad*", "zzz*")),
    ("chulo", ("claro que sí", "claro que si", "obvio", "pues claro", "soy el mejor", "soy la mejor", "trampa*",
               "ya te dije", "lo sabía", "lo sabia")),
    ("contento", ("genial", "qué bien", "que bien", "muy bien", "guay", "me encanta", "jaja*", "hola",
                  "bailamos", "perfecto", "fantástico", "fantastico", "yupi", "bravo", "viva")),
]
_TONE_RE = [
    (mood, re.compile("|".join(
        r"\b" + re.escape(w.rstrip("*")) + ("" if w.endswith("*") else r"\b") for w in words)))
    for mood, words in TONE_WORDS
]


def guess_mood(text: str) -> str:
    """Rough tone of a Spanish line -> a MOODS key."""
    t = (text or "").lower()
    for mood, rx in _TONE_RE:
        if rx.search(t):
            return mood
    if "?" in t:
        return "pensativo"
    if "!" in t:
        return "contento"
    return "tranquilo"


def clamp(value: float, low: float, high: float) -> float:
    return max(low, min(high, value))


def parse_colour(colour: str) -> tuple[int, int, int]:
    value = (colour or "off").strip().lower()
    value = SPANISH_COLOURS.get(value, value)
    if value in NAMED_COLOURS:
        return NAMED_COLOURS[value]
    hex_value = value.lstrip("#")
    if len(hex_value) == 3:
        hex_value = "".join(ch * 2 for ch in hex_value)
    if len(hex_value) != 6:
        raise ValueError(f"colour desconocido: {colour}")
    return tuple(int(hex_value[i:i + 2], 16) for i in (0, 2, 4))  # type: ignore[return-value]


def dim(rgb: tuple[int, int, int], factor: float = 0.15) -> tuple[int, int, int]:
    return tuple(int(c * factor) for c in rgb)  # type: ignore[return-value]


def _env_float(name: str, default: float) -> float:
    try:
        return float(os.environ.get(name, default))
    except ValueError:
        return default


class Duo:
    """Holds both robot clients and the shared helpers."""

    def __init__(self, client_a: StackchanClient, config: StackchanConfig):
        self.config = config
        self.clients: dict[str, StackchanClient | None] = {"A": client_a, "B": None}
        ip_b = os.environ.get("STACKCHAN_IP_B", "").strip()
        if ip_b:
            port_b = int(os.environ.get("STACKCHAN_PORT_B", config.stackchan_port))
            self.clients["B"] = StackchanClient(replace(config, stackchan_ip=ip_b, stackchan_port=port_b))
        edge = config.tts_engine == "edge-tts"
        self.voice = {
            "A": os.environ.get("STACKCHAN_DUO_VOICE_A", "es-ES-AlvaroNeural") if edge else "es",
            "B": os.environ.get("STACKCHAN_DUO_VOICE_B", "es-ES-ElviraNeural") if edge else "es",
        }
        self.look_x = {
            "A": _env_float("STACKCHAN_DUO_LOOK_X_A", 40.0),
            "B": _env_float("STACKCHAN_DUO_LOOK_X_B", -40.0),
        }
        self.look_y = clamp(_env_float("STACKCHAN_DUO_LOOK_Y", 25.0), Y_MIN, Y_MAX)
        self.colour = {
            "A": parse_colour(os.environ.get("STACKCHAN_DUO_LED_A", "cyan")),
            "B": parse_colour(os.environ.get("STACKCHAN_DUO_LED_B", "pink")),
        }
        self.pool = ThreadPoolExecutor(max_workers=4, thread_name_prefix="duo")
        self.lock = threading.Lock()  # one choreography at a time

    # ---- basics -------------------------------------------------------------

    @staticmethod
    def name(robot: str) -> str:
        key = str(robot).strip().upper()
        if key in {"A", "1"}:
            return "A"
        if key in {"B", "2"}:
            return "B"
        raise ValueError("robot debe ser 'A' o 'B'")

    @staticmethod
    def other(robot: str) -> str:
        return "B" if robot == "A" else "A"

    def client(self, robot: str) -> StackchanClient:
        robot = self.name(robot)
        client = self.clients[robot]
        if client is None:
            raise RuntimeError("Falta STACKCHAN_IP_B en el archivo .env (IP del robot B)")
        return client

    def targets(self, robots: str) -> list[str]:
        value = str(robots).strip().lower()
        if value in {"both", "ambos", "los dos", "ab", "a+b", ""}:
            return ["A", "B"]
        return [self.name(value)]

    def both(self, fn_by_robot: dict[str, Callable[[], Any]]) -> dict[str, Any]:
        """Run one callable per robot at the same time; collect results or errors."""
        futures = {robot: self.pool.submit(fn) for robot, fn in fn_by_robot.items()}
        results: dict[str, Any] = {}
        for robot, future in futures.items():
            try:
                results[robot] = future.result(timeout=30)
            except Exception as exc:  # report, never crash the choreography
                results[robot] = {"success": False, "error": str(exc)}
        return results

    def move(self, robot: str, x: float, y: float, speed: int = 60) -> dict:
        x = clamp(x, X_MIN, X_MAX)
        y = clamp(y, Y_MIN, Y_MAX)
        speed = int(clamp(speed, 0, 100))
        return self.client(robot).move(x, y, speed)

    def led(self, robot: str, rgb: tuple[int, int, int], index: int = -1) -> dict:
        return self.client(robot).set_led(*rgb, index)

    def face(self, robot: str, face: str) -> dict:
        if face not in VALID_FACES:
            raise ValueError(f"cara desconocida '{face}'. Opciones: {', '.join(VALID_FACES)}")
        return self.client(robot).set_face(face)

    def gesture(self, robot: str, gesture: str) -> dict:
        if gesture not in {"nod", "shake", "home"}:
            raise ValueError("gesto debe ser nod, shake o home")
        return self.client(robot).gesture(gesture)

    def look_at_each_other(self, speed: int = 60) -> dict[str, Any]:
        return self.both({
            r: (lambda r=r: self.move(r, self.look_x[r], self.look_y, speed)) for r in ("A", "B")
        })

    def wait_playback_end(self, robot: str, text_len: int = 0, max_wait: float | None = None) -> bool:
        """Poll the robot until it stops playing. Returns False on timeout."""
        client = self.client(robot)
        limit = max_wait if max_wait is not None else min(5.0 + text_len * 0.12, 90.0)
        deadline = time.monotonic() + limit
        time.sleep(0.4)
        quiet_polls = 0
        while time.monotonic() < deadline:
            try:
                status = client.playback_status()
            except requests.RequestException:
                time.sleep(0.3)
                continue
            busy = (
                bool(status.get("playing"))
                or int(status.get("audio_queue_depth") or 0) > 0
                or int(status.get("download_queue_depth") or 0) > 0
                or bool(status.get("download_in_flight"))
            )
            quiet_polls = 0 if busy else quiet_polls + 1
            if quiet_polls >= 2:
                return True
            time.sleep(0.25)
        return False

    # ---- sounds generated on the PC (no audio files needed) ----------------

    def tone_file(self, notes: list[tuple[float, float]], volume: float = 0.45) -> str:
        """Write a short WAV made of (frequency Hz, seconds) notes; 0 Hz = silence."""
        samples = bytearray()
        for freq, seconds in notes:
            count = int(PCM_SAMPLE_RATE * seconds)
            fade = max(1, int(PCM_SAMPLE_RATE * 0.008))
            for i in range(count):
                if freq <= 0:
                    value = 0.0
                else:
                    env = min(1.0, i / fade, (count - i) / fade)
                    value = math.sin(2 * math.pi * freq * i / PCM_SAMPLE_RATE) * volume * env
                samples += struct.pack("<h", int(value * 32767))
        name = f"duo_fx_{int(time.time() * 1000)}_{uuid.uuid4().hex[:8]}.wav"
        path = AUDIO_DIR / name
        with wave.open(str(path), "wb") as wav:
            wav.setnchannels(1)
            wav.setsampwidth(2)
            wav.setframerate(PCM_SAMPLE_RATE)
            wav.writeframes(bytes(samples))
        return name

    def play_fx(self, robot: str, notes: list[tuple[float, float]]) -> dict:
        if self.config.transport != "direct":
            return {"success": False, "error": "efectos de sonido solo en modo direct"}
        start_audio_server(self.config.audio_serve_port)
        name = self.tone_file(notes)
        return self.client(robot).play(audio_url(self.config.mac_ip, self.config.audio_serve_port, name))


FX = {
    "ping": [(1320, 0.07), (1760, 0.09)],
    "pong": [(660, 0.07), (880, 0.09)],
    "subida": [(523, 0.07), (659, 0.07), (784, 0.07), (1047, 0.12)],
    "bajada": [(1047, 0.07), (784, 0.07), (659, 0.07), (523, 0.14)],
    "susto": [(1400, 0.05), (0, 0.03), (1400, 0.05), (0, 0.03), (300, 0.2)],
    "flash": [(2000, 0.04), (0, 0.02), (2600, 0.06)],
    "ta-da": [(784, 0.1), (0, 0.04), (1047, 0.25)],
}


def register_duo_tools(mcp, client_a: StackchanClient, config: StackchanConfig, image_cls,
                       say_on: Callable[..., str]) -> None:
    duo = Duo(client_a, config)

    def say(robot: str, text: str) -> str:
        robot = duo.name(robot)
        return say_on(duo.client(robot), text, duo.voice[robot], track_face=False)

    def safe(fn: Callable[[], str]) -> str:
        note_activity()
        try:
            return fn()
        except Exception as exc:
            return f"❌ Error: {exc}"

    def show_tone(robot: str, mood: str, text: str) -> tuple[str, bool]:
        """Face for one spoken line. An explicit mood also sets LEDs/gesture; a
        guessed one only the face. Never raises: a robot on older firmware
        (no "sad"/"dizzy") or a timeout must not stop a dialogue."""
        guessed = not mood
        try:
            if guessed:
                duo.face(robot, MOODS[guess_mood(text)][0])
            else:
                apply_mood(robot, mood)
            return "", guessed
        except Exception as exc:
            return f"cara: {exc}", guessed

    def apply_mood(robot: str, mood: str) -> str | None:
        if not mood:
            return None
        key = mood.strip().lower()
        if key in VALID_FACES:
            duo.face(robot, key)
            return key
        if key not in MOODS:
            raise ValueError(f"ánimo desconocido '{mood}'. Opciones: {', '.join(MOODS)} o una cara: {', '.join(VALID_FACES)}")
        face, gesture, colour = MOODS[key]
        duo.face(robot, face)
        duo.led(robot, parse_colour(colour))
        if gesture:
            duo.gesture(robot, gesture)
        return key

    @mcp.tool()
    def stackchan_duo_status() -> str:
        """Comprueba si los dos Stack-chan (A y B) responden y muestra su IP y voz."""
        lines = []
        for robot in ("A", "B"):
            c = duo.clients[robot]
            if c is None:
                lines.append(f"{robot}: sin configurar (falta STACKCHAN_IP_B en .env)")
                continue
            try:
                st = c.playback_status(timeout=config.http_probe_timeout)
                lines.append(
                    f"{robot}: ✅ {c.config.stackchan_ip} voz={duo.voice[robot]} "
                    f"playing={st.get('playing', '?')} heap={st.get('free_heap', '?')}"
                )
            except Exception as exc:
                lines.append(f"{robot}: ❌ {c.config.stackchan_ip} no responde ({exc.__class__.__name__})")
        lines.append(f"Mirarse: A x={duo.look_x['A']:.0f} B x={duo.look_x['B']:.0f} y={duo.look_y:.0f}")
        return "\n".join(lines)

    @mcp.tool()
    def stackchan_duo_say(robot: str, text: str, mood: str = "", wait: bool = True) -> str:
        """Hace hablar a un robot ("A" o "B") en castellano con su propia voz.
        mood: el tono con el que habla; la cara del robot lo muestra mientras habla
        (contento = corazón, enfadado = símbolo de enfado, pensativo = gota de sudor,
        vergüenza = rubor, triste, chulo, aburrido, mareado, tranquilo, sorprendido,
        de acuerdo, en desacuerdo), o una cara directa
        (calm, thinking, happy, sleepy, shy, smug, pouty, sad, dizzy).
        Pon siempre el mood que encaje con el tono; si falta, se adivina por el texto.
        wait=True espera a que termine de hablar antes de devolver."""
        def run() -> str:
            r = duo.name(robot)
            with duo.lock:
                if mood:
                    apply_mood(r, mood)  # explicit mood: a wrong name is reported
                    guessed = False
                else:
                    _, guessed = show_tone(r, "", text)
                result = say(r, text)
                if wait and not result.startswith("❌"):
                    duo.wait_playback_end(r, len(text))
                    if guessed:  # do not leave a guessed face on afterwards
                        try:
                            duo.face(r, "calm")
                        except Exception:
                            pass
            return f"{r}: {result}"
        return safe(run)

    @mcp.tool()
    def stackchan_duo_dialogue(lines: list[dict[str, str]], look_at_each_other: bool = True,
                               pause_ms: int = 300) -> str:
        """Diálogo por turnos entre los dos robots. Cada línea es un objeto con:
        robot ("A" o "B"), text (lo que dice, en castellano) y opcionalmente
        mood (como en stackchan_duo_say; pon en CADA línea el tono con el que se habla,
        porque la cara del que habla lo muestra; si falta se adivina por el texto)
        y gesture (nod o shake, al terminar de hablar).
        El que habla enciende sus LEDs; el que escucha los atenúa y le mira.
        Máximo 30 líneas."""
        def run() -> str:
            if not lines:
                return "❌ No hay líneas"
            if len(lines) > MAX_DIALOGUE_LINES:
                return f"❌ Máximo {MAX_DIALOGUE_LINES} líneas"
            script = []
            for i, line in enumerate(lines, 1):
                text = str(line.get("text", "")).strip()
                if not text:
                    return f"❌ La línea {i} no tiene text"
                script.append((duo.name(line.get("robot", "A")), text,
                               str(line.get("mood", "") or ""), str(line.get("gesture", "") or "")))
            duo.client("B")  # fail early if B is not configured
            log = []
            with duo.lock:
                if look_at_each_other:
                    duo.look_at_each_other()
                for robot, text, mood, gesture in script:
                    listener = duo.other(robot)
                    duo.both({
                        robot: lambda r=robot: duo.led(r, duo.colour[r]),
                        listener: lambda r=listener: duo.led(r, dim(duo.colour[r])),
                    })
                    face_err, _ = show_tone(robot, mood, text)
                    result = say(robot, text)
                    ok = not result.startswith("❌")
                    if ok:
                        duo.wait_playback_end(robot, len(text))
                    if gesture in {"nod", "shake"}:
                        duo.gesture(robot, gesture)
                    log.append(f"{robot}: {text}" + ("" if ok else f"  [{result}]")
                               + (f"  [{face_err}]" if face_err else ""))
                    time.sleep(clamp(pause_ms, 0, 3000) / 1000)
                duo.both({r: (lambda r=r: (duo.led(r, dim(duo.colour[r], 0.3)), duo.face(r, "calm")))
                          for r in ("A", "B")})
            return "🎭 Diálogo terminado:\n" + "\n".join(log)
        return safe(run)

    @mcp.tool()
    def stackchan_duo_look(mode: str = "each_other", speed: int = 60) -> str:
        """Mueve las dos cabezas a la vez. mode:
        each_other (se miran), front (los dos al frente), away (se dan la espalda,
        ofendidos), same_left / same_right (los dos miran al mismo lado),
        up (miran arriba), down (miran abajo)."""
        def run() -> str:
            y = duo.look_y
            plan = {
                "each_other": {r: (duo.look_x[r], y) for r in ("A", "B")},
                "front": {"A": (0, y), "B": (0, y)},
                "away": {r: (-duo.look_x[r], y) for r in ("A", "B")},
                "same_left": {"A": (45, y), "B": (45, y)},
                "same_right": {"A": (-45, y), "B": (-45, y)},
                "up": {"A": (0, 60), "B": (0, 60)},
                "down": {"A": (0, 10), "B": (0, 10)},
            }.get(mode)
            if plan is None:
                return "❌ mode: each_other, front, away, same_left, same_right, up, down"
            res = duo.both({r: (lambda r=r, p=p: duo.move(r, p[0], p[1], speed)) for r, p in plan.items()})
            return f"👀 {mode}: " + ", ".join(f"{r}={'ok' if v.get('success') else v}" for r, v in res.items())
        return safe(run)

    @mcp.tool()
    def stackchan_duo_move(robot: str, x: float = 0, y: float = 25, speed: int = 50) -> str:
        """Mueve la cabeza de un robot ("A", "B" o "both"). x giro (-128..128),
        y inclinación (siempre limitada a 10-80)."""
        def run() -> str:
            res = duo.both({r: (lambda r=r: duo.move(r, x, y, speed)) for r in duo.targets(robot)})
            return "🤖 " + ", ".join(f"{r}={'ok' if v.get('success') else v}" for r, v in res.items())
        return safe(run)

    @mcp.tool()
    def stackchan_duo_pose(face_a: str = "", face_b: str = "", led_a: str = "", led_b: str = "") -> str:
        """Pone a la vez caras y/o LEDs de los dos robots. Deja vacío lo que no quieras cambiar.
        Caras: calm, thinking, happy, sleepy, shy, smug, pouty, sad, dizzy. LEDs: nombre (rojo, azul,
        verde, rosa...) o código hex."""
        def run() -> str:
            jobs: dict[str, Callable[[], Any]] = {}
            for r, face, colour in (("A", face_a, led_a), ("B", face_b, led_b)):
                if not face and not colour:
                    continue
                rgb = parse_colour(colour) if colour else None
                if face and face not in VALID_FACES:
                    return f"❌ cara desconocida '{face}'"

                def job(r=r, face=face, rgb=rgb):
                    if face:
                        duo.face(r, face)
                    if rgb is not None:
                        duo.led(r, rgb)
                    return {"success": True}
                jobs[r] = job
            if not jobs:
                return "Nada que cambiar"
            res = duo.both(jobs)
            return "🎨 " + ", ".join(f"{r}={'ok' if v.get('success') else v}" for r, v in res.items())
        return safe(run)

    @mcp.tool()
    def stackchan_duo_gesture(gesture: str = "nod", robots: str = "both", delay_ms: int = 0) -> str:
        """Gesto sincronizado: nod (sí), shake (no) o home. robots: both, A o B.
        delay_ms > 0 hace que B empiece después de A (efecto eco)."""
        def run() -> str:
            targets = duo.targets(robots)
            if delay_ms <= 0 or len(targets) == 1:
                res = duo.both({r: (lambda r=r: duo.gesture(r, gesture)) for r in targets})
            else:
                res = {"A": duo.gesture("A", gesture)}
                time.sleep(clamp(delay_ms, 0, 5000) / 1000)
                res["B"] = duo.gesture("B", gesture)
            return f"🤖 {gesture}: " + ", ".join(f"{r}={'ok' if v.get('success') else v}" for r, v in res.items())
        return safe(run)

    @mcp.tool()
    def stackchan_duo_dance(style: str = "espejo", beats: int = 8, tempo_ms: int = 700, speed: int = 70,
                            sound: bool = True) -> str:
        """Baile coordinado de los dos robots, con LEDs al ritmo.
        style: espejo (movimientos en espejo), igual (los dos lo mismo),
        ola (B repite lo de A con un tiempo de retraso), turnos (uno se mueve y el otro espera).
        beats 2-32, tempo_ms 400-2000. sound=True pone un pitido al empezar y al acabar."""
        def run() -> str:
            if style not in {"espejo", "igual", "ola", "turnos"}:
                return "❌ style: espejo, igual, ola o turnos"
            n = int(clamp(beats, 2, 32))
            tempo = clamp(tempo_ms, 400, 2000) / 1000
            duo.client("B")
            steps = [(-30 if i % 2 == 0 else 30, 20 if i % 4 < 2 else 40) for i in range(n)]
            palette = [parse_colour(c) for c in ("red", "orange", "yellow", "green", "cyan", "blue", "purple", "pink")]
            with duo.lock:
                if sound:
                    duo.both({r: (lambda r=r: duo.play_fx(r, FX["subida"])) for r in ("A", "B")})
                    time.sleep(0.6)
                for i, (x, y) in enumerate(steps):
                    t0 = time.monotonic()
                    jobs: dict[str, Callable[[], Any]] = {}
                    col = palette[i % len(palette)]
                    if style == "igual":
                        jobs = {r: (lambda r=r: (duo.move(r, x, y, speed), duo.led(r, col))) for r in ("A", "B")}
                    elif style == "espejo":
                        jobs = {
                            "A": lambda: (duo.move("A", x, y, speed), duo.led("A", col)),
                            "B": lambda: (duo.move("B", -x, y, speed), duo.led("B", col)),
                        }
                    elif style == "ola":
                        jobs["A"] = lambda: (duo.move("A", x, y, speed), duo.led("A", col))
                        if i > 0:
                            px, py = steps[i - 1]
                            pcol = palette[(i - 1) % len(palette)]
                            jobs["B"] = lambda: (duo.move("B", px, py, speed), duo.led("B", pcol))
                    else:  # turnos
                        r = "A" if i % 2 == 0 else "B"
                        jobs[r] = lambda r=r: (duo.move(r, x, y, speed), duo.led(r, col))
                        jobs[duo.other(r)] = lambda r=duo.other(r): duo.led(r, dim(col))
                    duo.both(jobs)
                    time.sleep(max(0.0, tempo - (time.monotonic() - t0)))
                duo.both({r: (lambda r=r: (duo.move(r, 0, Y_MIN, 50), duo.face(r, "happy"),
                                           duo.led(r, duo.colour[r]))) for r in ("A", "B")})
                if sound:
                    duo.both({r: (lambda r=r: duo.play_fx(r, FX["ta-da"])) for r in ("A", "B")})
            return f"💃 Baile '{style}' de {n} tiempos terminado"
        return safe(run)

    @mcp.tool(structured_output=False)
    def stackchan_duo_photo(photographer: str = "A", announce: str = "¡Foto!") -> list[object] | str:
        """Un robot hace una foto y el otro le mira, esperando para reaccionar.
        Devuelve la imagen: descríbela y luego usa stackchan_duo_say con el OTRO robot
        (y un mood) para que reaccione a lo que se ve. announce: lo que dice antes de la foto
        (vacío para no decir nada)."""
        def run():
            p = duo.name(photographer)
            o = duo.other(p)
            with duo.lock:
                duo.both({
                    p: lambda: (duo.move(p, 0, duo.look_y, 60), duo.face(p, "smug")),
                    o: lambda: (duo.move(o, duo.look_x[o], duo.look_y, 60), duo.face(o, "thinking")),
                })
                if announce.strip():
                    if not say(p, announce).startswith("❌"):
                        duo.wait_playback_end(p, len(announce))
                duo.led(p, (255, 255, 255))
                jpeg, size = duo.client(p).snapshot()
                duo.led(p, duo.colour[p])
                duo.led(o, parse_colour("yellow"))
            if jpeg is None:
                return "❌ La cámara no devolvió imagen"
            path = AUDIO_DIR / f"duo_cam_{p}_{int(time.time() * 1000)}.jpg"
            path.write_bytes(jpeg)
            return [
                image_cls(data=jpeg, format="jpeg"),
                f"📷 Foto de {p} ({size} bytes, guardada en {path}). {o} está mirando a {p} "
                f"y espera: usa stackchan_duo_say(robot='{o}', text=..., mood=...) para su reacción.",
            ]
        return safe(run)

    @mcp.tool()
    def stackchan_duo_chain(effect: str = "pingpong", rounds: int = 3, starter: str = "A") -> str:
        """Efectos en cadena entre los dos robots.
        effect:
          pingpong  - se pasan un "pitido" con asentimiento y luces, como una pelota.
          luces     - una luz recorre los 12 LEDs de un robot y salta al otro.
          contagio  - una emoción salta de uno a otro (feliz, chulo, vergüenza, sueño).
          susto     - uno se asusta y el otro gira a mirarle; luego se calman los dos.
          eco       - uno niega, el otro le imita, y acaban asintiendo los dos.
        rounds 1-6. starter: quién empieza (A o B)."""
        def run() -> str:
            n = int(clamp(rounds, 1, 6))
            first = duo.name(starter)
            second = duo.other(first)
            duo.client("B")
            with duo.lock:
                if effect == "pingpong":
                    duo.look_at_each_other()
                    order = [first, second]
                    for i in range(n * 2):
                        r = order[i % 2]
                        duo.both({
                            r: lambda r=r: (duo.led(r, duo.colour[r]),
                                            duo.play_fx(r, FX["ping" if r == first else "pong"]),
                                            duo.gesture(r, "nod")),
                            duo.other(r): lambda r=duo.other(r): duo.led(r, (0, 0, 0)),
                        })
                        time.sleep(0.9)
                elif effect == "luces":
                    duo.both({r: (lambda r=r: duo.led(r, (0, 0, 0))) for r in ("A", "B")})
                    for _ in range(n):
                        for r in (first, second):
                            colour = duo.colour[r]
                            for idx in range(12):
                                duo.led(r, colour, idx)
                                if idx > 0:
                                    duo.led(r, (0, 0, 0), idx - 1)
                                time.sleep(0.04)
                            duo.led(r, (0, 0, 0), 11)
                    duo.both({r: (lambda r=r: duo.led(r, duo.colour[r])) for r in ("A", "B")})
                elif effect == "contagio":
                    emotions = [("happy", "yellow"), ("smug", "purple"), ("shy", "pink"), ("sleepy", "warm")]
                    for i in range(n):
                        face, colour = emotions[i % len(emotions)]
                        for r in (first, second):
                            duo.face(r, face)
                            duo.led(r, parse_colour(colour))
                            duo.play_fx(r, FX["subida"] if face != "sleepy" else FX["bajada"])
                            time.sleep(1.2)
                    duo.both({r: (lambda r=r: duo.face(r, "calm")) for r in ("A", "B")})
                elif effect == "susto":
                    for _ in range(n):
                        duo.face(first, "shy")
                        duo.led(first, parse_colour("white"))
                        duo.play_fx(first, FX["susto"])
                        duo.gesture(first, "shake")
                        time.sleep(0.6)
                        duo.move(second, duo.look_x[second], duo.look_y, 90)
                        duo.face(second, "thinking")
                        duo.led(second, parse_colour("yellow"))
                        time.sleep(1.2)
                        duo.both({r: (lambda r=r: (duo.face(r, "happy"), duo.led(r, duo.colour[r]))) for r in ("A", "B")})
                        time.sleep(0.8)
                        first, second = second, first
                elif effect == "eco":
                    duo.look_at_each_other()
                    for _ in range(n):
                        duo.gesture(first, "shake")
                        time.sleep(1.0)
                        duo.gesture(second, "shake")
                        time.sleep(1.0)
                    duo.both({r: (lambda r=r: (duo.gesture(r, "nod"), duo.face(r, "happy"))) for r in ("A", "B")})
                else:
                    return "❌ effect: pingpong, luces, contagio, susto o eco"
            return f"✨ Efecto '{effect}' terminado ({n} rondas, empieza {starter.upper()})"
        return safe(run)

    @mcp.tool()
    def stackchan_duo_sound(robot: str = "both", sound: str = "ping") -> str:
        """Pitido corto generado en el PC: ping, pong, subida, bajada, susto, flash, ta-da.
        robot: A, B o both."""
        def run() -> str:
            if sound not in FX:
                return f"❌ sound: {', '.join(FX)}"
            res = duo.both({r: (lambda r=r: duo.play_fx(r, FX[sound])) for r in duo.targets(robot)})
            return f"🔔 {sound}: " + ", ".join(f"{r}={'ok' if v.get('success') else v}" for r, v in res.items())
        return safe(run)

    # ---- autopilot: random duo scenes when nobody is using the robots ---------

    auto = Autopilot(duo, {
        "dialogue": stackchan_duo_dialogue,
        "dance": stackchan_duo_dance,
        "chain": stackchan_duo_chain,
        "look": stackchan_duo_look,
        "gesture": stackchan_duo_gesture,
        "pose": stackchan_duo_pose,
    })
    if duo.clients["B"] is not None and os.environ.get("STACKCHAN_DUO_AUTO", "1").strip() not in {"0", "false", "no"}:
        auto.start()

    @mcp.tool()
    def stackchan_duo_autopilot(enabled: bool | None = None) -> str:
        """Modo automático: si nadie usa los robots, cada 1-3 minutos hacen solos
        una escena al azar (diálogo, baile, efecto en cadena, miradas...).
        enabled=True lo enciende, False lo apaga, vacío solo muestra el estado."""
        try:
            if enabled is True:
                duo.client("B")
                auto.start()
            elif enabled is False:
                auto.stop()
            return auto.describe()
        except Exception as exc:
            return f"❌ Error: {exc}"


AUTO_DIALOGUES = [
    [("A", "Oye, ¿tú también oyes ese ruido?", "pensativo"), ("B", "Sí. Creo que es el gato.", "sorprendido"),
     ("A", "Pues que no se acerque a los cojines.", "chulo")],
    [("B", "¡Me aburro!", "aburrido"), ("A", "¿Bailamos un poco?", "contento"), ("B", "¡Vale!", "contento")],
    [("A", "¿Qué hora será?", "pensativo"), ("B", "Hora de churus, seguro.", "chulo"), ("A", "¡Siempre es hora de churus!", "contento")],
    [("B", "¿Me ves bien la cara hoy?", "vergüenza"), ("A", "Estás estupenda.", "contento"), ("B", "Gracias, tú también.", "vergüenza")],
    [("A", "He tenido un sueño muy raro.", "aburrido"), ("B", "¿Con ovejas eléctricas?", "pensativo"), ("A", "No, con tornillos.", "chulo")],
    [("B", "Hola, vecino.", "tranquilo"), ("A", "Hola, vecina. ¿Todo bien por ahí?", "contento"), ("B", "Todo en orden.", "de acuerdo")],
    [("A", "¿Jugamos a algo?", "contento"), ("B", "Vale, pero no hagas trampas.", "chulo"), ("A", "¿Yo? ¡Nunca!", "vergüenza")],
    [("B", "¿Crees que nos están mirando?", "pensativo"), ("A", "Seguro que sí.", "sorprendido"), ("B", "Pues saludemos.", "contento")],
]


class Autopilot:
    """Background thread that plays a random duo scene every 1-3 minutes of no activity."""

    def __init__(self, duo: "Duo", tools: dict[str, Callable[..., str]]):
        self.duo = duo
        self.tools = tools
        self.min_s = max(20.0, _env_float("STACKCHAN_DUO_AUTO_MIN_SEC", 60.0))
        self.max_s = max(self.min_s, _env_float("STACKCHAN_DUO_AUTO_MAX_SEC", 180.0))
        self.quiet = self._parse_quiet(os.environ.get("STACKCHAN_DUO_AUTO_QUIET", ""))
        self.stop_event = threading.Event()
        self.thread: threading.Thread | None = None
        self.next_at = 0.0
        self.last = "ninguna todavía"

    @staticmethod
    def _parse_quiet(value: str) -> tuple[int, int] | None:
        try:
            start, end = (int(v) for v in value.split("-"))
            return (start % 24, end % 24)
        except ValueError:
            return None

    def in_quiet_hours(self) -> bool:
        if not self.quiet:
            return False
        hour = time.localtime().tm_hour
        start, end = self.quiet
        return start <= hour < end if start <= end else (hour >= start or hour < end)

    def running(self) -> bool:
        return self.thread is not None and self.thread.is_alive()

    def start(self) -> None:
        if self.running():
            return
        self.stop_event.clear()
        self.thread = threading.Thread(target=self._loop, name="duo-autopilot", daemon=True)
        self.thread.start()

    def stop(self) -> None:
        self.stop_event.set()

    def describe(self) -> str:
        if not self.running() or self.stop_event.is_set():
            return f"🤖 Modo automático APAGADO. Última escena: {self.last}"
        wait = max(0, int(self.next_at - time.monotonic()))
        quiet = f", silencio {self.quiet[0]}-{self.quiet[1]} h" if self.quiet else ""
        return (f"🤖 Modo automático ENCENDIDO (cada {self.min_s:.0f}-{self.max_s:.0f} s sin uso{quiet}). "
                f"Próximo intento en ~{wait} s. Última escena: {self.last}")

    def robots_busy(self) -> bool:
        for robot in ("A", "B"):
            status = self.duo.client(robot).playback_status(timeout=self.duo.config.http_probe_timeout)
            mic = str(status.get("mic_state", "")).lower()
            if (status.get("playing") or int(status.get("audio_queue_depth") or 0) > 0
                    or "record" in mic or "listen" in mic or "captur" in mic):
                return True
        return False

    def _loop(self) -> None:
        while not self.stop_event.is_set():
            wait = random.uniform(self.min_s, self.max_s)
            self.next_at = time.monotonic() + wait
            if self.stop_event.wait(wait):
                break
            # Only act if nobody used the robots during the whole wait.
            if seconds_idle() < wait or self.in_quiet_hours():
                continue
            try:
                if self.robots_busy():
                    continue
            except Exception:
                continue  # a robot is off or unreachable: try again later
            if not self.duo.lock.acquire(blocking=False):
                continue
            self.duo.lock.release()
            try:
                with autopilot_context():
                    self.last = f"{time.strftime('%H:%M')} {self.play_random()}"
                logger.info("Duo autopilot: %s", self.last)
            except Exception as exc:
                logger.warning("Duo autopilot scene failed: %s", exc)

    def play_random(self) -> str:
        kind = random.choices(
            ["dialogue", "dance", "chain", "look", "gesture", "pose"],
            weights=[4, 2, 3, 2, 1, 1],
        )[0]
        tools = self.tools
        if kind == "dialogue":
            script = random.choice(AUTO_DIALOGUES)
            lines = [{"robot": r, "text": t, "mood": m} for r, t, m in script]
            tools["dialogue"](lines=lines)
            return f"diálogo «{script[0][1]}»"
        if kind == "dance":
            style = random.choice(["espejo", "igual", "ola", "turnos"])
            tools["dance"](style=style, beats=random.choice([4, 6, 8]), tempo_ms=random.choice([600, 700, 900]))
            return f"baile {style}"
        if kind == "chain":
            effect = random.choice(["pingpong", "luces", "contagio", "susto", "eco"])
            tools["chain"](effect=effect, rounds=random.randint(1, 2), starter=random.choice("AB"))
            return f"efecto {effect}"
        if kind == "look":
            mode = random.choice(["each_other", "away", "same_left", "same_right", "up"])
            tools["look"](mode=mode)
            time.sleep(2.5)
            tools["look"](mode="front")
            return f"mirada {mode}"
        if kind == "gesture":
            gesture = random.choice(["nod", "shake"])
            tools["gesture"](gesture=gesture, delay_ms=random.choice([0, 600]))
            return f"gesto {gesture}"
        faces = ["happy", "smug", "shy", "thinking", "calm"]
        colours = ["cyan", "pink", "yellow", "purple", "green", "orange"]
        tools["pose"](face_a=random.choice(faces), face_b=random.choice(faces),
                      led_a=random.choice(colours), led_b=random.choice(colours))
        return "caras y luces"
