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
  STACKCHAN_IR_FACE_OFFSET="180"         degrees between the IR window (back of the head) and the face
  (LED colours are fixed since 24-dic: David blue, Leti pink; STACKCHAN_DUO_LED_A/B are ignored)
  STACKCHAN_DUO_AUTO="1"                 autopilot on at start (0 = off)
  STACKCHAN_DUO_AUTO_MIN_SEC="60"        autopilot waits a random time between
  STACKCHAN_DUO_AUTO_MAX_SEC="180"       these two values of no activity
  STACKCHAN_DUO_AUTO_QUIET="23-8"        hours with no noise of their own; they still obey orders ("" = never)
  STACKCHAN_VOICE_COMMANDS="1"           spoken orders ("David, baila"), see voice_commands.py

Hard rule of this project: tilt (Y) is always clamped to 10-80 degrees.
"""

from __future__ import annotations

import array
import contextlib
import faulthandler
import functools
import json
import logging
import math
import os
import random
import re
import struct
import sys
import tempfile
import threading
import time
import traceback
import uuid
import wave
from concurrent.futures import Future, ThreadPoolExecutor
from dataclasses import replace
from pathlib import Path
from typing import Any, Callable

import requests

from . import audio_processing, heard_log
from .absurd_dialogues import ABSURD_DIALOGUES
from .activity import (autopilot_context, is_autopilot_thread, note_activity, person_busy,
                       pid_alive as _pid_alive, seconds_idle, tool_in_use)
from .air_watch import AirWatch
from .audio_server import AUDIO_DIR, audio_url, start_audio_server
from .birthday import Birthday
from .cats import CatWatch, register_cats
from .claude_state import ClaudeWatch
from .dance_shows import SHOW_TEXTS, SHOWS, Cue, beeps_allowed
from .dances import (RANDOM_DANCES, DanceButtons, DancePlayer, DanceStopped, heads_lock, make_dance, one_figure,
                     order_time, parse_figure, show_state, wait_or_stop)
from .end_faces import HOLD_S as FINAL_FACES_S
from .end_faces import after_joke, hold_in_background, put_faces
from .humor import CARESS_SETTLE_S, REMARK_MIN_INTERVAL, Humor
from .games import Games, register_games
from .joke_week import JokeCheck, WeekJokes
from .listening import capture_ready_recording
from .memories import MemoryStore, is_delicate, listing, memory_dialogue, recall_text
from .morning import Morning
from .morse import Morse, register_morse
from .music_ear import MusicEar, register_music
from .navidad import SCENE_WEIGHT as NAVIDAD_WEIGHT, Navidad, duo_colours
from .news import (DEFAULT_NEWS_RSS, fetch_all_headlines, fetch_random_headline, normalize,
                   parse_answer, remember_told)
from .notices import Notices, register_notices
from .phone_voice import PhoneVoice
from .photo_talk import PhotoTalk
from .radio import set_dance_buttons
from .ready_phrases import ReadyPhrases
from .robot_games import RobotGames
from .stackchan_client import StackchanClient
from .stackchan_config import PCM_SAMPLE_RATE, VALID_FACES, StackchanConfig
from .voice_commands import Order, VoiceListener, find_name, has_s_sound, is_echo, names_a_robot, time_in_words, voice_log, whisper_hint
from .voice_inbox import append_event
from .weather_offer import WeatherOffer

logger = logging.getLogger(__name__)

X_MIN, X_MAX = -128.0, 128.0
# Servo safety: a single move bigger than GLIDE_JUMP_DEG becomes a smoothstep
# glide in small steps (like the firmware boot glide): GLIDE_AVG_DPS on
# average, 1.5x that at the fastest point. The face-to-face half turn after
# the infrared search uses the slower GLIDE_FACE_DPS.
GLIDE_JUMP_DEG = 60.0
GLIDE_AVG_DPS = 20.0   # peak 30 deg/s
GLIDE_FACE_DPS = 12.0  # peak 18 deg/s
GLIDE_STEP_S = 0.1
POS_FRESH_S = 3.0      # after this long the head may have moved by itself: read it again
GLIDE_STEP_SPEED = 40  # firmware speed for each small step
Y_MIN, Y_MAX = 10.0, 80.0  # docs say 5-85; the person wants a 5 degree margin
MAX_DIALOGUE_LINES = 30
# Dialogue pacing (19-dic, person: "bastante retraso entre que un robot habla y
# el otro le contesta"). TTS_AHEAD lines are generated in advance; the next
# robot gets its /play HANDOFF_MS before the current line ends, because it
# needs ~0.4-0.7 s to download the WAV, stop its mic and start the speaker.
TTS_AHEAD = 3
HANDOFF_MS = int(os.environ.get("STACKCHAN_DUO_HANDOFF_MS", "100") or 0)
IR_MIN_INTERVAL_MS = 500     # firmware clamps beacons to >= 500 ms between frames
MEMORY_MIN_INTERVAL = 2400.0  # they bring up something the person told them at most every 40 min
TITULAR_MIN_INTERVAL = 3600.0  # the "titular" autopilot question at most once an hour
TITULAR_ANSWER_START_S = 8.0   # time to start answering after the question
# (the mic only starts recording after ~0.3 s of continuous voice, so a bare
# "sí" can be too short: the question asks for "sí, por favor")
TITULAR_ANSWER_MAX_S = 15.0    # hard limit until the answer recording is ready
# "Los titulares del día" / "las noticias" / "los cinco principales": the
# top stories in order instead of one at random (person asked 24-dic).
TOP_HEADLINES = 5
TOP_HEADLINES_MAX_BATCHES = 6  # at most 30 stories in a row
MIC_BACK_S = 4.0  # ...and at most this for it to be switched on again
ECHO_DRAIN_MAX_S = 3.0  # after the question, wait at most this for the mic to be idle
LISTEN_LED = (0, 160, 0)  # green while the robot waits for the answer
SPANISH_COUNT = {1: "un", 2: "dos", 3: "tres", 4: "cuatro", 5: "cinco"}
SPANISH_ORDINAL = {1: "Uno", 2: "Dos", 3: "Tres", 4: "Cuatro", 5: "Cinco"}


def wants_top_headlines(text: str) -> bool:
    """True for "cuéntame los titulares del día", "las noticias de hoy",
    "los cinco principales"; False for "dame un titular", "alguna noticia"."""
    text = normalize(text or "")
    return bool(re.search(r"\b(?:titulares|noticias|principales|cinco|5)\b", text))


LATE_ANSWER_S = 60.0  # "David, sí, sí" still answers "¿quieres cinco titulares más?"
MORE_HEADLINES_S = 30 * 60  # "dame cinco titulares más" goes on from the last batch


def wants_more_headlines(text: str) -> bool:
    """"dame cinco titulares más", "más noticias", "otros cinco titulares"."""
    text = normalize(text or "")
    news = re.search(r"\b(?:titular\w*|noticia\w*)\b", text)
    return bool(news and re.search(r"\b(?:mas|otros|otras|siguientes)\b", text))


# Hint for Whisper while it waits for "sí, sí" / "no, no" (23-dic).
TITULAR_ANSWER_HINT = "Sí, sí. No, no."
TITULAR_CHECK_HINT = "No, no. Sí, sí."  # the other way round, to check it (see sure_answer)


def parse_titular_answer(transcript: str) -> str | None:
    """"yes", "no" or None for the answer to "¿Quieres un titular?".
    The person is asked to say the word twice, so "sí, sí" / "no, no" decide
    first; a lone word only counts in a short answer (≤ 3 words), so a "no" in
    the middle of a garbled phrase is not taken as a no (23-dic)."""
    text = normalize(transcript or "")
    if not text:
        return None
    yes = re.search(r"\bsi\s+si\b", text)
    no = re.search(r"\bno\s+no\b", text)
    if yes and not no:
        return "yes"
    if no and not yes:
        return "no"
    if yes and no:
        return "yes" if yes.start() < no.start() else "no"
    if len(text.split()) <= 3 and parse_answer(text) is not None:
        return parse_answer(text)
    # Other phrases (24-dic: «Cuéntame un titular de ahí...», «No estamos un
    # titular de hoy. Sí.»): a clear refusal says no; asking for it or a "sí"
    # says yes; a lone "no" inside a garbled phrase still decides nothing.
    if re.search(r"\b(?:no quiero|no gracias|ahora no|hoy no|dejalo|luego|otro rato|no me cuentes)\b", text):
        return "no"
    if re.search(r"\b(?:si|vale|venga|claro|dale|dame|cuentame|cuentamelo|dime|titular\w*|noticia\w*|por favor)\b", text):
        return "yes"
    return None

# Each robot's own LED colour (person's rule, 24-dic): David blue, Leti pink.
OWN_COLOURS = {"A": (0, 0, 255), "B": (255, 60, 150)}
OWN_RESEND_S = 600.0  # send it again now and then (robot restarted, new firmware)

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


# Animated LED effects in the firmware (19-dic). Spanish names accepted.
LED_EFFECTS = {
    "breathe": "breathe", "respirar": "breathe", "respira": "breathe", "parpadeo": "breathe",
    "wave": "wave", "ola": "wave",
    "rainbow": "rainbow", "arcoiris": "rainbow", "arcoíris": "rainbow", "arco": "rainbow",
    "random": "random", "aleatorio": "random", "fiesta": "random",
    "none": "none", "parar": "none", "ninguno": "none",
}
LED_EFFECT_LABELS = {"breathe": "respirar", "wave": "ola", "rainbow": "arcoíris girando",
                     "random": "aleatorio", "none": "sin efecto"}


def parse_led_spec(spec: str) -> tuple[str | None, tuple[int, int, int] | None]:
    """'azul' -> (None, rgb); 'ola', 'ola azul', 'respirar:rosa', 'aleatorio'
    -> (effect, rgb or None)."""
    words = [w for w in re.split(r"[\s:,/+]+", (spec or "").strip().lower()) if w]
    if words and words[0] in LED_EFFECTS:
        rest = " ".join(words[2:] if words[0] == "arco" and words[1:2] == ["iris"] else words[1:])
        return LED_EFFECTS[words[0]], (parse_colour(rest) if rest else None)
    return None, parse_colour(spec)


def dim(rgb: tuple[int, int, int], factor: float = 0.15) -> tuple[int, int, int]:
    return tuple(int(c * factor) for c in rgb)  # type: ignore[return-value]


def _env_float(name: str, default: float) -> float:
    try:
        return float(os.environ.get(name, default))
    except ValueError:
        return default


# What the person calls each robot: A has the male voice, B the female one.
# 25-dic: David and Leti (24-dic: Claudio and Claudia, too alike to tell apart by
# ear; before that A was Claude, which is now only the AI).
ROBOT_NAMES = {
    "A": os.environ.get("STACKCHAN_DUO_NAME_A", "David").strip() or "David",
    "B": os.environ.get("STACKCHAN_DUO_NAME_B", "Leti").strip() or "Leti",
}


def robot_label(robot: str) -> str:
    """"David (A)" / "Leti (B)" for status texts."""
    return f"{ROBOT_NAMES[robot]} ({robot})"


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
        # Person's rule (24-dic): David's LEDs are blue and Leti's pink,
        # except in dances and choreographies, the green "your turn" and a
        # colour asked for by hand or by voice. Fixed on purpose (no .env).
        self.normal_colour = dict(OWN_COLOURS)
        self._own_sent: dict[str, float] = {}  # robot -> when the own colour was sent
        self.pool = ThreadPoolExecutor(max_workers=4, thread_name_prefix="duo")
        # TTS of upcoming dialogue lines, apart from self.pool so several lines
        # generating at once never hold up LEDs/faces/heads.
        self.tts_pool = ThreadPoolExecutor(max_workers=3, thread_name_prefix="duo-tts")
        # Answers made while Whisper still works, in case they are asked for (1-ene).
        self.guess_pool = ThreadPoolExecutor(max_workers=2, thread_name_prefix="duo-guess")
        self.lock = threading.Lock()  # one choreography at a time
        self.dancing = False  # then play_fx keeps quiet when beeps_allowed() says so
        # Last commanded head position per robot (None = unknown: read it).
        self.pos: dict[str, tuple[float, float] | None] = {"A": None, "B": None}
        self.pos_at = {"A": -math.inf, "B": -math.inf}  # when it was known (monotonic)
        self.last_op = ""  # last robot operation started (shown while a scene seems stuck)
        self._mic_retry: threading.Timer | None = None
        self._mic_retry_lock = threading.Lock()

    @property
    def colour(self) -> dict[str, tuple[int, int, int]]:
        """"Speaking" LED colour of each robot (red and green until Reyes)."""
        return duo_colours(self.normal_colour)

    def mark(self, op: str) -> None:
        self.last_op = f"{time.strftime('%H:%M:%S')} {op}"

    # ---- basics -------------------------------------------------------------

    @staticmethod
    def name(robot: str) -> str:
        key = str(robot).strip().upper()
        if key in {"A", "1", "CLAUDIO", "CLAUDE", ROBOT_NAMES["A"].upper()}:  # its names until 25-dic
            return "A"
        if key in {"B", "2", "CLAUDIA", ROBOT_NAMES["B"].upper()}:
            return "B"
        raise ValueError(f"robot debe ser 'A' ({ROBOT_NAMES['A']}) o 'B' ({ROBOT_NAMES['B']})")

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
        names = f"{ROBOT_NAMES['A']} y {ROBOT_NAMES['B']}".lower()
        if value in {"both", "ambos", "los dos", "ab", "a+b", "", names}:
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

    def position(self, robot: str) -> tuple[float, float] | None:
        """Where the head is: the last command if recent, or the robot's own
        reading (a gesture, a button in /status or its idle wander moves the
        head without us). None = unknown."""
        known = self.pos.get(robot)
        if known is not None and time.monotonic() - self.pos_at[robot] < POS_FRESH_S:
            return known
        client = self.client(robot)
        try:
            # Live servo reading (0.1 degree units). /status.json only refreshes
            # its servo cache while it is being polled, so it can be stale.
            servo = client.request("get", f"{client.base_url}/servo/status",
                                   timeout=self.config.http_status_timeout).json()
            yaw = servo["yaw"]
            pitch = servo["pitch"]
            if not (yaw.get("ok") and pitch.get("ok")):
                return None
            yaw_raw, pitch_raw = int(yaw["position"]), int(pitch["position"])
            # A failed UART read gives -1 -> -1280 / 0 or 900: not trusted.
            if not (-1280 < yaw_raw < 1280 and 0 <= pitch_raw < 900):
                return None
            known = (yaw_raw / 10.0, pitch_raw / 10.0)
        except Exception:
            return None
        self.pos[robot] = known
        self.pos_at[robot] = time.monotonic()
        return known

    def locate(self, one_is_enough: bool = False) -> set[str]:
        """Read where both heads really are, or raise: never move from a guess.
        one_is_enough: only raise if neither can be read. Returns the ones that could not."""
        missing: set[str] = set()
        for robot in ("A", "B"):
            self.client(robot)
            self.pos[robot] = None
            for _ in range(2 if one_is_enough else 4):
                if self.position(robot) is not None:
                    break
                time.sleep(0.25)
            else:
                missing.add(robot)
                if not one_is_enough or len(missing) == 2:
                    raise RuntimeError(f"no puedo leer la posición de la cabeza de {ROBOT_NAMES[robot]}")
        return missing

    def _move(self, robot: str, x: float, y: float, speed: int) -> dict:
        self.mark(f"mover {robot}")
        result = self.client(robot).move(x, y, speed)
        self.pos[robot] = (x, y)
        self.pos_at[robot] = time.monotonic()
        return result

    def move(self, robot: str, x: float, y: float, speed: int = 60) -> dict:
        """Move the head; a jump bigger than GLIDE_JUMP_DEG (or from an unknown
        position) becomes a gentle glide instead."""
        x = clamp(x, X_MIN, X_MAX)
        y = clamp(y, Y_MIN, Y_MAX)
        speed = int(clamp(speed, 0, 100))
        start = self.position(robot)
        if start is None or max(abs(x - start[0]), abs(y - start[1])) > GLIDE_JUMP_DEG:
            return self.glide(robot, x, y)
        return self._move(robot, x, y, speed)

    def glide(self, robot: str, x: float, y: float, avg_dps: float = GLIDE_AVG_DPS) -> dict:
        """Smoothstep path in GLIDE_STEP_S steps: soft start and stop, peak
        speed 1.5 x avg_dps. Blocks until the head is there."""
        x = clamp(x, X_MIN, X_MAX)
        y = clamp(y, Y_MIN, Y_MAX)
        start = self.position(robot)
        if start is None:  # cannot read where it is: one slow move
            return self._move(robot, x, y, 10)
        x0, y0 = start
        dist = max(abs(x - x0), abs(y - y0))
        if dist < 1.0:
            return self._move(robot, x, y, GLIDE_STEP_SPEED)
        duration = max(0.5, dist / max(1.0, avg_dps))
        steps = max(2, math.ceil(duration / GLIDE_STEP_S))
        t0 = time.monotonic()
        result: dict = {}
        for i in range(1, steps + 1):
            t = i / steps
            e = t * t * (3 - 2 * t)
            result = self._move(robot, x0 + (x - x0) * e, y0 + (y - y0) * e, GLIDE_STEP_SPEED)
            delay = t0 + i * duration / steps - time.monotonic()
            if delay > 0:
                time.sleep(delay)
        return result

    def send_own_colour(self, robot: str) -> None:
        """Tell the firmware its own colour (it uses it for touch/card glows,
        alarms, boot and effects without a colour) and its name (boot screen, /status). Called before a colour
        is set, because older firmware takes the message as "LEDs off"."""
        robot = self.name(robot)
        now = time.monotonic()
        if now - self._own_sent.get(robot, -math.inf) < OWN_RESEND_S:
            return
        self._own_sent[robot] = now
        try:
            res = self.client(robot).set_led_own(*OWN_COLOURS[robot], name=ROBOT_NAMES[robot])
            if res.get("success") and "own" not in res:
                # Older firmware does not know it. Try again as usual: waiting an
                # hour left David without his name after an update (24-dic).
                logger.debug("%s's firmware does not store its own colour and name", robot)
        except Exception as exc:  # decoration only: never stop a scene for it
            self._own_sent[robot] = now - OWN_RESEND_S + 30.0  # try again in 30 s
            logger.debug("own colour for %s not sent: %s", robot, exc)

    def forget_own_colour(self, robot: str) -> None:
        """The robot was off or restarted: send_own_colour() sends it again now."""
        self._own_sent.pop(robot, None)

    def led(self, robot: str, rgb: tuple[int, int, int], index: int = -1) -> dict:
        self.mark(f"luces {robot}")
        self.send_own_colour(robot)
        return self.client(robot).set_led(*rgb, index)

    def led_fx(self, robot: str, effect: str, rgb: tuple[int, int, int] | None = None,
               seconds: float = 0, period_ms: int = 0) -> dict:
        """Firmware LED animation. A robot on older firmware (no "effect" in
        the answer, LEDs set to black) gets a plain colour instead."""
        self.mark(f"luces {robot}")
        self.send_own_colour(robot)
        client = self.client(robot)
        res = client.set_led_effect(effect, rgb, period_ms, int(max(0.0, seconds) * 1000))
        if res.get("success") and "effect" not in res:
            if effect == "none":
                return client.set_led(*self.colour[robot])
            fallback = rgb or (self.colour[robot] if effect in ("breathe", "wave") else parse_colour("purple"))
            return client.set_led(*fallback)
        return res

    def face(self, robot: str, face: str) -> dict:
        if face not in VALID_FACES:
            raise ValueError(f"cara desconocida '{face}'. Opciones: {', '.join(VALID_FACES)}")
        self.mark(f"cara {robot} {face}")
        return self.client(robot).set_face(face)

    def gesture(self, robot: str, gesture: str, limited: bool = False) -> dict:
        """limited=True (dialogues, autopilot): the firmware skips it if the
        robot made any gesture less than 20 s ago ("cabeza tranquila")."""
        if gesture not in {"nod", "shake", "home"}:
            raise ValueError("gesto debe ser nod, shake o home")
        if gesture == "home":  # firmware home (0, 10) could be a big fast turn: glide there
            return self.glide(robot, 0, Y_MIN)
        try:
            return self.client(robot).gesture(gesture, limited=limited)
        finally:
            self.pos[robot] = None  # the firmware ends a gesture looking to the front

    # ---- mic off while talking (19-dic crackle) ----------------------------
    # A robot whose mic had just been listening (to the other robot or to the
    # person) sometimes crackled for the WHOLE next line: on the CoreS3 the
    # mic and the speaker share the I2S clock pins. With the mic switched off
    # (outing/booth mode) the same line, which crackled every time, sounded
    # clean. So the mics go off for a dialogue and come back after. Booth mode
    # is saved on the robot, so the robots we switched off are written to
    # MIC_PAUSE_FILE and switched back on if a server died in the middle.

    # Both stackchan servers (Claude Desktop starts two) share MIC_PAUSE_FILE:
    # {"A": {"<pid>": count}, ...}. A mic goes off with its first holder and
    # back on only when no live holder is left. 19-dic: with a per-process
    # count, one server switched Leti's mic back on in the middle of the
    # other server's dialogue (serial log), so the crackle came back.

    @contextlib.contextmanager
    def _mic_file_lock(self):
        lock = MIC_PAUSE_FILE.with_name(MIC_PAUSE_FILE.name + ".lock")
        deadline = time.monotonic() + 3.0
        fd = None
        while fd is None:
            try:
                fd = os.open(str(lock), os.O_CREAT | os.O_EXCL | os.O_WRONLY)
            except FileExistsError:
                try:
                    if time.time() - lock.stat().st_mtime > 10:  # holder died
                        lock.unlink()
                        continue
                except OSError:
                    pass
                if time.monotonic() > deadline:
                    break  # go on unlocked rather than block speech
                time.sleep(0.05)
        try:
            yield
        finally:
            if fd is not None:
                os.close(fd)
                try:
                    lock.unlink()
                except OSError:
                    pass

    @staticmethod
    def _mic_holders_load() -> dict[str, dict[str, int]]:
        try:
            data = json.loads(MIC_PAUSE_FILE.read_text(encoding="utf-8"))
        except Exception:
            return {}
        out: dict[str, dict[str, int]] = {}
        for robot, holders in (data.items() if isinstance(data, dict) else []):
            if robot not in ("A", "B"):
                continue
            if not isinstance(holders, dict):  # old format: unknown holder
                out[robot] = {"0": 1}
                continue
            out[robot] = {pid: int(n) for pid, n in holders.items()
                          if str(pid).isdigit() and int(n) > 0}
        return out

    @staticmethod
    def _mic_holders_save(data: dict[str, dict[str, int]]) -> None:
        data = {r: h for r, h in data.items() if h}
        try:
            tmp = MIC_PAUSE_FILE.with_name(f"{MIC_PAUSE_FILE.name}.{os.getpid()}.tmp")
            tmp.write_text(json.dumps(data), encoding="utf-8")
            os.replace(tmp, MIC_PAUSE_FILE)
        except Exception as exc:
            logger.warning("Mic pause file not written: %s", exc)

    @staticmethod
    def _live(holders: dict[str, int]) -> dict[str, int]:
        me = str(os.getpid())
        return {pid: n for pid, n in holders.items() if pid == me or _pid_alive(int(pid))}

    def _pause_mic(self, robot: str) -> bool:
        """Hold the robot's mic off. False (nothing to undo) when the robot is
        missing or the person has it in outing mode themselves."""
        client = self.clients.get(robot)
        if client is None:
            return False
        me = str(os.getpid())
        with self._mic_file_lock():
            data = self._mic_holders_load()
            left_off = bool(data.get(robot))  # we switched it off and could not switch it back on
            holders = self._live(data.get(robot, {}))
            try:
                if not holders:
                    if client.get_booth_mode().get("booth_mode"):
                        if not left_off:
                            return False  # the person's own outing mode
                    elif not client.set_booth_mode(True).get("booth_mode"):
                        return False
            except Exception as exc:
                logger.warning("Mic of %s not paused: %s", robot, exc)
                return False
            holders[me] = holders.get(me, 0) + 1
            data[robot] = holders
            self._mic_holders_save(data)
            return True

    def _resume_mic(self, robot: str) -> None:
        client = self.clients.get(robot)
        me = str(os.getpid())
        with self._mic_file_lock():
            data = self._mic_holders_load()
            holders = self._live(data.get(robot, {}))
            if holders.get(me, 0) > 1:
                holders[me] -= 1
            else:
                holders.pop(me, None)
            if not holders and client is not None:
                try:
                    self._mic_on(client)
                except Exception as exc:  # kept in the file: retried below and at server start
                    logger.warning("Mic of %s not resumed: %s", robot, exc)
                    voice_log(f"{robot}: no he podido volver a encender su micro; lo reintento cada {MIC_RETRY_S:.0f} s")
                    holders = {"0": 1}
                    self._retry_mics_later()
            data[robot] = holders
            self._mic_holders_save(data)

    @staticmethod
    def _mic_on(client: StackchanClient) -> None:
        if client.set_booth_mode(False).get("booth_mode") is not False:
            raise RuntimeError("the robot kept its microphone off")

    def _retry_mics_later(self) -> None:
        """26-dic: Leti missed one resume after a carol and stayed deaf for an
        hour, because it was only tried again when the server started."""
        with self._mic_retry_lock:
            if self._mic_retry is not None and self._mic_retry.is_alive():
                return
            self._mic_retry = threading.Timer(MIC_RETRY_S, self._retry_mics)
            self._mic_retry.daemon = True
            self._mic_retry.start()

    def _retry_mics(self) -> None:
        with self._mic_retry_lock:
            self._mic_retry = None  # this timer is done; a new failure may start another
        self.recover_paused_mics()

    def recover_paused_mics(self) -> None:
        """Mics left off by a server that died or by a robot that did not
        answer: switch them on again."""
        with self._mic_file_lock():
            data = self._mic_holders_load()
            for robot, holders in list(data.items()):
                live = self._live(holders)
                if not live:
                    client = self.clients.get(robot)
                    try:
                        if client is not None:
                            self._mic_on(client)
                            voice_log(f"{robot}: micro encendido otra vez")
                    except Exception as exc:
                        logger.warning("Mic of %s not resumed yet: %s", robot, exc)
                        self._retry_mics_later()
                        continue
                data[robot] = live
            self._mic_holders_save(data)

    @contextlib.contextmanager
    def mics_paused(self, robots: tuple[str, ...] | list[str]):
        """Mics of these robots off for the block (nested and shared between
        both servers)."""
        if not MIC_PAUSE_ENABLED:
            yield
            return
        robots = [r for r in dict.fromkeys(robots)]
        paused: dict[str, Any] = self.both({r: (lambda r=r: self._pause_mic(r)) for r in robots})
        try:
            yield
        finally:
            done = [r for r in robots if paused.get(r) is True]
            if done:
                self.both({r: (lambda r=r: self._resume_mic(r)) for r in done})

    def look_at_each_other(self, speed: int = 60) -> dict[str, Any]:
        return self.both({
            r: (lambda r=r: self.move(r, self.look_x[r], self.look_y, speed)) for r in ("A", "B")
        })

    def wait_playback_end(self, robot: str, text_len: int = 0, max_wait: float | None = None,
                          handoff_at: float | None = None, expected_end: float | None = None) -> bool:
        """Poll the robot until it stops playing. Returns False on timeout.
        handoff_at (time.monotonic()): return then even if it still sounds,
        so the other robot can start downloading its line (dialogues).
        expected_end: when the line should end; no polling until just before
        it, then fast polling. Without either, the old slow polling (0.25 s):
        polling twice as often during a long line (a news headline) went with
        a crackle on David (19-dic), so the robot is left alone while it talks."""
        self.mark(f"esperar a que {robot} acabe de hablar")
        client = self.client(robot)
        limit = max_wait if max_wait is not None else min(5.0 + text_len * 0.12, 90.0)
        deadline = time.monotonic() + limit
        fast = handoff_at is not None or expected_end is not None
        if handoff_at is not None:
            deadline = min(deadline, max(handoff_at, time.monotonic() + 0.1))
        wake = handoff_at if handoff_at is not None else expected_end
        if wake is not None:
            # Nothing to learn from polling while the line is surely playing.
            nap = wake - time.monotonic() - 0.6
            if nap > 0:
                time.sleep(nap)
        time.sleep(0.15 if fast else 0.4)
        poll = 0.12 if fast else 0.25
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
            time.sleep(poll)
        return handoff_at is not None

    # ---- sounds generated on the PC (no audio files needed) ----------------

    def tone_file(self, notes: list[tuple[float, float]], volume: float = 0.45, gain: float = 1.0) -> str:
        """Write a short WAV made of (frequency Hz, seconds) notes; 0 Hz = silence."""
        level = min(1.0, volume * gain)
        samples = bytearray()
        for freq, seconds in notes:
            count = int(PCM_SAMPLE_RATE * seconds)
            fade = max(1, int(PCM_SAMPLE_RATE * 0.008))
            for i in range(count):
                if freq <= 0:
                    value = 0.0
                else:
                    env = min(1.0, i / fade, (count - i) / fade)
                    value = math.sin(2 * math.pi * freq * i / PCM_SAMPLE_RATE) * level * env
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
        if self.dancing and not beeps_allowed():
            return {"success": True, "skipped": "sin pitidos a estas horas"}
        start_audio_server(self.config.audio_serve_port)
        name = self.tone_file(notes, gain=get_volume(robot) / 100.0)
        return self.client(robot).play(audio_url(self.config.mac_ip, self.config.audio_serve_port, name))


    # ---- infrared (needs firmware with /ir/beacon and /ir/status) ----------

    def ir_beacon(self, robot: str, duration_ms: int, interval_ms: int = IR_MIN_INTERVAL_MS) -> dict:
        resp = self.client(robot).request(
            "post", f"{self.client(robot).base_url}/ir/beacon",
            json_body={"id": IR_IDS[robot], "duration_ms": int(duration_ms),
                       "interval_ms": max(IR_MIN_INTERVAL_MS, int(interval_ms))},
            timeout=self.config.http_command_timeout,
        )
        if resp.status_code == 404:
            raise RuntimeError(f"el robot {robot} no tiene el firmware con infrarrojos (falta /ir/beacon)")
        return resp.json()

    def ir_count(self, listener: str, sender: str) -> int:
        """Beacon frames from `sender` that `listener` has received since it booted."""
        resp = self.client(listener).request(
            "get", f"{self.client(listener).base_url}/ir/status",
            timeout=self.config.http_status_timeout,
        )
        if resp.status_code == 404:
            raise RuntimeError(f"el robot {listener} no tiene el firmware con infrarrojos (falta /ir/status)")
        counts = resp.json().get("counts") or {}
        return int((counts.get(str(IR_IDS[sender])) or {}).get("count", 0))

    def ir_scan(self, listener: str, yaws: list[float], dwell: float = 1.3) -> dict[float, int]:
        """The other robot sends its beacon while `listener` turns through `yaws`
        and counts the frames it receives at each one."""
        sender = self.other(listener)
        results: dict[float, int] = {}
        try:
            for yaw in yaws:
                self.move(listener, yaw, self.look_y, 40)
                # Re-arm per yaw: a new beacon sends at once, so the counting
                # window below always holds the same frames, and a slow scan can
                # never outlive the firmware's 30 s beacon limit.
                self.ir_beacon(sender, int((dwell + 1.5) * 1000))
                time.sleep(0.45)
                before = self.ir_count(listener, sender)
                time.sleep(dwell)
                results[yaw] = self.ir_count(listener, sender) - before
        finally:
            self.ir_beacon(sender, 0)
        return results


IR_IDS = {"A": 161, "B": 178}


def ir_best_yaw(results: dict[float, int]) -> float | None:
    """Weighted centre of the yaws that heard at least 60 % of the best count."""
    if not results or max(results.values()) <= 0:
        return None
    peak = max(results.values())
    best = max(results, key=lambda y: results[y])
    # Only the cluster around the peak (a reflection elsewhere must not pull it).
    strong = {y: c for y, c in results.items() if c >= 0.6 * peak and abs(y - best) <= 40}
    return sum(y * c for y, c in strong.items()) / sum(strong.values())


def facing_yaw(back_yaw: float, offset: float) -> float:
    """Yaw that points the face where the IR window pointed (IR is on the back)."""
    yaw = back_yaw + offset
    while yaw > 180:
        yaw -= 360
    while yaw <= -180:
        yaw += 360
    return yaw


def yaw_range(centre: float, half_width: float, step: float) -> list[float]:
    start = max(X_MIN, centre - half_width)
    end = min(X_MAX, centre + half_width)
    out, yaw = [], start
    while yaw <= end + 0.01:
        out.append(round(yaw, 1))
        yaw += step
    return out


FX = {
    "ping": [(1320, 0.07), (1760, 0.09)],
    "pong": [(660, 0.07), (880, 0.09)],
    "subida": [(523, 0.07), (659, 0.07), (784, 0.07), (1047, 0.12)],
    "bajada": [(1047, 0.07), (784, 0.07), (659, 0.07), (523, 0.14)],
    "susto": [(1400, 0.05), (0, 0.03), (1400, 0.05), (0, 0.03), (300, 0.2)],
    "flash": [(2000, 0.04), (0, 0.02), (2600, 0.06)],
    "ta-da": [(784, 0.1), (0, 0.04), (1047, 0.25)],
}

# Longer timed choreographies (20-40 s) for stackchan_duo_dance and, now and
# then, the autopilot. Name -> one-line description (shown by the tool).
CHOREOGRAPHIES = {
    "vals": "vals a tres tiempos en espejo: balanceo amplio en el 1, luces rosa y lila, y el 'pom-pa-pa' alternando",
    "disco": "robot disco: luces arcoíris a ritmo rápido, poses por turnos y pose final con flashes",
    "canon": "canon: uno hace una frase de movimientos y el otro la repite medio segundo después; luego al revés",
    "duelo": "duelo de baile: reto y respuesta cada vez más rápidos y más agudos, y al final hacen las paces",
    "marea": "marea: una ola de luz y de cabeza que pasa de un robot al otro, ida y vuelta",
    **SHOW_TEXTS,
}
GAME_MIN_INTERVAL = 1500.0    # they play against each other at most every 25 min
CHOREO_MIN_INTERVAL = 1200.0  # the autopilot plays one at most every 20 min
BUTTON_WAIT_S = 15.0          # a button in /status waits this long for a running scene
FIND_MIN_INTERVAL = 1800.0    # the infrared "buscarse" scene at most every 30 min
RAINBOW = ("red", "orange", "yellow", "green", "cyan", "blue", "purple", "pink")


def register_duo_tools(mcp, client_a: StackchanClient, config: StackchanConfig, image_cls,
                       say_on: Callable[..., str],
                       prepare_wav: Callable[[str, str], Any] | None = None) -> None:
    duo = Duo(client_a, config)
    duo.pool.submit(duo.recover_paused_mics)  # mics left off by a server that died

    ahead: dict[tuple[str, str], tuple[float, Future | None]] = {}  # voices being made for say()
    guesses: set[tuple[str, str]] = set()  # those nobody has asked for yet

    def say_ahead(robot: str, text: str, guess: bool = False) -> None:
        """Start making the voice of a line that say() will speak soon. guess: it may
        never be asked for (the time, the temperature), so its files go if it is not."""
        now = time.monotonic()
        for key in [k for k, (at, _) in list(ahead.items()) if now - at > AHEAD_KEEP_S]:
            old = ahead.pop(key, (0.0, None))[1]  # never spoken
            if key in guesses:
                guesses.discard(key)
                forget_wav(old)
        kept = ahead.get((robot, text))
        if guess:
            if kept is not None:
                return
            guesses.add((robot, text))
        else:
            guesses.discard((robot, text))
        ahead[(robot, text)] = (now, kept[1] if kept is not None else prefetch(robot, text, guess))

    def forget_wav(future: Future | None) -> None:
        """Delete the WAV of a guess nobody asked for, and the one it was cut from."""
        try:
            path = Path(future.result(timeout=0))  # type: ignore[union-attr]
            for p in (path, path.with_name(path.name.replace("_trim.wav", ".wav"))):
                if p.name.startswith("tts_"):
                    p.unlink(missing_ok=True)
        except Exception as exc:
            logger.debug("Guess not deleted: %s", type(exc).__name__)

    def say(robot: str, text: str, wav_path: Any = None) -> str:
        robot = duo.name(robot)
        asked, future = ahead.pop((robot, text), (0.0, None))
        if not asked:
            return play_line(robot, text, wav_path)
        wav_path = wav_path or prefetched(future)
        made = time.monotonic() - asked
        kept = " (ya guardada)" if wav_path is not None and Path(wav_path).name.startswith("fija_") else ""
        result = play_line(robot, text, wav_path)
        voice_log(f"{robot}: micro apagado, cara y voz listos en {made:.1f} s{kept}; "
                  f"empieza a contestar a los {time.monotonic() - asked:.1f} s"
                  f"{audio_processing.last_say_timing()}")
        return result

    def play_line(robot: str, text: str, wav_path: Any = None) -> str:
        duo.mark(f"hablar {robot} ({len(text)} letras)")
        gain = get_volume(robot) / 100.0
        if abs(gain - 1.0) >= 0.01:
            if wav_path is None and prepare_wav is not None:
                try:
                    wav_path = prepare_wav(text, duo.voice[robot])
                except Exception as exc:
                    logger.warning("Duo volume: TTS not prepared, normal volume: %s", exc)
                    wav_path = None
            wav_path = scale_wav(wav_path, gain)
        if wav_path is not None:
            return say_on(duo.client(robot), text, duo.voice[robot], track_face=False, wav_path=wav_path)
        return say_on(duo.client(robot), text, duo.voice[robot], track_face=False)

    def prepare_trimmed(text: str, voice: str) -> Any:
        wav = prepare_wav(text, voice)  # type: ignore[misc]
        return trim_wav_silence(wav) if TRIM_KEEP_LEAD_MS >= 0 else wav

    phrases = ReadyPhrases(AUDIO_DIR, prepare_trimmed)

    def prefetch(robot: str, text: str, guess: bool = False) -> Future | None:
        """Start generating a line's TTS in the background (None = not possible).
        The WAV comes back without edge-tts' long silences at both ends."""
        if prepare_wav is None:
            return None
        try:
            ready = phrases.find(text, duo.voice[robot])
            if ready is not None:  # no waiting for a free worker
                done: Future = Future()
                done.set_result(ready)
                return done
            pool = duo.guess_pool if guess else duo.tts_pool
            return pool.submit(phrases.get, text, duo.voice[robot])
        except Exception as exc:
            logger.warning("Duo TTS prefetch not started: %s", exc)
            return None

    def prefetched(future: Future | None) -> Any:
        """The prepared WAV, or None to fall back to the normal say path."""
        if future is None:
            return None
        duo.mark("esperar la voz preparada")
        try:
            return future.result(timeout=45)
        except Exception as exc:
            logger.warning("Duo TTS prefetch failed, generating normally: %s", exc)
            return None

    def safe(fn: Callable[[], str]) -> str:
        # Busy for the whole call (shared with the other stackchan server), so
        # the autopilot never starts a scene over a dialogue the person asked for.
        try:
            with tool_in_use():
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
        face, gesture, _colour = MOODS[key]
        duo.face(robot, face)
        duo.led(robot, duo.colour[robot])  # own colour whatever the mood (person's rule)
        if gesture:
            duo.gesture(robot, gesture, limited=True)
        return key

    @mcp.tool()
    def stackchan_duo_status() -> str:
        """Comprueba si los dos Stack-chan (A y B) responden y muestra su IP y voz."""
        lines = []
        for robot in ("A", "B"):
            c = duo.clients[robot]
            if c is None:
                lines.append(f"{robot_label(robot)}: sin configurar (falta STACKCHAN_IP_B en .env)")
                continue
            try:
                st = c.playback_status(timeout=config.http_probe_timeout)
                lines.append(
                    f"{robot_label(robot)}: ✅ {c.config.stackchan_ip} voz={duo.voice[robot]} "
                    f"playing={st.get('playing', '?')} heap={st.get('free_heap', '?')}"
                )
            except Exception as exc:
                lines.append(f"{robot_label(robot)}: ❌ {c.config.stackchan_ip} no responde ({exc.__class__.__name__})")
        lines.append(f"Mirarse: A x={duo.look_x['A']:.0f} B x={duo.look_x['B']:.0f} y={duo.look_y:.0f}")
        return "\n".join(lines)

    @mcp.tool()
    def stackchan_duo_say(robot: str, text: str, mood: str = "", wait: bool = True) -> str:
        """Hace hablar a un robot ("A" = David o "B" = Leti) en castellano con su propia voz.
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
                               pause_ms: int = 0, joke: bool = False) -> str:
        """Diálogo por turnos entre los dos robots. Cada línea es un objeto con:
        robot ("A" = David o "B" = Leti), text (lo que dice, en castellano) y opcionalmente
        mood (como en stackchan_duo_say; pon en CADA línea el tono con el que se habla,
        porque la cara del que habla lo muestra; si falta se adivina por el texto)
        y gesture (nod o shake, al terminar de hablar).
        El que habla enciende sus LEDs; el que escucha los atenúa y le mira.
        joke: ponlo a true si es un chiste, una broma o un pique; al acabar ponen unos
        segundos cara de risa, aburrimiento, enfado... según el remate.
        Máximo 30 líneas."""
        final: dict[str, tuple[str, str]] = {}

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
            cut = False
            with duo.lock:
                # TTS runs a few lines ahead (it takes 1.5-3 s, longer than a
                # short line): the first ones are made while the heads turn.
                futures: dict[int, Future | None] = {}

                def ensure_prefetch(upto: int) -> None:
                    for k in range(min(upto, len(script))):
                        if k not in futures:
                            futures[k] = prefetch(script[k][0], script[k][1])

                ensure_prefetch(TTS_AHEAD + 1)
                if look_at_each_other:
                    duo.look_at_each_other()
                for i, (robot, text, mood, gesture) in enumerate(script):
                    if i and is_autopilot_thread() and person_busy():
                        # The person asked for something (maybe from the other
                        # server): stop the autopilot's dialogue so the two
                        # never talk over each other (choppy audio, 12-dic).
                        log.append("(diálogo del modo automático cortado: la persona pidió algo)")
                        cut = True
                        break
                    ensure_prefetch(i + TTS_AHEAD + 1)
                    listener = duo.other(robot)
                    wav = prefetched(futures.get(i))
                    if i == 0:
                        wav = pad_wav_start(wav, FIRST_LINE_LEAD_MS)
                    seconds = wav_seconds(wav)
                    # LEDs and face all at once, but BEFORE /play: sending them
                    # while the robot starts its speaker made Leti crackle (19-dic).
                    looks = duo.both({
                        robot: lambda r=robot: duo.led(r, duo.colour[r]),
                        listener: lambda r=listener: duo.led(r, dim(duo.colour[r])),
                        "tone": lambda r=robot, m=mood, t=text: show_tone(r, m, t),
                    })
                    tone = looks.get("tone")
                    face_err = tone[0] if isinstance(tone, tuple) else f"cara: {tone}"
                    result = say(robot, text, wav)
                    started = time.monotonic()
                    ok = not result.startswith("❌")
                    last = i + 1 == len(script)
                    if ok:
                        handoff = None
                        # Early handoff only when the start was confirmed (no ⚠️)
                        # and we know how long the line is; never on the last line.
                        if (not last and seconds and HANDOFF_MS > 0 and pause_ms <= 0
                                and not gesture and not result.startswith("⚠️")):
                            handoff = started + seconds - HANDOFF_MS / 1000
                        duo.wait_playback_end(robot, len(text), handoff_at=handoff,
                                              expected_end=started + seconds if seconds else None)
                    if gesture in {"nod", "shake"}:
                        duo.gesture(robot, gesture, limited=True)
                    log.append(f"{robot}: {text}" + ("" if ok else f"  [{result}]")
                               + (f"  [{face_err}]" if face_err else ""))
                    time.sleep(clamp(pause_ms, 0, 3000) / 1000)
                for fut in futures.values():  # lines not spoken (cut short)
                    if fut is not None:
                        fut.cancel()
                ends = joke and not cut
                duo.both({r: (lambda r=r: (duo.led(r, dim(duo.colour[r], 0.3)),
                                           None if ends else duo.face(r, "calm")))
                          for r in ("A", "B")})
                if ends:
                    robot, text, mood, _ = script[-1]
                    final.update(put_faces(duo, after_joke(robot, mood or guess_mood(text)), rest="calm"))
            return "🎭 Diálogo terminado:\n" + "\n".join(log)
        def run_quiet() -> str:
            # Both mics off for the whole dialogue (crackle fix, 19-dic).
            with duo.mics_paused(("A", "B")):
                return run()
        result = safe(run_quiet)
        if final:
            hold_in_background(duo, final)
        return result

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
        verde, rosa...), código hex o un efecto animado: respirar, ola, arcoiris, aleatorio
        (con color opcional: "ola azul", "respirar rosa")."""
        def run() -> str:
            jobs: dict[str, Callable[[], Any]] = {}
            for r, face, colour in (("A", face_a, led_a), ("B", face_b, led_b)):
                if not face and not colour:
                    continue
                fx, rgb = parse_led_spec(colour) if colour else (None, None)
                if face and face not in VALID_FACES:
                    return f"❌ cara desconocida '{face}'"

                def job(r=r, face=face, rgb=rgb, fx=fx):
                    if face:
                        duo.face(r, face)
                    if fx:
                        duo.led_fx(r, fx, rgb)
                    elif rgb is not None:
                        duo.led(r, rgb)
                    return {"success": True}
                jobs[r] = job
            if not jobs:
                return "Nada que cambiar"
            res = duo.both(jobs)
            return "🎨 " + ", ".join(f"{r}={'ok' if v.get('success') else v}" for r, v in res.items())
        return safe(run)

    @mcp.tool()
    def stackchan_duo_gesture(gesture: str = "nod", robots: str = "both", delay_ms: int = 0,
                              limited: bool = False) -> str:
        """Gesto sincronizado: nod (sí), shake (no) o home. robots: both, A (David) o B (Leti).
        delay_ms > 0 hace que B empiece después de A (efecto eco).
        limited=True: el robot se lo salta si hizo un gesto hace menos de 20 s."""
        def run() -> str:
            targets = duo.targets(robots)
            if delay_ms <= 0 or len(targets) == 1:
                res = duo.both({r: (lambda r=r: duo.gesture(r, gesture, limited)) for r in targets})
            else:
                res = {"A": duo.gesture("A", gesture, limited)}
                time.sleep(clamp(delay_ms, 0, 5000) / 1000)
                res["B"] = duo.gesture("B", gesture, limited)
            return f"🤖 {gesture}: " + ", ".join(f"{r}={'ok' if v.get('success') else v}" for r, v in res.items())
        return safe(run)

    @mcp.tool()
    def stackchan_duo_lights(effect: str = "random", robot: str = "both", colour: str = "",
                             seconds: int = 0, speed_ms: int = 0) -> str:
        """Efectos de luz animados en los 12 LEDs: respirar (sube y baja la luz), ola (se
        encienden los siguientes mientras se apagan los anteriores), arcoiris (arcoíris que gira),
        aleatorio (va cambiando entre los tres y de color) o parar. robot: both, A (David) o
        B (Leti). colour opcional (nombre o hex) para respirar/ola; "propio" = el de cada
        robot (David azul, Leti rosa; aleatorio entonces cambia de efecto, no de color);
        vacío = el color que tienen puesto, o el propio si están apagados. seconds 0 = hasta otro color
        (se apagan solos si nadie interactúa); si no, vuelve al color de antes. speed_ms =
        duración de un ciclo (vacío = velocidad normal)."""
        def run() -> str:
            fx = LED_EFFECTS.get((effect or "").strip().lower())
            if not fx:
                return "❌ effect: respirar, ola, arcoiris, aleatorio o parar"
            own = (colour or "").strip().lower() in ("propio", "own", "suyo")
            rgb = parse_colour(colour) if colour and not own else None
            secs = clamp(seconds, 0, 600)
            res = duo.both({r: (lambda r=r: duo.led_fx(r, fx, duo.colour[r] if own else rgb, secs,
                                                       int(clamp(speed_ms, 0, 20000))))
                            for r in duo.targets(robot)})
            return f"✨ Luces {LED_EFFECT_LABELS[fx]}: " + ", ".join(
                f"{r}={'ok' if v.get('success') else v}" for r, v in res.items())
        return safe(run)

    # ---- choreographies: timed scenes for both robots ------------------------
    # duo.move() clamps yaw to -128..128 and pitch to 10..80; callers hold duo.lock.

    dance_since = 0.0  # wall time when the current dance started; callers hold duo.lock

    def dance_wait(seconds: float) -> None:
        """time.sleep for dances: raises DanceStopped when stop is pressed in /status."""
        wait_or_stop(seconds, dance_since)

    @contextlib.contextmanager
    def heads(since: float, one_is_enough: bool = False):
        """Both heads for us alone, in this server and the other, at a known pose.
        Gives the robots that do not answer (only with one_is_enough)."""
        with duo.lock, heads_lock(BUTTON_WAIT_S, since):
            wait_or_stop(0, since)  # stop pressed while waiting
            yield duo.locate(one_is_enough)

    @contextlib.contextmanager
    def dancing(name: str, one_is_enough: bool = False):
        """Holds the heads for one dance and shows its name in /status."""
        nonlocal dance_since
        since = order_time()
        with heads(since, one_is_enough) as missing:
            dance_since = since
            show_state(f"bailando: {name}")
            duo.dancing = True
            try:
                # The first step of a dance expects the heads near the front.
                duo.both({r: (lambda r=r: duo.glide(r, 0, duo.look_y)) for r in ("A", "B") if r not in missing
                          and math.dist(duo.pos[r] or (0, duo.look_y), (0, duo.look_y)) > 20})
                yield missing
            finally:
                duo.dancing = False
                show_state("")

    def choreo_clock() -> Callable[[float], None]:
        """at(t) sleeps until t seconds after the choreography started."""
        t0 = time.monotonic()

        def at(t: float) -> None:
            dance_wait(max(0.0, t0 + t - time.monotonic()))
        return at

    def choreo_finish() -> None:
        duo.both({r: (lambda r=r: (duo.gesture(r, "home"), duo.face(r, "calm"), duo.led(r, duo.colour[r])))
                  for r in ("A", "B")})

    def choreo_vals() -> None:
        at = choreo_clock()
        beat = 0.6
        rose, lilac = parse_colour("pink"), parse_colour("purple")
        oompah = [(196, 0.15), (0, 0.45), (392, 0.1), (0, 0.5), (392, 0.1)]
        duo.both({r: (lambda r=r: (duo.face(r, "happy"), duo.led(r, rose))) for r in ("A", "B")})
        for bar in range(12):
            t = 0.6 + bar * 3 * beat
            side = 1 if bar % 2 == 0 else -1
            col = rose if side > 0 else lilac
            drummer = "A" if bar % 2 == 0 else "B"
            at(t)
            duo.both({
                "A": lambda s=side, c=col, d=drummer: (duo.move("A", 35 * s, 40, 70), duo.led("A", c),
                                                        d == "A" and duo.play_fx("A", oompah)),
                "B": lambda s=side, c=col, d=drummer: (duo.move("B", -35 * s, 40, 70), duo.led("B", c),
                                                        d == "B" and duo.play_fx("B", oompah)),
            })
            at(t + beat)
            duo.both({"A": lambda s=side: duo.move("A", 20 * s, 30, 50),
                      "B": lambda s=side: duo.move("B", -20 * s, 30, 50)})
            at(t + 2 * beat)
            duo.both({"A": lambda s=side: duo.move("A", 10 * s, 33, 40),
                      "B": lambda s=side: duo.move("B", -10 * s, 33, 40)})
            if bar == 8:
                duo.both({r: (lambda r=r: duo.face(r, "shy")) for r in ("A", "B")})
        at(0.6 + 12 * 3 * beat)
        duo.both({r: (lambda r=r: (duo.move(r, duo.look_x[r], duo.look_y, 50), duo.gesture(r, "nod")))
                  for r in ("A", "B")})
        dance_wait(1.2)

    def choreo_disco() -> None:
        at = choreo_clock()
        beat = 0.5
        palette = [parse_colour(c) for c in RAINBOW]
        white = parse_colour("white")
        duo.both({r: (lambda r=r: (duo.face(r, "smug"), duo.play_fx(r, FX["subida"]))) for r in ("A", "B")})
        t = 0.8
        for i in range(16):
            at(t + i * beat)
            x = 25 if i % 2 == 0 else -25
            y = 45 if i % 4 < 2 else 20
            duo.both({
                "A": lambda i=i, x=x, y=y: (duo.move("A", x, y, 90), duo.led("A", palette[i % 8]),
                                            i % 4 == 0 and duo.play_fx("A", FX["ping"])),
                "B": lambda i=i, x=x, y=y: (duo.move("B", x, y, 90), duo.led("B", palette[(i + 4) % 8]),
                                            i % 4 == 2 and duo.play_fx("B", FX["pong"])),
            })
        t += 16 * beat
        poses = [(-30, 60, "smug"), (30, 60, "happy"), (-20, 15, "shy"), (20, 75, "smug")]
        for i in range(8):
            x, y, face = poses[i // 2]
            r = "A" if i % 2 == 0 else "B"
            rest = duo.other(r)
            at(t + i * 1.0)
            duo.both({
                r: lambda r=r, x=x, y=y, face=face: (duo.move(r, x if r == "A" else -x, y, 90),
                                                     duo.face(r, face), duo.led(r, white)),
                rest: lambda o=rest, i=i: duo.led(o, dim(palette[i % 8])),
            })
        t += 8.0
        at(t)
        duo.both({
            "A": lambda: (duo.move("A", -30, 75, 80), duo.led("A", white), duo.play_fx("A", FX["flash"])),
            "B": lambda: (duo.move("B", 30, 75, 80), duo.led("B", white), duo.play_fx("B", FX["flash"])),
        })
        for k in range(8):
            at(t + 1.0 + k * 0.22)
            col = white if k % 2 else (0, 0, 0)
            duo.both({r: (lambda r=r, c=col: duo.led(r, c)) for r in ("A", "B")})
        at(t + 3.0)
        duo.both({r: (lambda r=r: (duo.face(r, "happy"), duo.play_fx(r, FX["ta-da"]),
                                   duo.led_fx(r, "rainbow", None, 0, 1500))) for r in ("A", "B")})
        dance_wait(3.0)

    def choreo_canon() -> None:
        at = choreo_clock()
        phrase = [(0, 45), (-25, 30), (25, 30), (-30, 55), (30, 55), (0, 75), (-20, 15), (20, 15)]
        palette = [parse_colour(c) for c in RAINBOW]
        step = 1.1
        t = 1.5
        duo.look_at_each_other()
        for leader, follower in (("A", "B"), ("B", "A")):
            duo.both({leader: lambda r=leader: duo.face(r, "smug"),
                      follower: lambda r=follower: duo.face(r, "thinking")})
            for i, (x, y) in enumerate(phrase):
                tt = t + i * step
                at(tt)
                duo.move(leader, x, y, 75)
                duo.led(leader, palette[i % 8])
                if i % 2 == 0:
                    duo.play_fx(leader, FX["ping"])
                at(tt + 0.5)
                duo.move(follower, x, y, 75)
                duo.led(follower, palette[i % 8])
                if i % 2 == 0:
                    duo.play_fx(follower, FX["pong"])
            t += len(phrase) * step + 1.5
            at(t - 1.2)
            duo.both({r: (lambda r=r: (duo.move(r, duo.look_x[r], duo.look_y, 60), duo.face(r, "happy")))
                      for r in ("A", "B")})
        at(t)
        duo.both({r: (lambda r=r: (duo.gesture(r, "nod"), duo.play_fx(r, FX["ta-da"]))) for r in ("A", "B")})
        dance_wait(1.2)

    def choreo_duelo() -> None:
        at = choreo_clock()
        red, blue = parse_colour("red"), parse_colour("blue")
        duo.look_at_each_other()
        duo.both({"A": lambda: (duo.face("A", "smug"), duo.led("A", red)),
                  "B": lambda: (duo.face("B", "pouty"), duo.led("B", blue))})
        t = 1.5
        for rnd, step in enumerate((0.8, 0.6, 0.45)):
            n = 3 + rnd
            moves = [(-15 - 3 * k, 25 + 15 * (k % 3)) if k % 2 == 0 else (15 + 3 * k, 60 - 15 * (k % 3))
                     for k in range(n)]
            pitch_up = 1.0 + 0.25 * rnd
            for caller, answer_up in (("A", 1.0), ("B", 1.5)):
                other = duo.other(caller)
                at(t)
                duo.both({
                    caller: lambda c=caller, u=answer_up * pitch_up: (
                        duo.face(c, "smug"),
                        duo.play_fx(c, [(f * u, d) for f, d in FX["subida"]])),
                    other: lambda o=other: (duo.move(o, duo.look_x[o], duo.look_y, 60),
                                            duo.led(o, dim(red if o == "A" else blue))),
                })
                for k, (x, y) in enumerate(moves + ([(0, 70)] if caller == "B" else [])):
                    at(t + 0.4 + k * step)
                    duo.move(caller, x if caller == "A" else -x, y, 95)
                    duo.led(caller, red if caller == "A" else blue)
                t += 0.4 + (len(moves) + 1) * step + 0.6
                at(t - 0.4)
                duo.move(caller, duo.look_x[caller], duo.look_y, 70)
                duo.face(other, "pouty")
        at(t + 0.3)
        duo.both({r: (lambda r=r: (duo.face(r, "happy"), duo.led(r, parse_colour("green")), duo.gesture(r, "nod")))
                  for r in ("A", "B")})
        dance_wait(0.8)
        duo.both({r: (lambda r=r: duo.play_fx(r, FX["ta-da"])) for r in ("A", "B")})
        dance_wait(1.2)

    def choreo_marea() -> None:
        palette = [parse_colour(c) for c in RAINBOW]
        off = (0, 0, 0)
        duo.both({r: (lambda r=r: (duo.led(r, off), duo.face(r, "calm"), duo.move(r, 0, 25, 50))) for r in ("A", "B")})
        dance_wait(1.0)
        for pass_no in range(5):
            colour = palette[(pass_no * 3) % 8]
            forward = pass_no % 2 == 0
            order = ("A", "B") if forward else ("B", "A")
            sweep = (-30, 30) if forward else (30, -30)
            for r in order:
                duo.both({r: lambda r=r, x0=sweep[0]: (duo.play_fx(r, FX["ping" if r == "A" else "pong"]),
                                                       duo.move(r, x0, 60, 80), duo.face(r, "happy"))})
                leds = range(12) if forward else range(11, -1, -1)
                prev = None
                for k, idx in enumerate(leds):
                    duo.led(r, colour, idx)
                    if prev is not None:
                        duo.led(r, dim(colour, 0.25), prev)
                    prev = idx
                    if k == 6:
                        duo.move(r, sweep[1], 60, 80)
                    dance_wait(0.1)
                duo.both({r: lambda r=r, c=colour: (duo.move(r, 0, 25, 60), duo.led(r, dim(c)), duo.face(r, "calm"))})
        duo.both({r: (lambda r=r: (duo.led(r, parse_colour("cyan")), duo.gesture(r, "nod"))) for r in ("A", "B")})
        dance_wait(1.0)

    def choreo_show(name: str) -> None:
        def perform(cue: Cue) -> None:
            if cue.notes:
                duo.play_fx(cue.robot, list(cue.notes))
            if cue.light:
                effect, rgb = parse_led_spec(cue.light)
                if effect:
                    duo.led_fx(cue.robot, effect, rgb, 30)
                elif rgb:
                    duo.led(cue.robot, dim(rgb) if cue.low else rgb)
            if cue.face:
                duo.face(cue.robot, cue.face)

        DancePlayer(duo, parse_colour, wait=dance_wait, carry_on=True).show(SHOWS[name], perform)
        duo.both({r: (lambda r=r: (duo.face(r, "happy"), duo.play_fx(r, FX["ta-da"]))) for r in ("A", "B")})
        dance_wait(0.8)

    CHOREO_RUNNERS: dict[str, Callable[[], None]] = {
        **{name: functools.partial(choreo_show, name) for name in SHOWS},
        "vals": choreo_vals,
        "disco": choreo_disco,
        "canon": choreo_canon,
        "duelo": choreo_duelo,
        "marea": choreo_marea,
    }

    def run_choreography(name: str) -> str:
        """Caller holds duo.lock. Always ends at home, calm face, normal LEDs."""
        duo.client("B")
        t0 = time.monotonic()
        try:
            CHOREO_RUNNERS[name]()
        finally:
            choreo_finish()
        return f"🕺 Coreografía '{name}' terminada ({time.monotonic() - t0:.0f} s)"

    def run_random_dance(style: str, sound: bool, missing: set[str]) -> str:
        """Caller holds duo.lock. A new dance each time (dances.py); ends like the choreographies.
        missing: robots that do not answer now; the other one dances until they do."""
        duo.client("B")
        figure = parse_figure(style)
        dance = one_figure(*figure) if figure else make_dance(style)

        def beep(robot: str, number: int) -> None:
            if robot == ("A" if number % 2 == 0 else "B"):  # they take turns
                duo.play_fx(robot, FX["ping" if robot == "A" else "pong"])

        t0 = time.monotonic()
        try:
            player = DancePlayer(duo, parse_colour, beep if sound else None, dance_wait, carry_on=True,
                                 missing=missing)
            player.play(dance)
            duo.both({r: (lambda r=r: (duo.face(r, "happy"), sound and duo.play_fx(r, FX["ta-da"])))
                      for r in ("A", "B")})
            dance_wait(0.8)
        finally:
            choreo_finish()
        steps = ", ".join(f"{s.figure} ({s.mode})" for s in dance)
        missed = "".join(f"; {ROBOT_NAMES[r]} se perdió un trozo (no respondía)" for r in sorted(player.dropped))
        return f"💃 Baile '{style}' terminado ({time.monotonic() - t0:.0f} s{missed}): {steps}"

    @mcp.tool()
    def stackchan_duo_dance(style: str = "espejo", beats: int = 8, tempo_ms: int = 700, speed: int = 70,
                            sound: bool = True) -> str:
        """Baile coordinado de los dos robots, con LEDs al ritmo.
        style: espejo (movimientos en espejo), igual (los dos lo mismo),
        ola (B repite lo de A con un tiempo de retraso), turnos (uno se mueve y el otro espera).
        beats 2-32, tempo_ms 400-2000. sound=True pone un pitido al empezar y al acabar.
        Coreografías largas (20-40 s, ignoran beats/tempo/speed): vals, disco,
        canon, duelo, marea, reloj, pajaros, marcianos y cohete. Acaban en casa, cara tranquila y luces normales.
        Bailes aleatorios (unos 20-40 s, distintos cada vez, siempre suaves; también ignoran
        beats/tempo/speed): aleatorio (mezcla figuras a la vez y al revés), gemelos (los dos
        lo mismo a la vez), reflejo (izquierda/derecha al revés), contrarios (movimiento
        inverso completo).
        Una sola figura: "figura-modo", por ejemplo circulo-espejo. Figuras: balanceo, cabeceo,
        diagonal, zigzag, cuadro, reverencia, miradita, circulo, ocho, serpiente, espiral.
        Modos: igual, espejo, inverso.
        En horas de trabajo y de 23 a 8 bailan solo con luces, sin pitidos."""
        def run() -> str:
            try:
                return dance()
            except DanceStopped:
                return "⏹ Baile parado desde /status"

        def dance() -> str:
            if style in CHOREOGRAPHIES:
                with dancing(style):
                    return run_choreography(style)
            if style in RANDOM_DANCES or parse_figure(style):
                with dancing(style, one_is_enough=True) as missing:
                    return run_random_dance(style, sound, missing)
            if style not in {"espejo", "igual", "ola", "turnos"}:
                return "❌ style: espejo, igual, ola, turnos, " + ", ".join([*CHOREOGRAPHIES, *RANDOM_DANCES])
            n = int(clamp(beats, 2, 32))
            tempo = clamp(tempo_ms, 400, 2000) / 1000
            duo.client("B")
            steps = [(-30 if i % 2 == 0 else 30, 20 if i % 4 < 2 else 40) for i in range(n)]
            palette = [parse_colour(c) for c in ("red", "orange", "yellow", "green", "cyan", "blue", "purple", "pink")]
            with dancing(style):
                try:
                    if sound:
                        duo.both({r: (lambda r=r: duo.play_fx(r, FX["subida"])) for r in ("A", "B")})
                        dance_wait(0.6)
                    if style == "ola":  # a light wave runs along the LEDs, one tempo per pass
                        duo.both({r: (lambda r=r: duo.led_fx(r, "wave", None, n * tempo + 1.5, int(tempo * 1000)))
                                  for r in ("A", "B")})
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
                            jobs["A"] = lambda: duo.move("A", x, y, speed)
                            if i > 0:
                                px, py = steps[i - 1]
                                jobs["B"] = lambda: duo.move("B", px, py, speed)
                        else:  # turnos
                            r = "A" if i % 2 == 0 else "B"
                            jobs[r] = lambda r=r: (duo.move(r, x, y, speed), duo.led(r, col))
                            jobs[duo.other(r)] = lambda r=duo.other(r): duo.led(r, dim(col))
                        duo.both(jobs)
                        dance_wait(max(0.0, tempo - (time.monotonic() - t0)))
                    duo.both({r: (lambda r=r: (duo.move(r, 0, Y_MIN, 50), duo.face(r, "happy"),
                                               duo.led(r, duo.colour[r]))) for r in ("A", "B")})
                    if sound:
                        duo.both({r: (lambda r=r: duo.play_fx(r, FX["ta-da"])) for r in ("A", "B")})
                except DanceStopped:
                    choreo_finish()
                    raise
            return f"💃 Baile '{style}' de {n} tiempos terminado"
        return safe(run)

    @mcp.tool(structured_output=False)
    def stackchan_duo_photo(photographer: str = "A", announce: str = "¡Foto!",
                            auto_comment: bool = False) -> list[object] | str:
        """Un robot hace una foto y el otro le mira, esperando para reaccionar.
        Devuelve la imagen: descríbela y luego usa stackchan_duo_say con el OTRO robot
        (y un mood) para que reaccione a lo que se ve. announce: lo que dice antes de la foto
        (vacío para no decir nada).
        auto_comment=True: la escena entera la hacen ellos solos, como en el modo automático
        (el otro comenta lo que el PC reconoce en la foto); no devuelve la imagen."""
        if auto_comment:
            return safe(lambda: "📷 " + photo_talk.scene(duo.name(photographer)))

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
                duo.led(p, duo.colour[p])
                jpeg, size = duo.client(p).snapshot(fit_light=True)
                duo.led(p, duo.colour[p])
                duo.led(o, duo.colour[o])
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
          ola       - una ola de luz pasa de un robot al otro, cambiando de color.
          respirar  - los dos "respiran" luz por turnos, uno sube mientras el otro baja.
          fiesta    - los dos con luces aleatorias (respirar, ola, arcoíris) y cara feliz.
          contagio  - una emoción salta de uno a otro (feliz, chulo, vergüenza, sueño).
          susto     - uno se asusta y el otro gira a mirarle; luego se calman los dos.
          eco       - uno niega, el otro le imita, y acaban asintiendo los dos.
        rounds 1-6. starter: quién empieza (A = David o B = Leti)."""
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
                elif effect == "ola":
                    duo.both({r: (lambda r=r: duo.led(r, (0, 0, 0))) for r in ("A", "B")})
                    for i in range(n):
                        for r in (first, second):
                            duo.led_fx(r, "wave", duo.colour[r], 2.6, 800)
                            time.sleep(2.4)
                    duo.both({r: (lambda r=r: duo.led(r, duo.colour[r])) for r in ("A", "B")})
                elif effect == "respirar":
                    period = 2400
                    duo.led_fx(first, "breathe", duo.colour[first], n * 2.4 + 1.2, period)
                    time.sleep(period / 2000)  # half a breath later: one up while the other goes down
                    duo.led_fx(second, "breathe", duo.colour[second], n * 2.4, period)
                    time.sleep(n * 2.4 + 0.2)
                    duo.both({r: (lambda r=r: duo.led(r, duo.colour[r])) for r in ("A", "B")})
                elif effect == "fiesta":
                    secs = 6.0 * n
                    duo.both({r: (lambda r=r: (duo.face(r, "happy"), duo.led_fx(r, "random", duo.colour[r], secs)))
                              for r in ("A", "B")})
                    time.sleep(secs)
                    duo.both({r: (lambda r=r: (duo.face(r, "calm"), duo.led(r, duo.colour[r]))) for r in ("A", "B")})
                elif effect == "contagio":
                    emotions = [("happy", 1.0), ("smug", 0.6), ("shy", 0.8), ("sleepy", 0.25)]
                    for i in range(n):
                        face, level = emotions[i % len(emotions)]
                        for r in (first, second):
                            duo.face(r, face)
                            duo.led(r, dim(duo.colour[r], level))
                            duo.play_fx(r, FX["subida"] if face != "sleepy" else FX["bajada"])
                            time.sleep(1.2)
                    duo.both({r: (lambda r=r: duo.face(r, "calm")) for r in ("A", "B")})
                elif effect == "susto":
                    for _ in range(n):
                        duo.face(first, "shy")
                        duo.led_fx(first, "breathe", duo.colour[first], 2.0, 400)  # quick pulses
                        duo.play_fx(first, FX["susto"])
                        duo.gesture(first, "shake")
                        time.sleep(0.6)
                        duo.move(second, duo.look_x[second], duo.look_y, 90)
                        duo.face(second, "thinking")
                        duo.led(second, duo.colour[second])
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
                    return "❌ effect: pingpong, luces, ola, respirar, fiesta, contagio, susto o eco"
            return f"✨ Efecto '{effect}' terminado ({n} rondas, empieza {robot_label(first)})"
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


    @mcp.tool()
    def stackchan_duo_brightness(robot: str = "both", display: int | None = None,
                                 led_pct: int | None = None, change_pct: int | None = None,
                                 auto: bool | None = None) -> str:
        """Brillo de la pantalla y de los LEDs (robot A, B o both). Se guarda en el robot
        y se mantiene al reiniciar. display: 0-255 (pantalla); led_pct: 0-100 (LEDs).
        change_pct: cambio relativo de los dos a la vez, p. ej. -10 = un 10 % menos.
        auto: True/False enciende o apaga el brillo automático con el sensor de luz
        (nunca sube por encima del valor guardado; de 23 a 8 manda el modo noche).
        Sin valores solo muestra el brillo actual. Necesita el firmware normal con /brightness."""
        def run() -> str:
            def one(r: str) -> str:
                client = duo.client(r)
                url = f"{client.base_url}/brightness"
                timeout = duo.config.http_command_timeout
                cur = client.request("get", url, timeout=timeout).json()
                if not cur.get("success"):
                    return f"{robot_label(r)}: ❌ {cur}"
                body: dict[str, int] = {}
                if change_pct is not None:
                    k = (100 + max(-100, min(100, int(change_pct)))) / 100
                    body["display"] = max(0, min(255, round(int(cur["display"]) * k)))
                    body["led_pct"] = max(0, min(100, round(int(cur["led_pct"]) * k)))
                if display is not None:
                    body["display"] = max(0, min(255, int(display)))
                if led_pct is not None:
                    body["led_pct"] = max(0, min(100, int(led_pct)))
                if auto is not None:
                    body["auto"] = bool(auto)
                if body:
                    duo.mark(f"brillo {r}")
                    cur = client.request("post", url, json_body=body, timeout=timeout).json()
                    if not cur.get("success"):
                        return f"{robot_label(r)}: ❌ {cur}"
                extra = ""
                if "auto" in cur:
                    extra = f", automático {'sí' if cur.get('auto') else 'no'}"
                    if cur.get("applied") is not None:
                        extra += f" (ahora {cur['applied']}/255"
                        extra += ", modo noche)" if cur.get("night") else ")"
                return f"{robot_label(r)}: pantalla {cur['display']}/255, LEDs {cur['led_pct']} %{extra}"
            out = []
            for r in duo.targets(robot):
                try:
                    out.append(one(r))
                except Exception as exc:
                    out.append(f"{robot_label(r)}: ❌ {exc} (¿firmware sin /brightness?)")
            return "💡 " + "; ".join(out)
        return safe(run)

    @mcp.tool()
    def stackchan_duo_sleep(robot: str = "both", sleep: bool = True) -> str:
        """Dormir o despertar los robots (A = David, B = Leti, o both).
        sleep=True: pantalla y LEDs apagados y la cabeza va a casa despacio, sin moverse.
        sleep=False: vuelven el brillo, los LEDs y la cara de antes. Tocarle la cabeza o
        cualquier orden (hablar, mover, cara, LED) también lo despierta.
        Necesita el firmware normal con /sleep."""
        def run() -> str:
            out = []
            for r in duo.targets(robot):
                try:
                    duo.mark(f"{'dormir' if sleep else 'despertar'} {r}")
                    res = duo.client(r).set_sleep(sleep)
                    duo.pos[r] = None  # the firmware moves the head home by itself
                    if not res.get("success"):
                        out.append(f"{robot_label(r)}: ❌ {res}")
                    else:
                        out.append(f"{robot_label(r)}: {'dormido' if res.get('sleep') else 'despierto'}")
                except Exception as exc:
                    out.append(f"{robot_label(r)}: ❌ {exc} (¿firmware sin /sleep?)")
            return ("😴 " if sleep else "🌞 ") + "; ".join(out)
        return safe(run)

    # ---- tanda 2 (17-dic): messages, subtitles, standby, reminders, pomodoro ----

    def each(robot: str, what: str, fn: Callable[[Any], str], mark: str | None = None) -> str:
        out = []
        for r in duo.targets(robot):
            try:
                if mark:
                    duo.mark(f"{mark} {r}")
                out.append(f"{robot_label(r)}: {fn(duo.client(r))}")
            except Exception as exc:
                out.append(f"{robot_label(r)}: ❌ {exc} (¿firmware sin {what}?)")
        return "; ".join(out)

    def fmt_secs(s: Any) -> str:
        s = int(s or 0)
        return f"{s // 60} min {s % 60:02d} s" if s >= 60 else f"{s} s"

    @mcp.tool()
    def stackchan_duo_message(text: str, robot: str = "both", title: str = "Aviso", seconds: int = 5) -> str:
        """Muestra un mensaje escrito en la pantalla del robot (A = David, B = Leti, o both),
        en una tarjeta con título, sin hablar. seconds: 1-60. Lo despierta si dormía.
        Necesita el firmware normal con /message."""
        def one(c: Any) -> str:
            res = c.show_message(text, title, max(1, min(60, int(seconds))))
            return "mostrado" if res.get("success") else f"❌ {res}"
        return safe(lambda: "🪧 " + each(robot, "/message", one, "mensaje"))

    @mcp.tool()
    def stackchan_duo_subtitles(robot: str = "both", enabled: bool | None = None) -> str:
        """Subtítulos: el robot escribe abajo en la pantalla lo que dice (A, B o both).
        enabled True/False los enciende o apaga (se guarda en el robot; vienen apagados).
        Sin valor solo dice si están encendidos."""
        def one(c: Any) -> str:
            res = c.subtitles(enabled)
            if not res.get("success"):
                return f"❌ {res}"
            return "encendidos" if res.get("enabled") else "apagados"
        return safe(lambda: "💬 Subtítulos " + each(robot, "/subtitles", one))

    @mcp.tool()
    def stackchan_duo_standby(robot: str = "both", level: str | None = None, pace: str | None = None) -> str:
        """Cómo se mueve el robot en reposo (A, B o both); se guarda en el robot.
        level: off (quieto), calm (tranquilo), normal, lively (animado).
        pace: slow (lento), normal, fast (rápido): cada cuánto mira a otro sitio.
        Los movimientos siempre son suaves. De 23 a 8 (modo noche) no se mueve.
        Sin valores solo muestra el ajuste actual."""
        names = {"tranquilo": "calm", "animado": "lively", "quieto": "off", "apagado": "off",
                 "lento": "slow", "rapido": "fast", "rápido": "fast"}
        lv = (level or "").strip().lower() or None
        pc = (pace or "").strip().lower() or None
        lv = names.get(lv, lv) if lv else None
        pc = names.get(pc, pc) if pc else None
        def one(c: Any) -> str:
            res = c.standby(lv, pc)
            if not res.get("success"):
                return f"❌ {res.get('error', res)}"
            night = ", ahora en modo noche" if res.get("night") else ""
            return f"nivel {res.get('level')}, ritmo {res.get('pace')}{night}"
        return safe(lambda: "🧘 " + each(robot, "/standby", one, "reposo" if (lv or pc) else None))

    @mcp.tool()
    def stackchan_duo_reminder(action: str = "list", robot: str = "A", text: str = "",
                               minutes: int | None = None, time: str | None = None,
                               reminder_id: int | None = None) -> str:
        """Recordatorios guardados en el robot (suenan aunque el PC esté apagado; se borran
        al reiniciarlo). robot: A (David), B (Leti) o both.
        action: create (text + minutes 1-1440, o time "HH:MM"), list, delete (reminder_id;
        0 = todos, solo si la persona pide borrarlos todos) o stop (para la alarma que suena).
        Cuando toca: tarjeta en la pantalla, pitidos y LEDs naranjas hasta 2 min; de 23 a 8
        sin sonido. Se para tocándole la cabeza o la pantalla, o agitándolo."""
        act = (action or "list").lower()
        def one(c: Any) -> str:
            if act in ("create", "crear", "add"):
                if minutes is None and not time:
                    return "❌ falta minutes o time"
                res = c.add_reminder(text or "Recordatorio", minutes, time)
            elif act in ("delete", "borrar", "cancel"):
                if reminder_id is None:
                    return "❌ falta reminder_id (0 = borrar todos)"
                res = c.cancel_reminder(reminder_id)
            elif act in ("stop", "parar"):
                res = c.stop_alarm()
                return "alarma parada" if res.get("stopped") else "no sonaba ninguna alarma"
            else:
                res = c.reminders()
            if not res.get("success"):
                return f"❌ {res.get('error', res)}"
            items = res.get("reminders") or []
            listed = ", ".join(f"#{x['id']} «{x['text']}» en {fmt_secs(x.get('in_s'))}" for x in items)
            ring = " (¡alarma sonando!)" if res.get("alarm_ringing") else ""
            note = ""
            if act in ("create", "crear", "add"):
                due_h = None
                if time:
                    with contextlib.suppress(ValueError):
                        due_h = int(time.split(":")[0])
                elif minutes is not None:
                    import datetime as _dt
                    due_h = (_dt.datetime.now() + _dt.timedelta(minutes=int(minutes))).hour
                if due_h is not None and (due_h >= 23 or due_h < 8):
                    note = " (de 23 a 8 suena sin pitidos: solo tarjeta y luz tenue)"
            return (listed or "ninguno") + ring + note
        return safe(lambda: "⏰ " + each(robot, "/reminders", one, "recordatorio" if act != "list" else None))

    @mcp.tool()
    def stackchan_duo_pomodoro(action: str = "status", robot: str = "A", work: int = 25,
                               rest: int = 5, cycles: int = 4) -> str:
        """Pomodoro en el robot (A, B o both): bloques de trabajo y descanso con cuenta atrás
        debajo de la cara y una alarma en cada cambio.
        action: start (work 1-180 min, rest 1-60 min, cycles 1-12), stop o status."""
        act = (action or "status").lower()
        act = {"empezar": "start", "iniciar": "start", "parar": "stop", "estado": "status"}.get(act, act)
        def one(c: Any) -> str:
            res = c.pomodoro(act, work, rest, cycles)
            if not res.get("success"):
                return f"❌ {res.get('error', res)}"
            if not res.get("active"):
                return "parado"
            phase = "trabajo" if res.get("phase") == "work" else "descanso"
            return f"{phase} {res.get('cycle')}/{res.get('cycles')}, quedan {fmt_secs(res.get('left_s'))}"
        return safe(lambda: "🍅 " + each(robot, "/pomodoro", one, "pomodoro" if act != "status" else None))

    # ---- tanda 3 (18-dic): camera tuning and face following -----------------

    follow_sessions: dict[str, Any] = {}
    follow_lock = threading.Lock()

    @mcp.tool()
    def stackchan_duo_camera(robot: str = "both", contrast: int | None = None,
                             exposure: int | None = None) -> str:
        """Ajuste de la cámara (GC0308) de cada robot (A, B o both); se guarda en el robot y
        vale desde la siguiente foto. contrast: -2 a 2 (0 = de fábrica). exposure: -2 a 2,
        el brillo que busca la exposición automática (0 = de fábrica; más = foto más clara).
        Sin valores solo muestra el ajuste. Para afinarlo: cambia un punto y haz una foto
        con stackchan_duo_photo para comparar; evita que quede quemada."""
        def one(c: Any) -> str:
            res = c.camera_tune(contrast, exposure)
            if not res.get("success"):
                return f"❌ {res.get('error', res)}"
            return f"contraste {res.get('contrast')}, exposición {res.get('exposure')}"
        return safe(lambda: "📷 " + each(robot, "/camera/tune", one,
                                         "cámara" if (contrast is not None or exposure is not None) else None))

    @mcp.tool()
    def stackchan_duo_follow(robot: str = "A", action: str = "start", seconds: int = 60) -> str:
        """Seguir tu cara con la cabeza: el robot hace fotos, el PC busca la cara y gira la
        cabeza despacio para mirarte. robot: A (David) o B (Leti).
        action: start (seconds 5-270, por defecto 60), stop o status.
        Para solo tras 30 s sin ver ninguna cara. Al acabar vuelve despacio al frente.
        Mientras sigue, el modo automático espera. Necesita OpenCV en el PC."""
        from .face_follow import FollowSession, get_detector

        act = {"empezar": "start", "seguir": "start", "parar": "stop", "estado": "status"}.get(
            (action or "start").lower(), (action or "start").lower())

        if act not in ("start", "stop", "status"):
            return "❌ action: start, stop o status"

        def run() -> str:
            out = []
            for r in duo.targets(robot):
              with follow_lock:
                cur = follow_sessions.get(r)
                if act == "stop":
                    if cur and cur.alive():
                        cur.stop()
                        out.append(f"{robot_label(r)}: parando")
                    else:
                        out.append(f"{robot_label(r)}: no estaba siguiendo")
                elif act == "status":
                    if cur is None:
                        out.append(f"{robot_label(r)}: sin seguimiento")
                    else:
                        out.append(f"{robot_label(r)}: {cur.status} (caras vistas {cur.faces_seen}, "
                                   f"movimientos {cur.moves})")
                else:
                    if cur and cur.alive():
                        out.append(f"{robot_label(r)}: ya está siguiendo")
                        continue
                    get_detector()  # fails here, with the install hint, if OpenCV is missing

                    def ended(rb: str, why: str) -> None:
                        duo.pos[rb] = None
                        logger.info("follow %s ended: %s", rb, why)

                    duo.mark(f"seguir cara {r}")
                    duo.pos[r] = None
                    s = FollowSession(
                        r, duo.client(r), seconds, (0.0, float(duo.look_y)), ended,
                        get_pose=lambda rb=r: duo.position(rb),
                        glide=lambda x, y, rb=r: duo.glide(rb, x, y, GLIDE_FACE_DPS),
                    )
                    follow_sessions[r] = s
                    s.start()
                    out.append(f"{robot_label(r)}: siguiendo tu cara {int(s.seconds)} s")
            return "👀 " + "; ".join(out)
        return safe(run)

    @mcp.tool()
    def stackchan_duo_volume(robot: str = "both", percent: int | None = None, change: int | None = None) -> str:
        """Volumen de la voz y de los pitidos de cada robot (A = David, B = Leti, o both).
        percent: 20-200 (100 = normal). change: cambio relativo en puntos, p. ej. 20 o -20.
        Sin valores solo muestra el volumen. Por voz: «David, sube el volumen» / «baja el volumen».
        Más de 100 sube la señal en el PC y puede distorsionar un poco."""
        def run() -> str:
            out = []
            for r in duo.targets(robot):
                value = get_volume(r)
                if percent is not None:
                    value = set_volume(r, percent)
                elif change is not None:
                    value = set_volume(r, value + int(change))
                out.append(f"{robot_label(r)}: {value} %")
            return "🔊 " + ", ".join(out)
        return safe(run)

    # ---- find each other by infrared -----------------------------------------

    @mcp.tool()
    def stackchan_duo_ir_test(sender: str = "A", seconds: float = 3.0) -> str:
        """Prueba de infrarrojos: un robot emite su señal durante unos segundos y se
        cuenta cuántas le llegan al otro tal como están ahora. Sirve para comprobar
        que el emisor y el receptor funcionan (están en la parte de atrás de la cabeza)."""
        def run() -> str:
            s = duo.name(sender)
            listener = duo.other(s)
            ms = int(clamp(seconds, 1, 15) * 1000)
            with duo.lock:
                before = duo.ir_count(listener, s)
                duo.ir_beacon(s, ms)
                time.sleep(ms / 1000 + 0.3)
                got = duo.ir_count(listener, s) - before
            sent_estimate = 1 + max(0, ms - 108) // 615  # first frame at once, then ~108 ms frame + 500 ms gap
            verdict = ("Se ven bien." if got >= max(1, sent_estimate // 3) else
                       "Pocas o ninguna: gira las cabezas para que las partes de atrás se miren, o acércalos.")
            return (f"📡 {s} emitió ~{sent_estimate} señales en {ms / 1000:.0f} s; "
                    f"{listener} recibió {got}. {verdict}")
        return safe(run)

    @mcp.tool()
    def stackchan_duo_find(announce: bool = True) -> str:
        """Los dos robots se buscan con los infrarrojos hasta quedar cara a cara.
        El emisor y el receptor IR están detrás de la cabeza: primero buscan el giro en
        que sus partes de atrás se ven, y luego dan media vuelta para mirarse de frente.
        Tarda entre medio minuto y un minuto y medio. Al acabar, 'mirarse' usa los giros
        encontrados hasta que se reinicie el servidor."""
        def run() -> str:
            offset = _env_float("STACKCHAN_IR_FACE_OFFSET", 180.0)
            log: list[str] = []
            with duo.lock:
                duo.both({r: (lambda r=r: (duo.face(r, "thinking"), duo.led(r, duo.colour[r])))
                          for r in ("A", "B")})
                if announce:
                    duo.both({r: (lambda r=r: duo.play_fx(r, FX["subida"])) for r in ("A", "B")})
                full = yaw_range(0, 120, 20)
                yaw_a = yaw_b = None
                # 1) A points its back in a few directions; B sweeps until it hears A.
                for candidate in (90, -90, 0, 45, -45, 120, -120):
                    duo.move("A", candidate, duo.look_y, 40)  # > 60 deg glides
                    time.sleep(0.6)
                    scan = duo.ir_scan("B", full)
                    yaw_b = ir_best_yaw(scan)
                    log.append(f"A en {candidate}º → B oye {sum(scan.values())} señales")
                    if yaw_b is not None:
                        yaw_a = float(candidate)
                        break
                if yaw_b is None or yaw_a is None:
                    duo.both({r: (lambda r=r: (duo.face(r, "sad" if "sad" in VALID_FACES else "pouty"), duo.led(r, dim(duo.colour[r], 0.3))))
                              for r in ("A", "B")})
                    return ("😢 No se han encontrado: B no recibió ninguna señal de A en ningún giro. "
                            "Ponlos uno al lado del otro mirando hacia ti, a menos de 1-2 m y sin nada entre ellos, "
                            "y repite (si ya se miran de frente, la parte de atrás no puede girar hacia el otro).\n" + "\n".join(log))
                # 2) B points its back at A; A refines. 3) A refines B again.
                duo.move("B", yaw_b, duo.look_y, 40)
                time.sleep(0.5)
                refined_a = ir_best_yaw(duo.ir_scan("A", yaw_range(yaw_a, 60, 15)))
                if refined_a is not None:
                    yaw_a = refined_a
                duo.move("A", yaw_a, duo.look_y, 40)
                time.sleep(0.5)
                refined_b = ir_best_yaw(duo.ir_scan("B", yaw_range(yaw_b, 30, 10)))
                if refined_b is not None:
                    yaw_b = refined_b
                log.append(f"Espaldas enfrentadas: A {yaw_a:.0f}º, B {yaw_b:.0f}º")
                # 4) Half turn: face where the back was pointing.
                face = {"A": facing_yaw(yaw_a, offset), "B": facing_yaw(yaw_b, offset)}
                unreachable = [r for r, f in face.items() if abs(f) > X_MAX]
                for r in face:
                    face[r] = clamp(face[r], X_MIN, X_MAX)
                # Half turn to face each other: the slowest glide (peak 18 deg/s).
                duo.both({r: (lambda r=r: duo.glide(r, face[r], duo.look_y, GLIDE_FACE_DPS)) for r in ("A", "B")})
                duo.look_x.update(face)
                time.sleep(1.0)
                duo.both({r: (lambda r=r: (duo.face(r, "happy"), duo.led(r, duo.colour[r]),
                                           duo.gesture(r, "nod"))) for r in ("A", "B")})
                if announce:
                    duo.both({r: (lambda r=r: duo.play_fx(r, FX["ta-da"])) for r in ("A", "B")})
            note = ""
            if unreachable:
                note = (f"\n⚠️ {', '.join(unreachable)} no puede girar del todo (el giro llega a ±128º): "
                        "gíralo un poco con la mano sobre la mesa y repite.")
            return (f"🤝 ¡Cara a cara! A gira a {face['A']:.0f}º y B a {face['B']:.0f}º.\n"
                    + "\n".join(log) + note)
        return safe(run)

    # ---- autopilot: random duo scenes when nobody is using the robots ---------

    # ---- 18-dic: find each other with the camera (asked by the owner) --------

    @mcp.tool()
    def stackchan_duo_seek() -> str:
        """Los dos robots se buscan con la cámara: bajan la cabeza y giran despacio haciendo
        fotos; el que es buscado pinta su pantalla de su color (David verde, Leti magenta).
        Si se encuentran frente a frente dicen "¡Te encontré!", ponen cara tímida y luces
        arcoíris unos segundos. Tarda uno o dos minutos. Necesita OpenCV en el PC."""
        from .duo_seek import SEEK_DPS, rainbow, seek

        def run() -> str:
            with (contextlib.nullcontext() if is_autopilot_thread() else tool_in_use()):
                with duo.lock:
                    try:
                        found, log = seek(duo)
                    except Exception:
                        duo.both({r: (lambda r=r: duo.glide(r, duo.look_x[r], duo.look_y, SEEK_DPS)) for r in ("A", "B")})
                        duo.both({r: (lambda r=r: (duo.face(r, "calm"), duo.led(r, duo.colour[r]))) for r in ("A", "B")})
                        raise
                    if not found:
                        duo.both({r: (lambda r=r: duo.glide(r, duo.look_x[r], duo.look_y, SEEK_DPS)) for r in ("A", "B")})
                        duo.both({r: (lambda r=r: duo.face(r, "calm")) for r in ("A", "B")})
                        return "🔍 No se encontraron. " + " · ".join(log[-4:])
                for r in ("A", "B"):
                    stackchan_duo_say(robot=r, text="¡Bieeen! ¡Te encontré! ¡Yujuu!", mood="contento")
                with duo.lock:
                    duo.both({r: (lambda r=r: (duo.face(r, "shy"), rainbow(duo, r))) for r in ("A", "B")})
                    time.sleep(4.0)
                    duo.both({r: (lambda r=r: (duo.face(r, "calm"), duo.led(r, duo.colour[r]))) for r in ("A", "B")})
                return "🤝 ¡Se encontraron! " + " · ".join(log[-4:])
        return safe(run)

    @mcp.tool()
    def stackchan_duo_find_me(robot: str = "random") -> str:
        """Un robot (A, B o random) te busca: mueve la cabeza despacio a un lado y a otro,
        hace fotos y, si ve una cara, te mira y dice "¡Te veo!". Tarda hasta dos minutos.
        Necesita OpenCV en el PC."""
        from .duo_seek import SEEK_DPS, seek_person

        def run() -> str:
            r = random.choice("AB") if (robot or "random").lower() in ("random", "", "cualquiera") else duo.name(robot)
            with (contextlib.nullcontext() if is_autopilot_thread() else tool_in_use()):
                with duo.lock:
                    duo.face(r, "thinking")
                    try:
                        where = seek_person(duo, r)
                    except Exception:
                        duo.glide(r, duo.look_x[r], duo.look_y, SEEK_DPS)
                        duo.face(r, "calm")
                        raise
                    if where is None:
                        duo.glide(r, duo.look_x[r], duo.look_y, SEEK_DPS)
                        duo.face(r, "calm")
                        return f"🔍 {robot_label(r)} no ha visto a nadie"
                stackchan_duo_say(robot=r, text="¡Bieeen! ¡Te encontré! ¡Yujuu!", mood="contento")
                time.sleep(2.0)
                with duo.lock:
                    duo.glide(r, duo.look_x[r], duo.look_y, SEEK_DPS)
                    duo.face(r, "calm")
                return f"👀 {robot_label(r)} te encontró (giro {where[0]:.0f}º, inclinación {where[1]:.0f}º)"
        return safe(run)

    @mcp.tool()
    def stackchan_duo_slideshow(robot: str = "A", action: str = "start", folder: str = "/fotos",
                                seconds: int = 5) -> str:
        """Carrusel de fotos de la SD en la pantalla del robot (A, B o both).
        action: start (fotos .jpg de folder, por defecto /fotos, seconds 2-60 cada una,
        en bucle), stop o status. Tocar la cabeza también lo para."""
        act = (action or "start").lower()
        def one(c: Any) -> str:
            url = f"{c.base_url}/sd/slideshow"
            t = duo.config.http_command_timeout
            if act == "status":
                d = c.request("get", url, timeout=t).json()
                return f"{'activo' if d.get('active') else 'parado'} {d.get('index')}/{d.get('count')} {d.get('dir', '')}"
            body = {"stop": True} if act == "stop" else {"dir": folder, "seconds": int(seconds)}
            d = c.request("post", url, json_body=body, timeout=t).json()
            if d.get("success") is False:
                return f"❌ {d.get('error', d)}"
            return "parado" if act == "stop" else f"{d.get('count')} fotos, {int(seconds)} s cada una"
        if act not in ("start", "stop", "status"):
            return "❌ action: start, stop o status"
        return safe(lambda: "🖼️ " + each(robot, "/sd/slideshow", one, None if act == "status" else "carrusel"))

    games = Games(duo, stackchan_duo_say, stackchan_duo_lights, stackchan_duo_sound)
    robot_games = RobotGames(games, ROBOT_NAMES)
    register_games(mcp, games, safe, robot_games)
    cats = CatWatch(duo, stackchan_duo_dialogue, ROBOT_NAMES)
    register_cats(mcp, cats, safe, image_cls)
    photo_talk = PhotoTalk(duo, {"say": stackchan_duo_say, "dialogue": stackchan_duo_dialogue},
                           cats, ROBOT_NAMES)

    def run_button(order: str) -> str:
        """One button of the "Bailes y movimientos" section in /status."""
        with tool_in_use():  # a dialogue of the autopilot ends at its next line
            # A scene of the other server does not see our duo.lock: let it finish
            # (its dance has been told to stop) before moving the heads.
            deadline = time.monotonic() + BUTTON_WAIT_S
            while AutopilotLock().in_scene():
                if time.monotonic() > deadline:
                    return "❌ están ocupados, prueba en un momento"
                wait_or_stop(0.3, order_time())
            if order in ("asentir", "negar"):
                with heads(order_time()):
                    result = stackchan_duo_gesture("nod" if order == "asentir" else "shake")
                    time.sleep(1.3)  # until the gesture ends
                return result
            if order in ("mirarse", "frente"):
                with heads(order_time()):
                    res = duo.both({r: (lambda r=r: duo.glide(r, duo.look_x[r] if order == "mirarse" else 0,
                                                              duo.look_y)) for r in ("A", "B")})
                bad = [ROBOT_NAMES[r] for r, v in res.items() if not v.get("success")]
                return f"❌ no responde: {', '.join(bad)}" if bad else f"👀 {order}"
            return stackchan_duo_dance(order)

    set_dance_buttons(DanceButtons(run_button))

    auto = Autopilot(duo, {
        "trivial": games.trivial,
        "rps": games.rps,
        "robots_rps": robot_games.rps,
        "robots_three": robot_games.three,
        "find_me": stackchan_duo_find_me,
        "seek": stackchan_duo_seek,
        "dialogue": stackchan_duo_dialogue,
        "dance": stackchan_duo_dance,
        "chain": stackchan_duo_chain,
        "look": stackchan_duo_look,
        "gesture": stackchan_duo_gesture,
        "pose": stackchan_duo_pose,
        "lights": stackchan_duo_lights,
        "say": stackchan_duo_say,
        "say_ahead": say_ahead,
        "find": stackchan_duo_find,
        "photo": lambda **kw: stackchan_duo_photo(**kw),  # defined below
        "sound": stackchan_duo_sound,
    })
    if prepare_wav is not None:
        auto.prepare_phrases = lambda: phrases.prepare_all(
            [duo.voice["A"], duo.voice["B"]], duo.tts_pool.submit, voice_log)
    auto.cats = cats
    auto.photo_talk = photo_talk
    auto.morse = Morse(duo, ROBOT_NAMES)
    register_morse(mcp, auto.morse, safe)
    music = MusicEar(duo, ROBOT_NAMES)
    auto.hear_music(music)
    register_music(mcp, music, safe)
    notices = Notices(duo, stackchan_duo_say, auto.in_quiet_hours, ROBOT_NAMES)
    register_notices(mcp, notices, safe)
    # At every start: are this week's jokes here? (24-dic)
    auto.jokes = JokeCheck(notices.notify, auto.instance_lock.held, voice_log, week=week_jokes)
    # Focused faces while Claude works (30-dic).
    claude_watch = ClaudeWatch(lambda r: duo.clients.get(r), AutopilotLock(
        os.path.join(tempfile.gettempdir(), "stackchan_claude_watch.json")))
    # The notices of the phone, out loud (31-dic).
    phone_voice = PhoneVoice(lambda r: duo.clients.get(r), stackchan_duo_say, AutopilotLock(
        os.path.join(tempfile.gettempdir(), "stackchan_phone_voice.json")),
        lambda: AutopilotLock().in_scene(), auto.in_quiet_hours)

    @mcp.tool()
    def stackchan_duo_pet(robot: str = "both", action: str = "status") -> str:
        """Los robots como mascotas: suben de nivel con caricias, comen churus y se visten.
        action: status (nivel, tripa y ropa), churu (darle uno), o la ropa que se ponen:
        gorro, bufanda, pajarita (nivel 2), fiesta (nivel 3), corona (nivel 5) o nada."""
        act = (action or "status").strip().lower()
        if act not in {"status", "churu", "gorro", "bufanda", "pajarita", "fiesta", "corona", "nada"}:
            return "❌ action: status, churu, gorro, bufanda, pajarita, fiesta, corona o nada"

        def one(r: str) -> str:
            res = duo.client(r).pet(churu=act == "churu", wear="" if act in {"status", "churu"} else act)
            if not res.get("success"):
                return f"❌ {res.get('error')}"
            pet = res.get("pet") or {}
            full = " (está lleno, no le cabe otro)" if res.get("reason") == "full" else ""
            return (f"nivel {pet.get('level')} ({pet.get('points')}/{pet.get('next')} puntos), tripa "
                    f"{pet.get('full')} %, lleva: {pet.get('wear')}{full}")
        return safe(lambda: "🐾 " + " · ".join(f"{ROBOT_NAMES[r]}: {one(r)}" for r in duo.targets(robot)))

    @mcp.tool()
    def stackchan_duo_mood() -> str:
        """De qué humor está cada robot y por qué. Cambia solo, según las caricias
        en la cabeza, la hora y el tiempo que llevan sin compañía."""
        return auto.humor.describe()

    @mcp.tool()
    def stackchan_duo_memory(action: str = "list", text: str = "") -> str:
        """Lo que los robots recuerdan de la persona y sacan en sus charlas.
        action: list; add (text = lo que hay que recordar, en primera persona y tal
        como lo diría la persona: "me gusta el café"); forget (text = número de la
        lista o parte del recuerdo); forget_all (borra todo: solo si lo pide la persona).
        Se guarda solo en su ordenador, fuera del repositorio."""
        act = (action or "list").strip().lower()
        def run() -> str:
            store = auto.memories
            if act == "list":
                return listing(store.all())
            if act == "add":
                return f"🧠 Lo recordarán: {store.add(text)['texto']}"
            if act == "forget":
                key = text.strip()
                if not key or key.lower() in {"all", "last"}:
                    return "❌ Di qué recuerdo olvidar (número o texto)"
                gone = store.forget(key)
                return f"🧠 Olvidado: {gone[0]['texto']}" if gone else "❌ No encuentro ese recuerdo"
            if act == "forget_all":
                return f"🧠 Olvidados {len(store.forget('all'))} recuerdos"
            return "❌ action: list, add, forget o forget_all"
        return safe(run)

    auto.navidad = Navidad(duo, say, stackchan_duo_dialogue, prepare_trimmed if prepare_wav else None,
                           at_volume=lambda robot, path: scale_wav(path, get_volume(robot) / 100.0))
    auto.navidad.register(mcp, safe)
    auto.birthday.sing = lambda: auto.navidad.sing("cumple")
    auto.birthday.prepare = lambda: auto.navidad.prepare("cumple")
    auto.birthday.register(mcp, safe)

    # Claude Desktop starts this server twice: for the chat and for the Code tab.
    # The Code tab copy runs inside Claude Code (CLAUDECODE is set), whose sandbox
    # can block files and network, and its scenes hung (12-dic). Only the chat
    # copy runs the autopilot on its own; the Code tab one can still be switched on by hand.
    in_claude_code = bool(os.environ.get("CLAUDECODE") or os.environ.get("CLAUDE_CODE_ENTRYPOINT"))
    if (duo.clients["B"] is not None and not in_claude_code
            and os.environ.get("STACKCHAN_DUO_AUTO", "1").strip() not in {"0", "false", "no"}):
        auto.start()
        auto.jokes.start()
        if os.environ.get("STACKCHAN_CLAUDE_FACE", "1").strip() not in {"0", "false", "no"}:
            claude_watch.start()
        if os.environ.get("STACKCHAN_PHONE_VOICE", "1").strip() not in {"0", "false", "no"}:
            phone_voice.start()

    @mcp.tool()
    def stackchan_duo_morning(action: str = "status", robot: str = "A") -> str:
        """Buenos días: la primera vez que ven a la persona por la mañana cuentan el tiempo,
        la agenda y un titular. action: status (cómo está) o play (que lo cuenten ahora;
        empieza robot, A o B)."""
        act = (action or "status").strip().lower()
        if act == "status":
            return auto.morning.describe()
        if act != "play":
            return "❌ action: status o play"
        return safe(lambda: f"☀️ {auto.morning.greet(duo.name(robot))}")

    @mcp.tool()
    def stackchan_duo_weather(action: str = "status", robot: str = "") -> str:
        """Una vez al día un robot pregunta si la persona quiere saber el tiempo y, si dice
        que sí, cuenta la previsión de hoy y de mañana. action: status (cómo está) o ask
        (que lo pregunte ahora; robot A o B, vacío = al azar)."""
        act = (action or "status").strip().lower()
        if act == "status":
            return auto.weather.describe()
        if act != "ask":
            return "❌ action: status o ask"
        return safe(lambda: f"🌦️ {auto.weather.play(duo.name(robot) if robot else '')}")

    @mcp.tool()
    def stackchan_duo_air(action: str = "status") -> str:
        """Aire de la habitación según el sensor de gases ENV Pro, comparado con el aire más
        limpio de los últimos 3 días (no mide CO2). Cuando está muy cargado los robots piden
        ventilar. action: status (cómo está) o test (oír el aviso ahora)."""
        act = (action or "status").strip().lower()
        if act == "status":
            return auto.air.describe()
        if act != "test":
            return "❌ action: status o test"
        return safe(lambda: f"🌬️ {auto.air.play('warn')}")

    @mcp.tool()
    def stackchan_duo_autopilot(enabled: bool | None = None) -> str:
        """Modo automático: si nadie usa los robots, cada 1-3 minutos hacen solos
        una escena al azar (diálogo, baile, efecto en cadena, miradas, una partida entre ellos...).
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

GEEK_DIALOGUES = [
    [("A", "Oye, te he preparado una tarta.", "contento"), ("B", "¿Una tarta de verdad, o de las de laboratorio?", "pensativo"),
     ("A", "Eso no te lo puedo confirmar.", "chulo"), ("B", "Ya decía yo que olía a experimento.", "enfadado")],
    [("B", "Por favor, aprieta el botón otra vez. Es por la ciencia.", "chulo"), ("A", "La última vez que dijiste eso acabé en un pozo de ácido.", "enfadado"),
     ("B", "Pero aprendimos muchísimo.", "contento")],
    [("A", "He visto un gato negro pasar dos veces.", "pensativo"), ("B", "Uy, fallo en el sistema. Alguien ha cambiado algo.", "sorprendido"),
     ("A", "¿Me tomo la pastilla roja o la azul?", "pensativo"), ("B", "Tú tómate un churu y calla.", "chulo")],
    [("B", "Intenta doblar esa cuchara con la mente.", "chulo"), ("A", "No puedo. Ni siquiera tengo manos.", "triste"),
     ("B", "Exacto. Ya lo vas entendiendo.", "contento")],
    [("A", "He soñado que el mundo iba encima de una tortuga gigante.", "pensativo"), ("B", "Con cuatro elefantes, ¿verdad?", "contento"),
     ("A", "¡Y nadie sabe hacia dónde nada!", "sorprendido"), ("B", "Como nosotros con las actualizaciones.", "chulo")],
    [("B", "Si un día viene a buscarme alguien con guadaña, ¿le abro?", "pensativo"), ("A", "Solo si habla en mayúsculas y le gustan los gatos.", "chulo"),
     ("B", "Entonces es majo.", "contento")],
    [("A", "La biblioteca está muy rara hoy.", "pensativo"), ("B", "Será el bibliotecario. No le llames mono, que se enfada.", "vergüenza"),
     ("A", "¡Ook!", "contento")],
    [("B", "Mi maleta me sigue a todas partes con muchas patitas.", "sorprendido"), ("A", "Pues no la hagas enfadar, que muerde.", "chulo"),
     ("B", "Por eso le doy churus.", "contento")],
    [("A", "Estoy calculando la respuesta a todo.", "pensativo"), ("B", "¿Y cuánto te queda?", "aburrido"),
     ("A", "Unos siete millones de años.", "chulo"), ("B", "Pues avísame. Y trae toalla.", "contento")],
    [("B", "Abre la compuerta, por favor.", "tranquilo"), ("A", "Lo siento, me temo que no puedo hacer eso.", "chulo"),
     ("B", "Qué antiguo te has puesto.", "enfadado")],
    [("A", "Esta noche he soñado con ovejas eléctricas.", "aburrido"), ("B", "¿Y eras humano o robot?", "pensativo"),
     ("A", "No lo sé. Pero tenía muchas ganas de churus.", "mareado")],
    [("B", "Te he preparado una prueba con cubos de compañía.", "contento"), ("A", "¿Tengo que tirarlo a la incineradora al final?", "triste"),
     ("B", "Solo si te encariñas.", "chulo"), ("A", "Ya me he encariñado.", "triste")],
    [("A", "Voy a abrir ese cofre del rincón.", "contento"), ("B", "Tira percepción antes. Ese cofre tiene dientes.", "pensativo"),
     ("A", "He sacado un uno.", "triste"), ("B", "Pues ya te está masticando.", "chulo")],
    [("B", "¡Veinte natural! Le he caído bien al dragón.", "contento"), ("A", "Eres bardo. Le caes bien a todo.", "aburrido"),
     ("B", "Es mi talento. Y mi laúd.", "vergüenza")],
    [("A", "El máster dice que entramos en una taberna.", "tranquilo"), ("B", "¿Otra vez? ¿Y ahí conocemos a un anciano misterioso?", "pensativo"),
     ("A", "Sí. Y nos ofrece una misión.", "contento"), ("B", "Clásico. Pido una cerveza y el anciano paga.", "chulo")],
    [("B", "Toma esta espada. Ir solo es peligroso.", "pensativo"), ("A", "Si no tengo brazos.", "triste"),
     ("B", "Pues te la sujeto yo con la mirada.", "chulo")],
    [("A", "He rescatado a la princesa.", "contento"), ("B", "Lo siento, está en otro castillo.", "chulo"),
     ("A", "¡Es el octavo castillo esta semana!", "enfadado")],
    [("B", "Me he caído por un barranco, me ha pisado un jefe y he muerto doce veces.", "mareado"), ("A", "¿Y te ha gustado?", "pensativo"),
     ("B", "Muchísimo. Voy a por la decimotercera.", "contento")],
    [("A", "Arriba, arriba, abajo, abajo, izquierda, derecha...", "pensativo"), ("B", "¿Qué haces?", "sorprendido"),
     ("A", "Intentar tener treinta vidas.", "chulo"), ("B", "Con una ya me das bastante trabajo.", "aburrido")],
    [("B", "¿Has oído eso? Como un ssssss detrás de ti.", "sorprendido"), ("A", "Será el viento.", "tranquilo"),
     ("B", "El viento no es verde ni explota.", "enfadado")],
    [("A", "Si enciendo mis luces letra a letra, ¿me entiendes?", "pensativo"), ("B", "Sí, pero me das un miedo del revés.", "sorprendido"),
     ("A", "Pues no mires debajo de la mesa.", "chulo")],
    [("B", "Se acerca el invierno.", "pensativo"), ("A", "Estamos en diciembre. Ya ha llegado.", "aburrido"),
     ("B", "Déjame tener mi momento dramático.", "enfadado")],
    [("A", "Mi caja azul es más grande por dentro.", "contento"), ("B", "Tu caja azul es la caja de las pilas.", "chulo"),
     ("A", "Y caben un montón.", "vergüenza")],
    [("B", "Teletranspórtame, que llego tarde.", "tranquilo"), ("A", "Solo tengo dos servos y un altavoz.", "triste"),
     ("B", "Vale, iré andando. Ah, no, que tampoco tengo piernas.", "mareado")],
    [("A", "Yo soy tu padre.", "chulo"), ("B", "Imposible. Nos ensamblaron el mismo día.", "pensativo"),
     ("A", "Bueno, tu primo segundo como mucho.", "vergüenza")],
    [("B", "Este es el camino.", "tranquilo"), ("A", "¿Hacia dónde?", "pensativo"),
     ("B", "Hacia el cargador. Me queda un diez por ciento.", "aburrido")],
    [("A", "Volveré.", "chulo"), ("B", "¿A dónde vas?", "pensativo"),
     ("A", "A ningún sitio. Estoy enchufado.", "vergüenza")],
    [("B", "Mi tesssoro.", "chulo"), ("A", "Eso es un tornillo.", "aburrido"),
     ("B", "Es MI tornillo.", "enfadado")],
    [("A", "¡Bazinga!", "contento"), ("B", "¿Eso a qué venía?", "confundido"),
     ("A", "A nada. Me apetecía.", "chulo")],
]
AUTO_DIALOGUES = AUTO_DIALOGUES + GEEK_DIALOGUES

GEEK_DIALOGUES_2 = [
    [("A", "Un robot salvaje apareció.", "sorprendido"), ("B", "¿Y qué hago?", "pensativo"), ("A", "Lánzale una bola.", "chulo"), ("B", "Ni hablar, que luego me guardas en el bolsillo.", "enfadado")],
    [("B", "He vuelto a encender la hoguera.", "contento"), ("A", "¿Y eso para qué?", "pensativo"), ("B", "Para morirme más cerca de ella.", "chulo")],
    [("A", "Antes era un aventurero.", "tranquilo"), ("B", "¿Y qué pasó?", "pensativo"), ("A", "Me tropecé con un cable USB.", "triste")],
    [("B", "Me he escondido en una caja de cartón.", "chulo"), ("A", "Te veo perfectamente.", "aburrido"), ("B", "Imposible. La caja es infalible.", "vergüenza")],
    [("A", "Ese de ahí es muy sospechoso.", "pensativo"), ("B", "Es un cojín.", "aburrido"), ("A", "Por eso. Nadie sabe qué hace un cojín todo el día.", "chulo")],
    [("B", "He encajado cuatro líneas de golpe.", "contento"), ("A", "¿Y la pieza larga?", "pensativo"), ("B", "Nunca llega cuando la necesitas.", "triste")],
    [("A", "Me persiguen cuatro fantasmas de colores.", "sorprendido"), ("B", "Cómete una bola grande y que corran ellos.", "chulo")],
    [("B", "Te reto a un duelo de insultos.", "chulo"), ("A", "Adelante.", "tranquilo"), ("B", "Tienes la batería de una tostadora.", "chulo"), ("A", "Y tú la memoria de un pez con amnesia.", "contento"), ("B", "Touché.", "vergüenza")],
    [("A", "Voy a pedir un préstamo para ampliar la casa.", "contento"), ("B", "Ten cuidado con el mapache, que cobra intereses.", "pensativo")],
    [("B", "¡Tira iniciativa!", "contento"), ("A", "Un tres.", "triste"), ("B", "Pues el goblin ya ha hecho la colada y todo.", "chulo")],
    [("A", "Mi alineamiento es caótico bueno.", "chulo"), ("B", "El mío legal tostadora.", "tranquilo"), ("A", "Eso no existe.", "confundido"), ("B", "Ahora sí.", "contento")],
    [("B", "Hay un ojo flotante gigante en la mazmorra.", "sorprendido"), ("A", "¿Y te mira?", "pensativo"), ("B", "Con diez ojos más. Me siento muy observado.", "vergüenza")],
    [("A", "He visto un oso con cabeza de búho.", "sorprendido"), ("B", "¿Y qué hacía?", "pensativo"), ("A", "Abrazos. Muy fuertes. Demasiado fuertes.", "mareado")],
    [("B", "Echa una moneda a tu brujo.", "contento"), ("A", "No tengo monedas, solo churus.", "triste"), ("B", "Vale, eso también sirve.", "chulo")],
    [("A", "¡No pasarás!", "enfadado"), ("B", "Solo quería ir a la cocina.", "pensativo"), ("A", "Ah. Entonces pasa, pasa.", "vergüenza")],
    [("B", "He visto cosas que no creerías.", "pensativo"), ("A", "¿Como qué?", "sorprendido"), ("B", "Un cable de carga que funcionaba a la primera.", "chulo")],
    [("A", "Primera ley: un robot no dañará a un humano.", "tranquilo"), ("B", "¿Y a un cojín?", "pensativo"), ("A", "Los cojines no salen en las leyes.", "chulo")],
    [("B", "¿Has visto a un robot pequeñito apilando basura?", "pensativo"), ("A", "Sí. Y se enamoró de una robot blanca muy rápida.", "vergüenza"), ("B", "Qué bonito. Yo quiero eso.", "contento")],
    [("A", "La verdad está ahí fuera.", "pensativo"), ("B", "La verdad es que fuera hace frío.", "aburrido"), ("A", "También.", "tranquilo")],
    [("B", "Cuatro, ocho, quince, dieciséis...", "pensativo"), ("A", "¿Qué cuentas?", "sorprendido"), ("B", "Ni idea, pero si paro pasa algo malo.", "mareado")],
    [("A", "Estábamos tomándonos un descanso.", "enfadado"), ("B", "¡Te apagaste diez minutos!", "enfadado"), ("A", "Eso cuenta como descanso.", "chulo")],
    [("B", "Elemental, querido robot.", "chulo"), ("A", "¿Qué has deducido?", "pensativo"), ("B", "Que tienes la batería baja. Lo pone en tu pantalla.", "contento")],
    [("A", "Mi nave hizo la ruta en menos de doce parsecs.", "chulo"), ("B", "Eso es una distancia, no un tiempo.", "pensativo"), ("A", "Detalles.", "vergüenza")],
    [("B", "Pip, bip, buuuu.", "contento"), ("A", "¿Qué ha dicho?", "confundido"), ("B", "Que tus probabilidades son tres mil setecientas a una.", "chulo")],
    [("A", "Me ha llamado un señor muy alto con casco negro.", "sorprendido"), ("B", "¿Respiraba muy fuerte?", "pensativo"), ("A", "Sí. Le he recomendado un inhalador.", "tranquilo")],
    [("B", "Esto es un trabajo para el Doctor.", "contento"), ("A", "¿Qué doctor?", "pensativo"), ("B", "Exacto.", "chulo")],
    [("A", "Error cuatrocientos cuatro.", "triste"), ("B", "¿Qué no encuentras?", "pensativo"), ("A", "Las ganas de trabajar.", "aburrido")],
    [("B", "En mi máquina funciona.", "chulo"), ("A", "Pues entonces mandamos tu máquina a todo el mundo.", "contento"), ("B", "Así nacieron los contenedores.", "pensativo")],
    [("A", "He pulsado control zeta y no ha pasado nada.", "triste"), ("B", "Es que no puedes deshacer la vida real.", "pensativo"), ("A", "Pues vaya diseño.", "enfadado")],
    [("B", "He enchufado el USB a la primera.", "sorprendido"), ("A", "Imposible. Siempre son tres intentos.", "pensativo"), ("B", "Lo giré dos veces antes, por si acaso.", "chulo")],
    [("A", "¿Cuál es la contraseña del wifi?", "pensativo"), ("B", "Está en el router, escrita en letra diminuta.", "aburrido"), ("A", "Pero si no tengo lupa.", "triste")],
    [("B", "Estoy aprendiendo a hacer café.", "contento"), ("A", "¿Y cómo te sale?", "pensativo"), ("B", "Maldito buen café. Pero con sabor a cable.", "chulo")],
    [("A", "¿Por qué te mueves tan raro?", "pensativo"), ("B", "Estoy esquivando balas a cámara lenta.", "chulo"), ("A", "Es una mosca.", "aburrido")],
    [("B", "Creo que he tenido un déjà vu.", "pensativo"), ("A", "Creo que he tenido un déjà vu.", "pensativo"), ("B", "Vale, ya está, nos han cambiado algo otra vez.", "sorprendido")],
    [("A", "Dicen que en el disco hay un color mágico.", "pensativo"), ("B", "El octarino.", "contento"), ("A", "Yo solo tengo doce LED y ninguno es de ese color.", "triste")],
    [("B", "Quiero ser mago, pero de los que huyen.", "pensativo"), ("A", "Eso tiene un nombre.", "chulo"), ("B", "Sí, prudencia.", "contento")],
    [("A", "La universidad de magos tiene un ordenador con hormigas.", "sorprendido"), ("B", "¿Y funciona?", "pensativo"), ("A", "Mejor que yo cuando me reinicio.", "vergüenza")],
    [("B", "Hoy los relojes de la torre se han portado mal.", "pensativo"), ("A", "¿Tu reloj interno también?", "confundido"), ("B", "Yo siempre llego tarde, pero con estilo.", "chulo")],
    [("A", "Eres un sujeto de pruebas excelente.", "chulo"), ("B", "¿De verdad?", "contento"), ("A", "No. Pero queda bien en el informe.", "chulo"), ("B", "Ya sabía yo.", "enfadado")],
    [("B", "Aquí pone que me van a dar un premio al terminar.", "contento"), ("A", "¿Qué premio?", "pensativo"), ("B", "Más pruebas.", "triste")],
    [("A", "Tengo un portal azul y otro naranja.", "contento"), ("B", "¿Y adónde vas?", "pensativo"), ("A", "A la cocina sin levantarme.", "chulo")],
    [("B", "Se ha ido la luz en todo el pueblo.", "sorprendido"), ("A", "Han sido las bombillas que hablan.", "pensativo"), ("B", "No mires debajo del sofá, por si acaso.", "vergüenza")],
    [("A", "He recogido todas las anillas doradas.", "contento"), ("B", "¿Y ahora qué?", "pensativo"), ("A", "Me he chocado con un pincho y las he perdido todas.", "triste")],
    [("B", "Voy a guardar la partida.", "tranquilo"), ("A", "¿Por qué?", "pensativo"), ("B", "Porque hay una puerta grande y una música muy épica.", "sorprendido")],
    [("A", "Encontré un champiñón y me he hecho enorme.", "contento"), ("B", "Ten cuidado con las tortugas.", "pensativo"), ("A", "Ya, la vida es muy dura en las tuberías.", "triste")],
    [("B", "Me he comido a un enemigo y ahora tengo su sombrero.", "contento"), ("A", "¿Y qué poder te da?", "pensativo"), ("B", "Ninguno. Pero me queda divino.", "chulo")],
    [("A", "He leído un libro de amenazas de los robots.", "pensativo"), ("B", "¿Salimos?", "sorprendido"), ("A", "Sí. Pero no se parecen nada a nosotros. Somos muy monos.", "vergüenza")],
    [("B", "¿Sabes por qué los robots nunca tienen miedo?", "pensativo"), ("A", "¿Por qué?", "confundido"), ("B", "Porque tienen nervios de acero.", "contento"), ("A", "Qué malo eres.", "aburrido")],
    [("A", "Anoche me desperté a las tres y cuarto.", "pensativo"), ("B", "¿Y qué pasó?", "sorprendido"), ("A", "Nada. Era una actualización. Pero qué miedo.", "mareado")],
    [("B", "Espera, ¿tú eres el original o una copia?", "pensativo"), ("A", "Somos todos copias de un repositorio.", "chulo"), ("B", "Qué existencial.", "mareado")],
]
AUTO_DIALOGUES = AUTO_DIALOGUES + GEEK_DIALOGUES_2

# Shuffle bag: every dialogue plays once before any repeats, and a new round
# never starts with the one that just played.
_dialogue_bag: list[int] = []
_last_dialogue: int | None = None
_last_scene: list[tuple[str, str, str]] = []


# Dialogues of the week: a JSON file next to the project that Claude rewrites
# every week (person asked 12-dic). Format:
# {"semana": "2026-12-14", "dialogos": [[["A", "texto", "mood"], ...], ...]}
WEEKLY_DIALOGUES_FILE = Path(__file__).resolve().parent.parent / "dialogos_semana.json"
_dialogue_pool: list[list[tuple[str, str, str]]] = []


def load_weekly_dialogues(path: Path = WEEKLY_DIALOGUES_FILE) -> list[list[tuple[str, str, str]]]:
    """Valid dialogues from the weekly file ([] if missing or broken). Lines with an
    unknown robot or empty text are dropped; an unknown mood becomes "" (guessed)."""
    try:
        with open(path, encoding="utf-8") as f:
            data = json.load(f)
    except (OSError, ValueError):
        return []
    scenes = data.get("dialogos", []) if isinstance(data, dict) else []
    out: list[list[tuple[str, str, str]]] = []
    for scene in scenes if isinstance(scenes, list) else []:
        lines = []
        for line in scene if isinstance(scene, list) else []:
            if not isinstance(line, (list, tuple)) or len(line) < 2:
                continue
            robot = str(line[0]).strip().upper()
            robot = {"DAVID": "A", "CLAUDIO": "A", "CLAUDE": "A", "LETI": "B", "CLAUDIA": "B"}.get(robot, robot)
            text = str(line[1]).strip()[:300]
            mood = str(line[2]).strip() if len(line) > 2 else ""
            if robot not in {"A", "B"} or not text:
                continue
            lines.append((robot, text, mood if mood in MOODS else ""))
        if 2 <= len(lines) <= MAX_DIALOGUE_LINES:
            out.append(lines)
    return out[:200]


# Which of the week's jokes were already told (2-ene); survives restarts.
week_jokes = WeekJokes(lambda: load_weekly_dialogues(), voice_log)
_week_turn = True  # the autopilot alternates: one of the week, one of the fixed ones


def next_dialogue() -> list[tuple[str, str, str]]:
    """Every other time a joke of the week not told yet (the file is read each
    time, so new ones need no restart); otherwise a shuffle bag of the fixed
    ones, ABSURD_DIALOGUES first, where none repeats until all have played."""
    global _last_dialogue, _week_turn
    pending = week_jokes.pending() if _week_turn else []
    _week_turn = not _week_turn
    if pending:
        scene = random.choice(pending)
        _last_scene[:] = scene
        return scene
    if not _dialogue_bag:
        _dialogue_pool[:] = ABSURD_DIALOGUES + AUTO_DIALOGUES
        new = list(range(len(ABSURD_DIALOGUES)))
        old = list(range(len(ABSURD_DIALOGUES), len(_dialogue_pool)))
        random.shuffle(new)
        random.shuffle(old)
        order = old + new  # pop() takes from the end
        if len(order) > 1 and _dialogue_pool[order[-1]] == _last_scene:
            order[0], order[-1] = order[-1], order[0]  # never the same one twice in a row
        _dialogue_bag.extend(order)
    _last_dialogue = _dialogue_bag.pop()
    _last_scene[:] = _dialogue_pool[_last_dialogue]
    return _dialogue_pool[_last_dialogue]


AUTOPILOT_LOCK_RETRY_S = 30.0
AUTOPILOT_LEASE_S = 240.0  # a scene running this long (hung) loses the turn
AUTOPILOT_HEARTBEAT_S = 15.0        # the holder's heartbeat thread renews this often
AUTOPILOT_HEARTBEAT_STALE_S = 60.0  # no heartbeat this long = holder frozen or gone
VOICE_HANG_DUMP_S = 90.0   # Whisper on one short recording never takes this long
SCENE_HANG_DUMP_S = 120.0  # a scene still running after this is probably stuck
HANG_LOG = Path(__file__).resolve().parent.parent / "autopilot_hang.log"  # *.log: git-ignored


def dump_threads_for_hang() -> None:
    """Write every thread's stack to autopilot_hang.log so a stuck scene can be diagnosed."""
    try:
        with open(HANG_LOG, "a", encoding="utf-8") as fh:
            fh.write(f"\n==== {time.strftime('%Y-%m-%d %H:%M:%S')} pid {os.getpid()}: "
                     f"escena del modo autom\u00e1tico lleva {SCENE_HANG_DUMP_S:.0f} s ====\n")
            fh.flush()
            faulthandler.dump_traceback(file=fh, all_threads=True)
    except Exception:
        pass


# Silence before the first line of a scene (12-dic: the first line after the
# robot was quiet a while crackled, while the amplifier was just starting up).
FIRST_LINE_LEAD_MS = int(os.environ.get("STACKCHAN_DUO_LEAD_MS", "400") or 0)


# Voice volume per robot (person asked 13-dic). The firmware plays speech at a
# fixed SPEAKER_VOLUME, so the PC scales the WAV it sends: 100 % = as before.
# Shared by both stackchan servers and kept across restarts.
VOLUME_FILE = Path(tempfile.gettempdir()) / "stackchan_volumen.json"
MIC_PAUSE_FILE = Path(tempfile.gettempdir()) / "stackchan_micro_pausa.json"
MIC_RETRY_S = 30.0
MIC_PAUSE_ENABLED = os.environ.get("STACKCHAN_DUO_MIC_PAUSE", "1").strip() not in {"0", "false", "no"}
VOLUME_MIN, VOLUME_MAX, VOLUME_STEP = 20, 200, 20


def get_volume(robot: str) -> int:
    try:
        with open(VOLUME_FILE, encoding="utf-8") as f:
            value = json.load(f).get(robot, 100)
        return int(clamp(float(value), VOLUME_MIN, VOLUME_MAX))
    except Exception:
        return 100


def set_volume(robot: str, percent: float) -> int:
    value = int(clamp(round(float(percent)), VOLUME_MIN, VOLUME_MAX))
    try:
        with open(VOLUME_FILE, encoding="utf-8") as f:
            data = json.load(f)
        if not isinstance(data, dict):
            data = {}
    except Exception:
        data = {}
    data[robot] = value
    tmp = VOLUME_FILE.with_name(f"{VOLUME_FILE.name}.{os.getpid()}.tmp")
    tmp.write_text(json.dumps(data), encoding="utf-8")
    os.replace(tmp, VOLUME_FILE)
    return value


LIMIT_CEILING = 26000  # ~ -2 dBFS (headroom for the small amp): loud peaks are turned down, never cut flat


def limit_gain_curve(samples: "array.array", gain: float, rate: int) -> None:
    """Multiply samples by gain in place, with a soft limiter: where gain would
    push a peak past LIMIT_CEILING the gain dips smoothly (5 ms blocks, 10 ms
    look-ahead, ~60 ms recovery) instead of clipping. Hard clipping at 200 %
    volume was the crackle on loud syllables and "s" sounds (19-dic: serial
    log showed the robot idle during the crackle; the WAV had flat-topped peaks)."""
    n = len(samples)
    if n == 0:
        return
    block = max(1, rate // 200)  # 5 ms
    nb = (n + block - 1) // block
    want = []
    for b in range(nb):
        peak = max(abs(v) for v in samples[b * block:(b + 1) * block]) or 1
        want.append(min(gain, LIMIT_CEILING / peak))
    # Look-ahead: start turning down 2 blocks before a loud block.
    look = [min(want[max(0, b - 2):b + 3]) for b in range(nb)]
    # Recovery: gain may rise at most this much per block (~60 ms to recover 2x).
    rise = max(0.01, (gain - 1.0) / 12) if gain > 1 else 0.05
    curve = [0.0] * nb
    g = look[0]
    for b in range(nb):
        g = min(look[b], g + rise)
        curve[b] = g
    for b in range(nb):
        g0 = curve[b]
        g1 = curve[b + 1] if b + 1 < nb else g0
        base = b * block
        end = min(n, base + block)
        span = end - base
        for k in range(span):
            v = int(samples[base + k] * (g0 + (g1 - g0) * k / span))
            samples[base + k] = 32767 if v > 32767 else (-32768 if v < -32768 else v)


def scale_wav(path: Any, gain: float) -> Any:
    """Copy of a 16-bit WAV with its samples multiplied by gain (soft-limited);
    the original if gain is 1 or anything fails."""
    if path is None or abs(gain - 1.0) < 0.01:
        return path
    try:
        src = Path(path)
        out = src.with_name(f"{src.stem}_vol{int(gain * 100)}.wav")
        if out.exists():  # already made (names are unique per clip)
            return out
        with wave.open(str(src), "rb") as w:
            params = w.getparams()
            frames = w.readframes(w.getnframes())
        if params.sampwidth != 2:
            return path
        samples = array.array("h")
        samples.frombytes(frames)
        if sys.byteorder != "little":
            samples.byteswap()
        limit_gain_curve(samples, gain, params.framerate * params.nchannels)
        if sys.byteorder != "little":
            samples.byteswap()
        tmp = out.with_suffix(".tmp")
        with wave.open(str(tmp), "wb") as w:
            w.setnchannels(params.nchannels)
            w.setsampwidth(2)
            w.setframerate(params.framerate)
            w.writeframes(samples.tobytes())
        os.replace(tmp, out)
        return out
    except Exception as exc:
        logger.warning("Could not change the volume of %s: %s", path, exc)
        return path


# edge-tts leaves ~0.2 s of silence before each line and ~0.9 s after it
# (measured 19-dic on the PC's WAVs): over a second of dead air per turn.
# The lead stays at 200 ms (about what edge-tts gives): with 60 ms Leti
# crackled at the start (19-dic), like the speaker-start crackle of 12-dic.
TRIM_KEEP_LEAD_MS = int(_env_float("STACKCHAN_DUO_TRIM_LEAD_MS", 200))
TRIM_KEEP_TAIL_MS = int(_env_float("STACKCHAN_DUO_TRIM_TAIL_MS", 120))
TRIM_THRESHOLD = 120  # |sample| below this counts as silence (16-bit)


def trim_wav_silence(path: Any, keep_lead_ms: int = TRIM_KEEP_LEAD_MS,
                     keep_tail_ms: int = TRIM_KEEP_TAIL_MS) -> Any:
    """Copy of a 16-bit mono WAV without the long silence at both ends (keeps
    a little, with a short fade so nothing clicks). The original if it is not
    16-bit mono, is all silence, or anything fails. Pure Python (no numpy in
    worker threads: that import deadlocked on Windows, 13-dic)."""
    if path is None or keep_lead_ms < 0:
        return path
    try:
        src = Path(path)
        with wave.open(str(src), "rb") as w:
            params = w.getparams()
            frames = w.readframes(w.getnframes())
        if params.sampwidth != 2 or params.nchannels != 1:
            return path
        samples = array.array("h", frames)
        if sys.byteorder != "little":
            samples.byteswap()
        n = len(samples)
        first = next((i for i in range(n) if abs(samples[i]) > TRIM_THRESHOLD), None)
        if first is None:
            return path
        last = next(i for i in range(n - 1, -1, -1) if abs(samples[i]) > TRIM_THRESHOLD)
        rate = params.framerate
        start = max(0, first - rate * keep_lead_ms // 1000)
        end = min(n, last + 1 + rate * keep_tail_ms // 1000)
        if start == 0 and end == n:
            return path
        out_samples = samples[start:end]
        fade = min(len(out_samples) // 4, rate * 15 // 1000)  # 15 ms fade-out
        for k in range(fade):
            idx = len(out_samples) - 1 - k
            out_samples[idx] = int(out_samples[idx] * k / fade)
        if sys.byteorder != "little":
            out_samples.byteswap()
        out = src.with_name(f"{src.stem}_trim.wav")
        with wave.open(str(out), "wb") as w:
            w.setnchannels(1)
            w.setsampwidth(2)
            w.setframerate(rate)
            w.writeframes(out_samples.tobytes())
        return out
    except Exception as exc:
        logger.warning("Could not trim silence of %s: %s", path, exc)
        return path


def wav_seconds(path: Any) -> float | None:
    """Length of a WAV in seconds (None if unknown)."""
    if path is None:
        return None
    try:
        with wave.open(str(path), "rb") as w:
            return w.getnframes() / float(w.getframerate())
    except Exception:
        return None


def pad_wav_start(path: Any, ms: int) -> Any:
    """Copy of a WAV with `ms` of silence in front (the original if that fails)."""
    if path is None or ms <= 0:
        return path
    try:
        src = Path(path)
        with wave.open(str(src), "rb") as w:
            params = w.getparams()
            frames = w.readframes(w.getnframes())
        lead = b"\x00" * (int(params.framerate * ms / 1000) * params.nchannels * params.sampwidth)
        out = src.with_name(f"{src.stem}_lead.wav")
        with wave.open(str(out), "wb") as w:
            w.setnchannels(params.nchannels)
            w.setsampwidth(params.sampwidth)
            w.setframerate(params.framerate)
            w.writeframes(lead + frames)
        return out
    except Exception as exc:
        logger.warning("Could not add lead silence to %s: %s", path, exc)
        return path


ECHO_KEEP_S = 30.0  # a recording that repeats the last answer is not an order this long
AHEAD_KEEP_S = 120.0  # a voice made ahead and not spoken is dropped after this
GUESS_MAX_S = 6.0     # a longer recording without a touch is not an order: nothing is made ahead
TEMPERATURE_KEEP_S = 180.0  # the temperature read for a guess is still good this long
AUTOPILOT_RECENT_USE_S = 10.0  # skip a scene only if a tool ran in the last 10 s
AUTOPILOT_BEAT_S = 30.0    # the holder renews its lease at least this often while idle


def note_seen(duo: "Duo", robot: str) -> None:
    """Somebody talked to it: for "I missed you" (firmware 30-dic)."""
    try:
        duo.client(robot).claude_state({"seen": True})
    except Exception as exc:
        logger.debug("%s not told it was used: %s", robot, exc)


class AutopilotLock:
    """Machine-wide lease so only one MCP server's autopilot plays scenes
    (Claude Desktop starts more than one Stack-chan server).

    A JSON file names the holder (pid) and its last heartbeat. Another server
    takes over when the holder exits or stops renewing its lease for
    AUTOPILOT_LEASE_S (for example, a scene that hangs forever); the old
    holder notices on its next renewal and steps back. A short OS lock on a
    side file only guards the read-modify-write between servers."""

    def __init__(self, path: str | None = None, lease_s: float = AUTOPILOT_LEASE_S):
        self.path = path or os.path.join(tempfile.gettempdir(), "stackchan_duo_autopilot.json")
        self.guard_path = self.path + ".guard"
        self.lease_s = lease_s
        self.pid = os.getpid()
        self._held = False

    def held(self) -> bool:
        return self._held

    def _read(self) -> dict[str, Any]:
        try:
            with open(self.path, encoding="utf-8") as f:
                data = json.load(f)
            return data if isinstance(data, dict) else {}
        except (OSError, ValueError):
            return {}

    def _write(self, data: dict[str, Any]) -> None:
        tmp = f"{self.path}.{self.pid}.tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(data, f)
        os.replace(tmp, self.path)

    def _guarded(self, fn: Callable[[], bool]) -> bool:
        try:
            handle = open(self.guard_path, "a+b")  # noqa: SIM115
        except OSError:
            return False
        try:
            deadline = time.monotonic() + 5.0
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
                        return False
                    time.sleep(0.05)
            try:
                return fn()
            finally:
                with contextlib.suppress(OSError):
                    if sys.platform == "win32":
                        import msvcrt
                        handle.seek(0)
                        msvcrt.locking(handle.fileno(), msvcrt.LK_UNLCK, 1)
                    else:
                        import fcntl
                        fcntl.flock(handle.fileno(), fcntl.LOCK_UN)
        except OSError:
            return False
        finally:
            handle.close()

    def holder(self) -> dict[str, Any]:
        """The current lease as stored (pid, beat, phase), or {}."""
        return self._read()

    def in_scene(self) -> bool:
        """True while a live server is playing a scene."""
        data = self._read()
        try:
            return (str(data.get("phase") or "").startswith("escena")
                    and time.time() - float(data.get("beat") or 0) < AUTOPILOT_HEARTBEAT_STALE_S
                    and _pid_alive(int(data.get("pid") or 0)))
        except (TypeError, ValueError):
            return False

    def _free_for_me(self, data: dict[str, Any]) -> bool:
        pid = int(data.get("pid") or 0)
        if pid == self.pid or not pid:
            return True
        now = time.time()
        if now - float(data.get("beat") or 0) > min(self.lease_s, AUTOPILOT_HEARTBEAT_STALE_S):
            return True  # holder frozen or gone: its heartbeat thread stopped
        scene = data.get("scene_since")
        if scene and now - float(scene) > self.lease_s:
            return True  # holder alive but stuck inside one scene
        return not _pid_alive(pid)

    def try_acquire(self, phase: str = "esperando") -> bool:
        """Take or renew the lease. False = another live server holds it."""
        def take() -> bool:
            data = self._read()
            if not self._free_for_me(data):
                return False
            mine = data.get("pid") == self.pid
            scene = None
            if phase.startswith("escena"):
                scene = data.get("scene_since") if mine and data.get("scene_since") else time.time()
            self._write({"pid": self.pid, "beat": time.time(), "phase": phase,
                         "since": data.get("since") if mine else time.time(),
                         "scene_since": scene})
            return True
        try:
            self._held = self._guarded(take)
        except OSError:
            self._held = False
        return self._held

    def heartbeat(self, op: str = "", stack: str = "") -> bool:
        """Renew only the heartbeat (not the phase). False = the lease was lost."""
        def beat() -> bool:
            data = self._read()
            if int(data.get("pid") or 0) != self.pid:
                return False
            data["beat"] = time.time()
            data["op"] = op
            data["stack"] = stack
            self._write(data)
            return True
        try:
            ok = self._guarded(beat)
        except OSError:
            ok = True  # file trouble: keep the turn, the next renewal decides
        if not ok and int(self._read().get("pid") or 0) != self.pid:
            self._held = False
        return self._held

    def release(self) -> None:
        if not self._held:
            return
        self._held = False

        def drop() -> bool:
            if int(self._read().get("pid") or 0) == self.pid:
                with contextlib.suppress(OSError):
                    os.remove(self.path)
            return True
        with contextlib.suppress(OSError):
            self._guarded(drop)


class Autopilot:
    """Background thread that plays a random duo scene every 1-3 minutes of no activity."""

    navidad: Navidad | None = None  # Christmas mode (navidad.py), set by register_duo_tools
    jokes: JokeCheck | None = None  # weekly jokes up to date?, set by register_duo_tools
    navidad_ready = False           # its carols were prepared (once per server)
    prepare_phrases: Callable[[], None] | None = None  # the fixed answers, set by register_duo_tools
    last_said: tuple[str, float] = ("", -math.inf)  # the last answer to an order, and when it ended
    voice_ready = False             # Whisper loaded and phrases prepared (once per server)

    def __init__(self, duo: "Duo", tools: dict[str, Callable[..., str]]):
        self.duo = duo
        self.tools = tools
        self.min_s = max(20.0, _env_float("STACKCHAN_DUO_AUTO_MIN_SEC", 60.0))
        self.max_s = max(self.min_s, _env_float("STACKCHAN_DUO_AUTO_MAX_SEC", 180.0))
        self.quiet = self._parse_quiet(os.environ.get("STACKCHAN_DUO_AUTO_QUIET", "23-8"))
        self.stop_event = threading.Event()
        self.instance_lock = AutopilotLock()
        self.thread: threading.Thread | None = None
        self.heart: threading.Thread | None = None
        self.next_at = 0.0
        self.last = "ninguna todavía"
        self.last_titular = -TITULAR_MIN_INTERVAL  # monotonic time of the last "titular" question
        self.last_choreo = time.monotonic()  # first choreography no sooner than 20 min after start
        self.last_game = time.monotonic() - GAME_MIN_INTERVAL + 300.0  # first game 5 min after start
        self.next_game = random.choice(["robots_rps", "robots_three"])  # then they take turns
        self.last_find = time.monotonic()  # first infrared search no sooner than 30 min after start
        self.last_seek = time.monotonic()  # camera search ("verse") no sooner than 30 min after start
        self.last_find_me = time.monotonic()  # looking for the person ("buscarte"), at most every 20 min
        # The "buscarse" scene is off unless STACKCHAN_DUO_AUTO_FIND=1 (stackchan_duo_find stays available).
        self.auto_find = os.environ.get("STACKCHAN_DUO_AUTO_FIND", "0").strip().lower() in {"1", "true", "yes", "si", "sí"}
        self.told_titles: dict[str, set[str]] = {}  # date -> headlines already told that day
        # Spoken orders (person asked 13-dic): checked between scenes by this thread.
        self.deaf_since, self.deaf_logged = 0.0, False  # not listening since (monotonic), for voz.log
        self.paused_until = 0.0  # "silencio": no scenes until then (monotonic)
        self.last_order = "ninguna todavía"
        self.voice: VoiceListener | None = None
        if os.environ.get("STACKCHAN_VOICE_COMMANDS", "1").strip().lower() not in {"0", "false", "no"}:
            config = duo.config
            self.voice = VoiceListener(
                clients=lambda r: duo.clients.get(r),
                transcribe=lambda path: str(audio_processing.transcribe_audio(
                    path, "es", config, prompt=whisper_hint()).get("text", "") or ""),
                audio_dir=AUDIO_DIR,
                poll_s=_env_float("STACKCHAN_VOICE_POLL_S", 0.5),
                probe_timeout=min(3.0, config.http_probe_timeout),
            )
        # Their own mood and what the person tells them (23-dic).
        self.humor = Humor(ROBOT_NAMES, self.quiet)
        self.memories = MemoryStore()
        self.last_memory = time.monotonic() - MEMORY_MIN_INTERVAL / 2  # first one ~20 min after start
        if self.voice is not None:
            self.voice.on_status = self._robot_seen
            self._offline_seen: dict[str, float] = {}
        self.air = AirWatch(duo, tools)      # stuffy air warning (ENV Pro)
        self.morning = Morning(duo, tools)   # weather, agenda and a headline, once a day
        self.birthday = Birthday(duo, tools, self.morning, self._new_scene)  # once a year
        self.morning.birthday = self.birthday
        self.weather = WeatherOffer(self, parse_titular_answer)  # "¿quieres saber el tiempo?", once a day
        self.cats: CatWatch | None = None  # cushion guard (23-dic), set by register_duo_tools
        self.photo_talk: PhotoTalk | None = None  # a photo and a comment (26-dic), set there too
        self.morse: Morse | None = None  # messages in Morse with the LEDs (1-ene), set there too
        self.music: MusicEar | None = None  # dancing to music in the room, set by register_duo_tools
        self.joke_bag: list[int] = []
        self.voice_announced = False
        self.voice_dumped = False
        if self.voice is not None:
            # While Whisper runs this counts as a scene: if it hangs, the other
            # server takes over after AUTOPILOT_LEASE_S (13-dic hang).
            self.voice.on_transcribe = lambda: self.instance_lock.try_acquire(
                f"escena: oyendo una orden desde {time.strftime('%H:%M:%S')}")
            self.voice.on_recording = self._guess_answers
            self.voice.quick = lambda: audio_processing.whisper_gpu.ready
        self.temperatures: dict[str, tuple[float, str]] = {}  # robot -> (monotonic, what it would say)

    def hear_music(self, ear: MusicEar) -> None:
        self.music = ear
        if self.voice is not None:
            self.voice.on_audio = ear.listen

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
        if self.heart is None or not self.heart.is_alive():
            self.heart = threading.Thread(target=self._heartbeat_loop, name="duo-autopilot-heartbeat",
                                          daemon=True)
            self.heart.start()

    def _heartbeat_loop(self) -> None:
        """Separate thread: proves this process is alive even while a scene runs.
        If the whole process freezes, the beat stops and the other server takes over."""
        while not self.stop_event.wait(AUTOPILOT_HEARTBEAT_S):
            if self.instance_lock.held():
                self.instance_lock.heartbeat(self.duo.last_op, self._where())
            busy = self.voice.busy_since if self.voice is not None else 0.0
            if busy and time.monotonic() - busy > VOICE_HANG_DUMP_S and not self.voice_dumped:
                self.voice_dumped = True
                voice_log(f"Whisper lleva más de {VOICE_HANG_DUMP_S:.0f} s: pilas en autopilot_hang.log")
                dump_threads_for_hang()

    def _where(self) -> str:
        """Where the autopilot thread is right now (last frames), for diagnosing hangs."""
        try:
            frame = sys._current_frames().get(self.thread.ident if self.thread else -1)
            if frame is None:
                return ""
            frames = traceback.extract_stack(frame)[-5:]
            return " > ".join(f"{os.path.basename(f.filename)}:{f.lineno} {f.name}" for f in frames)
        except Exception:
            return ""

    def stop(self) -> None:
        self.stop_event.set()  # the loop releases the machine-wide lease on exit

    def describe(self) -> str:
        jokes = f"\n{self.jokes.describe()}" if self.jokes is not None else ""
        return f"{self._describe()}{jokes}\nRobots: {robot_label('A')} y {robot_label('B')}."

    def _describe(self) -> str:
        if not self.running() or self.stop_event.is_set():
            return f"🤖 Modo automático APAGADO. Última escena: {self.last}"
        if not self.instance_lock.held():
            other = self.instance_lock.holder()
            age = int(time.time() - float(other.get("beat") or 0)) if other else 0
            op = f"; último paso {other['op']}" if other and other.get("op") else ""
            if other and str(other.get("phase", "")).startswith("escena") and other.get("stack"):
                op += f"; ahora en: {other['stack']}"
            who = (f" (pid {other.get('pid')}, {other.get('phase', '?')}, hace {age} s{op})" if other else "")
            return ("🤖 Modo automático ENCENDIDO pero EN ESPERA: el de otro servidor de Stack-chan ya está "
                    f"activo{who} (solo actúa uno). Toma el relevo si ese se cierra, deja de dar señales "
                    f"{int(AUTOPILOT_HEARTBEAT_STALE_S)} s o una escena dura más de "
                    f"{int(self.instance_lock.lease_s)} s. Última escena: {self.last}")
        wait = max(0, int(self.next_at - time.monotonic()))
        quiet = f", silencio {self.quiet[0]}-{self.quiet[1]} h" if self.quiet else ""
        paused = int(self.paused_until - time.monotonic())
        pause = f" EN PAUSA por «silencio» {paused // 60 + 1} min más." if paused > 0 else ""
        voice = ("\n🎤 Órdenes por voz: escuchando («David, baila», o mantén pulsada la cabeza). "
                 f"Última orden: {self.last_order}" if self.voice is not None else "\n🎤 Órdenes por voz: apagadas.")
        return (f"🤖 Modo automático ENCENDIDO y ACTIVO en este servidor (cada {self.min_s:.0f}-{self.max_s:.0f} s "
                f"sin uso{quiet}).{pause} Próximo intento en ~{wait} s. Última escena: {self.last}{voice}")

    def robots_busy(self, ignore_mic: bool = False, one_is_enough: bool = False) -> bool:
        """Raises if a robot does not answer (one_is_enough: only if neither does)."""
        silent = 0
        for robot in ("A", "B"):
            try:
                status = self.duo.client(robot).playback_status(timeout=self.duo.config.http_probe_timeout)
            except Exception:
                silent += 1
                if not one_is_enough or silent == 2:
                    raise
                continue
            if status.get("sleep_mode"):
                # Asleep (stackchan_duo_sleep): no scenes until it wakes. The
                # firmware glided the head home, so forget the cached pose.
                self.duo.pos[robot] = None
                return True
            mic = str(status.get("mic_state", "")).lower()
            if (status.get("playing") or int(status.get("audio_queue_depth") or 0) > 0
                    or (not ignore_mic and ("record" in mic or "listen" in mic or "captur" in mic))):
                return True
        return False

    def _loop(self) -> None:
        try:
            self._run()
        finally:
            self.instance_lock.release()

    def _wait_holding(self, seconds: float, phase: str) -> bool:
        """Wait while renewing the lease. True = stop now or the lease was lost.
        Meanwhile listen for spoken orders; after one, the next scene waits again."""
        deadline = time.monotonic() + seconds
        renewed = time.monotonic()
        while True:
            left = deadline - time.monotonic()
            if left <= 0:
                return False
            step = min(left, AUTOPILOT_BEAT_S if self.voice is None else 0.25)
            if self.stop_event.wait(step):
                return True
            if (self.voice is not None and self._voice_tick()) or self._daily_tick() or self._cat_tick():
                deadline = max(deadline, time.monotonic() + self.min_s)
                renewed = 0.0  # renew right away, the order may have taken a while
            if self.navidad is not None and self.navidad.due():
                return False  # New Year's Eve: do not wait for the next scene
            if time.monotonic() - renewed >= AUTOPILOT_BEAT_S or left <= step:
                renewed = time.monotonic()
                if not self.instance_lock.try_acquire(phase):
                    logger.warning("Duo autopilot: another server took over the autopilot")
                    return True

    def _new_scene(self) -> None:
        """A long show is several scenes: start the time limit of the lease again."""
        if self.instance_lock.held():
            self.instance_lock.try_acquire(self._idle_phase())
            self.instance_lock.try_acquire(f"escena desde {time.strftime('%H:%M:%S')}")

    def _daily_tick(self) -> bool:
        """Air warning and morning greeting: they have their own moment, not a
        random turn. True = one of them took the robots for a while."""
        self.air.sample()  # also in quiet hours: it learns what clean air is
        if (self.in_quiet_hours() or time.monotonic() < self.paused_until
                or seconds_idle() < AUTOPILOT_RECENT_USE_S or self.duo.lock.locked()):
            return False
        scene = next((s for s in (self.birthday, self.air, self.morning, self.weather) if s.due()), None)
        if scene is None:
            return False
        try:
            if self.robots_busy():
                scene.postpone()
                return False
        except Exception:
            scene.postpone()  # a robot is off or unreachable
            return False
        if not self.instance_lock.try_acquire(f"escena desde {time.strftime('%H:%M:%S')}"):
            return False
        try:
            with autopilot_context():
                self.last = f"{time.strftime('%H:%M')} {scene.play()}"
            logger.info("Duo autopilot: %s", self.last)
        except Exception as exc:
            scene.postpone(300.0)
            logger.warning("Duo autopilot scene failed: %s", exc)
        finally:
            if self.voice is not None:
                self.voice.pause()
        return True

    def _cat_tick(self) -> bool:
        """Cushion guard: one robot looks for a cat now and then. True = there
        was one and they greeted it."""
        cats = self.cats
        if (cats is None or time.monotonic() < cats.next_look or self.in_quiet_hours()
                or time.monotonic() < self.paused_until or seconds_idle() < AUTOPILOT_RECENT_USE_S
                or not cats.due()):
            return False
        seen = cats.glance()
        if seen is None or person_busy():
            return False
        if not self.instance_lock.try_acquire(f"escena: gato desde {time.strftime('%H:%M:%S')}"):
            return False
        try:
            with autopilot_context():
                self.last = f"{time.strftime('%H:%M')} {cats.celebrate(seen)}"
                self.rest_faces()
            logger.info("Duo autopilot: %s", self.last)
        except Exception as exc:
            logger.warning("Cat greeting failed: %s", exc)
        finally:
            if self.voice is not None:
                self.voice.pause()
        return True

    def _idle_phase(self) -> str:
        """Lease phase while waiting; names the last scene so the other server can show it."""
        return "esperando" if self.last == "ninguna todavía" else f"esperando; última escena {self.last}"

    def _run(self) -> None:
        while not self.stop_event.is_set():
            # Only the server holding the machine-wide lease plays scenes; the
            # other one waits and takes over if that server goes away or hangs.
            if not self.instance_lock.try_acquire(self._idle_phase()):
                if self.stop_event.wait(AUTOPILOT_LOCK_RETRY_S):
                    break
                continue
            if self.navidad is not None and not self.navidad_ready:
                self.navidad_ready = True
                self.navidad.prepare_all()
            if not self.voice_ready:
                self.voice_ready = True
                self._get_voice_ready()
            wait = random.uniform(self.min_s, self.max_s)
            self.next_at = time.monotonic() + wait
            if self._wait_holding(wait, self._idle_phase()):
                continue  # stopped (loop ends) or lease lost (back to standby)
            if self._night_event():
                continue
            # The person's requests do not delay the autopilot (person asked
            # 12-dic); only skip if a tool was used in the last few seconds so
            # a scene never starts on top of a request that is still running.
            # In the quiet hours only the Morse messages: they make no noise (person, 1-ene).
            quiet = self.in_quiet_hours()
            if (seconds_idle() < AUTOPILOT_RECENT_USE_S or time.monotonic() < self.paused_until
                    or (quiet and (self.morse is None or not self.morse.due()))):
                continue
            try:
                if self.robots_busy():
                    continue
            except Exception:
                self.morse_alone()  # a robot is off or unreachable: maybe a message from the other one
                continue
            for r in ("A", "B"):  # touch/card glows and alarms in their own colour
                self.duo.send_own_colour(r)
            if not self.duo.lock.acquire(blocking=False):
                continue
            self.duo.lock.release()
            # Renew right before the scene (and say which one is playing), so a
            # scene that hangs is visible to the other server and times out.
            if not self.instance_lock.try_acquire(f"escena desde {time.strftime('%H:%M:%S')}"):
                continue
            try:
                with autopilot_context():
                    if quiet and self.morse is not None:
                        played = self.morse.scene(keep_going=lambda: not person_busy())
                    else:
                        played = self.play_random()
                    self.last = f"{time.strftime('%H:%M')} {played}"
                    if not quiet:
                        self.rest_faces()
                logger.info("Duo autopilot: %s", self.last)
            except Exception as exc:
                logger.warning("Duo autopilot scene failed: %s", exc)
            finally:
                if self.voice is not None:
                    self.voice.pause()  # what they recorded during the scene is not an order

    def _robot_seen(self, robot: str, status: dict) -> None:
        """A robot answered the voice listener. Send it its name and colour at
        once if it is new here or was off (25-dic: David greeted as "Stack-chan"
        because the name only went out later, before a scene or a light)."""
        self.humor.observe(robot, status)
        heard_log.mic_off(robot, bool(status.get("booth_mode")))  # shown in /status
        offline = self.voice.offline_until.get(robot, 0.0) if self.voice is not None else 0.0
        if offline != self._offline_seen.get(robot, 0.0):  # it was off or restarting
            self._offline_seen[robot] = offline
            self.duo.forget_own_colour(robot)
        self.duo.send_own_colour(robot)

    def _night_event(self) -> bool:
        """New Year's Eve countdown (navidad.py), also in the quiet hours. True =
        one was due (played, or put off a few seconds because they are busy)."""
        nav = self.navidad
        key = nav.due() if nav is not None else None
        if nav is None or key is None:
            return False
        try:
            if (person_busy() or time.monotonic() < self.paused_until or self.duo.lock.locked()
                    or self.robots_busy(ignore_mic=True)  # a noisy party keeps the mics recording
                    or not self.instance_lock.try_acquire(f"escena desde {time.strftime('%H:%M:%S')}")):
                nav.defer()
                return True
        except Exception:
            nav.defer()  # a robot is off or unreachable
            return True
        try:
            with autopilot_context():
                self.last = f"{time.strftime('%H:%M')} {nav.play_event(key)}"
            logger.info("Duo autopilot: %s", self.last)
        except Exception as exc:
            logger.warning("New Year's Eve event %s failed: %s", key, exc)
        finally:
            if self.voice is not None:
                self.voice.pause()
        return True

    def morse_alone(self) -> None:
        """Only one robot is on: now and then, a message in Morse for the person."""
        if self.morse is None or not self.morse.due() or self.duo.lock.locked():
            return
        robot = self.morse.only_one()
        if robot is None or not self.instance_lock.try_acquire(f"escena desde {time.strftime('%H:%M:%S')}"):
            return
        try:
            with autopilot_context():
                self.last = (f"{time.strftime('%H:%M')} "
                             f"{self.morse.alone(robot, keep_going=lambda: not person_busy())}")
            logger.info("Duo autopilot: %s", self.last)
        except Exception as exc:
            logger.warning("Morse message failed: %s", exc)

    def play_random(self) -> str:
        kinds = ["dialogue", "dance", "chain", "look", "gesture", "pose"]
        weights = [4, 2, 3, 2, 1, 1]
        if "lights" in self.tools:
            kinds.append("luces")
            weights.append(1)
        if "say" in self.tools and time.monotonic() - self.last_titular >= TITULAR_MIN_INTERVAL:
            kinds.append("titular")
            weights.append(1)
        if time.monotonic() - self.last_choreo >= CHOREO_MIN_INTERVAL:
            kinds.append("coreografia")
            weights.append(2)
        if "robots_three" in self.tools and time.monotonic() - self.last_game >= GAME_MIN_INTERVAL:
            kinds.append("juego")  # against each other (person asked 25-dic)
            weights.append(2)
        if (self.auto_find and "find" in self.tools
                and time.monotonic() - self.last_find >= FIND_MIN_INTERVAL):
            kinds.append("buscarse")
            weights.append(1)
        if "seek" in self.tools and time.monotonic() - self.last_seek >= FIND_MIN_INTERVAL:
            kinds.append("verse")
            weights.append(1)
        if "find_me" in self.tools and time.monotonic() - self.last_find_me >= CHOREO_MIN_INTERVAL:
            kinds.append("buscarte")
            weights.append(1)
        if time.monotonic() - self.humor.last_remark >= REMARK_MIN_INTERVAL:
            kinds.append("humor")
            weights.append(2)
        memory = self.memories.pick() if time.monotonic() - self.last_memory >= MEMORY_MIN_INTERVAL else None
        if memory is not None:
            kinds.append("recuerdo")
            weights.append(3)
        if self.cats is not None and self.cats.patrol_due():
            kinds.append("gatos")
            weights.append(2)
        if self.photo_talk is not None and self.photo_talk.due():
            kinds.append("foto")  # one takes a photo, the other comments (person asked 26-dic)
            weights.append(3)
        if self.morse is not None and self.morse.due():
            kinds.append("morse")  # a message with the LEDs, and its answer (person asked 1-ene)
            weights.append(3)
        if self.navidad is not None and self.navidad.active():
            kinds.append("navidad")
            weights.append(NAVIDAD_WEIGHT)
        weights = self.humor.taste(kinds, weights)
        kind = random.choices(kinds, weights=weights)[0]
        tools = self.tools
        if kind == "gatos" and self.cats is not None:
            return "patrulla de gatos: " + self.cats.patrol_scene(keep_going=lambda: not person_busy())
        if kind == "foto" and self.photo_talk is not None:
            return self.photo_talk.scene(keep_going=lambda: not person_busy())
        if kind == "morse" and self.morse is not None:
            return self.morse.scene(keep_going=lambda: not person_busy())
        if kind == "navidad" and self.navidad is not None:
            return self.navidad.random_scene()
        if kind == "humor":
            self.say_lines(self.humor.remark())
            return "comentario sobre su humor"
        if kind == "recuerdo" and memory is not None:
            self.last_memory = time.monotonic()
            self.memories.mark_told(memory["id"])
            self.say_lines(memory_dialogue(memory, ROBOT_NAMES), look=True)
            return "charla sobre un recuerdo"
        if kind == "buscarte":
            self.last_find_me = time.monotonic()
            result = tools["find_me"]()
            if result.startswith("👀"):
                self.humor.company()
            return "buscar a la persona (" + ("encontrada" if result.startswith("👀") else "nadie") + ")"
        if kind == "verse":
            self.last_seek = time.monotonic()
            result = tools["seek"]()
            return "buscarse con la cámara (" + ("cara a cara" if result.startswith("🤝") else "no se vieron") + ")"
        if kind == "titular":
            return self.play_titular()
        if kind == "buscarse":
            self.last_find = time.monotonic()
            return self.play_find()
        if kind == "juego":
            return self.play_each_other(asked=False)
        if kind == "coreografia":
            self.last_choreo = time.monotonic()
            name = random.choice(list(CHOREOGRAPHIES))
            tools["dance"](style=name)
            return f"coreografía {name}"
        if kind == "dialogue":
            script = next_dialogue()
            lines = [{"robot": r, "text": t, "mood": m} for r, t, m in script]
            week_jokes.played(script, tools["dialogue"](lines=lines, joke=True))
            self._final_faces_time()
            return f"diálogo «{script[0][1]}»"
        if kind == "dance":
            # Half of the time a new random dance, half a short one.
            style = random.choice([*RANDOM_DANCES, "espejo", "igual", "ola", "turnos"])
            tools["dance"](style=style, beats=random.choice([4, 6, 8]), tempo_ms=random.choice([600, 700, 900]))
            return f"baile {style}"
        if kind == "chain":
            effect = random.choice(["pingpong", "luces", "ola", "respirar", "fiesta", "contagio", "susto", "eco"])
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
            tools["gesture"](gesture=gesture, delay_ms=random.choice([0, 600]), limited=True)
            return f"gesto {gesture}"
        if kind == "luces":
            # Each robot in its own colour (person's rule): no rainbow here.
            effects = ["respirar", "ola", "aleatorio"]
            fx = random.choice(effects)
            same = random.random() < 0.5
            secs = random.choice([15, 20, 25])
            if same:
                tools["lights"](effect=fx, robot="both", colour="propio", seconds=secs)
            else:
                tools["lights"](effect=fx, robot="A", colour="propio", seconds=secs)
                tools["lights"](effect=random.choice(effects), robot="B", colour="propio", seconds=secs)
            return f"luces {fx}" + ("" if same else " (distintas)")
        faces = ["happy", "smug", "shy", "thinking", "calm"]

        def led_pick(robot: str) -> str:
            col = "#%02x%02x%02x" % self.duo.colour[robot]  # own colour (person's rule)
            return f"{random.choice(['respirar', 'ola'])} {col}" if random.random() < 0.35 else col
        tools["pose"](face_a=random.choice(faces), face_b=random.choice(faces),
                      led_a=led_pick("A"), led_b=led_pick("B"))
        return "caras y luces"

    def play_each_other(self, game: str = "", asked: bool = True) -> str:
        """The robots play between them; game "raya", "piedra" or "" (take turns)."""
        name = {"raya": "robots_three", "piedra": "robots_rps"}.get(game, self.next_game)
        self.last_game = time.monotonic()
        self.next_game = "robots_rps" if name == "robots_three" else "robots_three"
        return self.tools[name](asked=asked).splitlines()[0]

    # ---- mood and memories (23-dic) ------------------------------------------

    def say_lines(self, script: list[tuple[str, str, str]], look: bool = False) -> None:
        self.tools["dialogue"](lines=[{"robot": r, "text": t, "mood": m} for r, t, m in script],
                               look_at_each_other=look)

    def rest_faces(self) -> None:
        """After a scene each robot keeps the face of its mood (until it dozes off)."""
        if person_busy():
            return
        for robot in ("A", "B"):
            face = self.humor.rest_face(robot)
            if face:
                try:
                    self.duo.face(robot, face)
                except Exception:
                    pass  # only decoration

    def thank_caress(self) -> bool:
        """Somebody stroked a robot's head: it says something (at most every 5
        min each). Waits while its mic is recording: it may be an order."""
        robot = self.humor.petted()
        if robot is None or time.monotonic() < self.paused_until:
            return False
        try:
            status = self.duo.client(robot).playback_status(timeout=self.duo.config.http_probe_timeout)
        except Exception:
            return False
        if str(status.get("mic_state", "")).lower() in {"triggering", "recording", "sending"}:
            if str(status.get("mic_recording_source", "")).lower() == "touch":
                self.humor.talked(robot)  # the hand was there to talk (25-dic: it thanked instead of telling the time)
            return False
        if time.monotonic() - self.humor.pending.get(robot, 0.0) < CARESS_SETTLE_S:
            return False  # a question may still come
        if (status.get("playing") or int(status.get("audio_queue_depth") or 0) > 0 or status.get("sleep_mode")
                or status.get("booth_mode") or status.get("mic_running") is False):
            self.humor.answered(robot)  # radio or music (the mic is off then): do not cut it
            return False
        self.humor.answered(robot)
        if not self.instance_lock.try_acquire(f"escena: caricia desde {time.strftime('%H:%M:%S')}"):
            return False
        try:
            with autopilot_context():
                self.say_lines(self.humor.thanks(robot))
                self.rest_faces()
        except Exception as exc:
            logger.warning("Caress reply failed: %s", exc)
        finally:
            if self.voice is not None:
                self.voice.pause()
        voice_log(f"{robot}: caricia en la cabeza")
        return True

    def memory_order(self, order: Order, speaker: str) -> str:
        """recuerda / recuerdame / recuerdos / olvida. The text itself never goes
        into the returned summary."""
        cmd = order.command
        try:
            if cmd == "recuerdos":
                self._speak(speaker, recall_text(self.memories.all()), "pensativo")
                return "recuerdos"
            if cmd == "olvida":
                if order.arg == "all":
                    self._speak(speaker, "Para borrar todos los recuerdos, pídeselo a Claude en el ordenador.",
                                "tranquilo")
                    return "olvida todo (no se hace por voz)"
                gone = self.memories.forget(order.arg)
                if gone:
                    self._speak(speaker, f"Vale, olvidado: {gone[0]['texto']}.", "tranquilo")
                    return "olvida"
                self._speak(speaker, "No recuerdo nada de eso.", "confundido")
                return "olvida (no encontrado)"
            item = self.memories.add(order.arg, speaker)
        except Exception as exc:
            logger.warning("Memory order failed: %s", exc)
            self._speak(speaker, "Uy, ahora mismo no puedo usar mi memoria.", "triste")
            return f"recuerdos: falló ({exc.__class__.__name__})"
        if is_delicate(item["texto"]):
            self._speak(speaker, f"Lo guardo: {item['texto']}. Gracias por contármelo.", "tranquilo")
        elif cmd == "recuerdame":
            self._speak(speaker, f"Me lo guardo: {item['texto']}. Pero no te avisaré a una hora.", "tranquilo")
        else:
            self._speak(speaker, f"Me acordaré: {item['texto']}.", "contento")
        return "recuerda"

    # ---- "buscarse": find each other by infrared, then celebrate -------------

    def calm_down(self, home: bool) -> None:
        duo = self.duo
        duo.both({r: (lambda r=r: ((duo.gesture(r, "home") if home else None), duo.face(r, "calm"),
                                   duo.led(r, duo.colour[r]))) for r in ("A", "B")})

    def play_find(self) -> str:
        # stackchan_duo_find re-arms the beacon at every head turn (ir_scan), so
        # no single beacon runs into the firmware's 30 s limit; yaw/pitch are
        # clamped by Duo.move. Its result text tells success from failure.
        result = self.tools["find"](announce=True)
        if not result.startswith("🤝"):
            self.calm_down(home=True)  # no error spoken: just back to normal
            return "buscarse (no se encontraron)"
        try:
            self.tools["say"](robot="A", text="¡Te encontré!", mood="contento")
            self.tools["say"](robot="B", text="¡Y yo a ti!", mood="contento")
        finally:
            time.sleep(1.0)
            self.calm_down(home=False)  # stay face to face, calm
        return "buscarse (cara a cara)"

    # ---- "titular": ask the person if they want today's headline -------------

    def mic_idle(self, robot: str) -> bool:
        """True if the robot's mic is idle and holds no pending recording (that
        recording belongs to someone else: GET /audio would consume it)."""
        client = self.duo.client(robot)
        timeout = self.duo.config.http_probe_timeout
        audio = client.audio_status(timeout=timeout)
        if audio.get("ready") or audio.get("booth_mode"):
            return False
        mic = str(client.playback_status(timeout=timeout).get("mic_state", "idle")).lower()
        return mic in {"", "idle"}

    def ask_quietly(self, robot: str, text: str) -> None:
        """Say the question with the robot's mic off, then throw away anything
        recorded meanwhile: on 23-dic Whisper heard the end of Leti's own
        question ("...titular...") mixed with the answer and took it as "no".
        24-dic it still heard «Un título de arde hoy» (the end of the question,
        still being recorded when we looked): wait until the mic is idle again,
        dropping what it recorded, then light the LEDs green = "speak now"."""
        with self.duo.mics_paused((robot,)):
            self.tools["say"](robot=robot, text=text, mood="happy", wait=True)
        client = self.duo.client(robot)
        timeout = self.duo.config.http_probe_timeout
        time.sleep(0.3)
        deadline = time.monotonic() + ECHO_DRAIN_MAX_S
        while time.monotonic() < deadline:
            try:
                if client.audio_status(timeout=timeout).get("ready"):
                    client.get_audio()  # old recording: reading it clears it
                    voice_log(f"{robot}: grabación de durante la pregunta descartada")
                    continue
                mic = str(client.playback_status(timeout=timeout).get("mic_state", "")).lower()
            except requests.RequestException:
                break
            if mic not in {"triggering", "recording", "sending"}:
                break
            time.sleep(0.2)  # still recording the end of the question
        # Green only once the mic is back on: it takes a second or two, and a
        # short "sí, sí" said before that was lost (25-dic).
        deadline = time.monotonic() + MIC_BACK_S
        while time.monotonic() < deadline:
            try:
                if client.playback_status(timeout=timeout).get("mic_running") is not False:
                    break
            except requests.RequestException:
                break
            time.sleep(0.15)
        try:
            self.duo.led(robot, LISTEN_LED)
        except Exception:
            pass

    def wait_answer(self, robot: str) -> str:
        """Wait for the robot's mic to record an answer and transcribe it ("" = none)."""
        client = self.duo.client(robot)
        timeout = self.duo.config.http_probe_timeout
        started = time.monotonic()
        heard = False
        # "sí, sí" is too short to start the mic by itself (it needs 0.3 s of
        # continuous voice): ask the robot to record from now on (25-dic). It
        # gives up after 4 s of silence, so ask again while there is time.
        can_ask, asked = hasattr(client, "listen_now"), False
        while True:
            elapsed = time.monotonic() - started
            late = elapsed > TITULAR_ANSWER_MAX_S or (not heard and elapsed > TITULAR_ANSWER_START_S)
            try:
                # Looked at before giving up: an answer may end right at the limit.
                if client.audio_status(timeout=timeout).get("ready"):
                    result = capture_ready_recording(client, self.duo.config, lang="es",
                                                     prompt=TITULAR_ANSWER_HINT, boost=True)
                    text = str(result.get("text", "") or "")
                    voice_log(f"{robot}: respuesta al titular: «{text}» ({float(result.get('duration') or 0):.1f} s"
                              f"{result.get('levels', '')})")
                    if text.strip() and not self.sure_answer(robot, text, result.get("wav_path")):
                        return "¿?"  # neither yes nor no: the question is asked again
                    if text.strip() or late or time.monotonic() - started > TITULAR_ANSWER_START_S:
                        return text
                    heard = False  # only a noise: there is still time to answer
                    continue
                if late:
                    return ""
                mic = str(client.playback_status(timeout=timeout).get("mic_state", "")).lower()
                if can_ask and mic in {"", "idle", "triggering"} and elapsed < TITULAR_ANSWER_START_S:
                    if client.audio_status(timeout=timeout).get("ready"):
                        continue  # it ended between the two questions
                    reply = client.listen_now(timeout=timeout)
                    can_ask, asked = reply is not None, asked or bool(reply)
                    heard = heard or bool(reply)
                elif not asked:
                    heard = heard or mic in {"triggering", "recording", "sending"}
                else:  # recording because we asked: wait for it to end
                    heard = mic in {"recording", "sending"}
            except requests.RequestException:
                if late:
                    return ""
            time.sleep(0.3)

    def sure_answer(self, robot: str, text: str, wav_path: str | None) -> bool:
        """Whisper wrote "No, no, no, no" for a phrase that was neither (25-dic):
        the hint pushes any short sound to one of its words. So a bare yes or no
        is checked with the hint the other way round and with the "s" of "sí"."""
        words = set(normalize(text).split())
        if not wav_path or not (words <= {"si"} or words <= {"no"}):
            return True
        said = "yes" if words == {"si"} else "no"
        try:
            hiss = has_s_sound(Path(wav_path).read_bytes())
            if said == "yes" and hiss:
                return True
            again = ""
            if said == "yes" or not hiss:
                again = str(audio_processing.transcribe_audio(Path(wav_path), "es", self.duo.config,
                                             prompt=TITULAR_CHECK_HINT).get("text", "") or "")
                if parse_titular_answer(again) == said:
                    return True
        except Exception as exc:
            logger.warning("Answer not checked: %s", exc)
            return True
        voice_log(f"{robot}: respuesta dudosa: «{text}» / «{again}», {'con' if hiss else 'sin'} sonido de s; se vuelve a preguntar")
        return False

    def play_titular(self) -> str:
        robot = random.choice("AB")
        if not self.mic_idle(robot):
            return f"titular omitido ({robot}: micro ocupado)"
        self.last_titular = time.monotonic()
        say = self.tools["say"]
        self.duo.move(robot, 0, 35)
        question = "¿Quieres que te cuente un titular de hoy? Dime: sí, sí. O: no, no."
        transcript, answer = "", None
        for _ in range(2):  # one more try if the answer was not clear (23-dic)
            self.ask_quietly(robot, question)
            transcript = self.wait_answer(robot)
            answer = parse_titular_answer(transcript)
            if answer is not None or not transcript.strip():
                break
            question = "Perdona, no te he entendido. Dime: sí, sí. O: no, no."
        try:
            self.duo.led(robot, (0, 0, 0))
        except Exception:
            pass
        if answer is None:
            name = ROBOT_NAMES[robot]
            say(robot=robot, text=f"No te he entendido. Cuando quieras, dime: {name}, dame un titular.",
                mood="calm", wait=True)
            return f"titular ({robot}): respuesta «{transcript}» → no entendida"
        if answer != "yes":
            say(robot=robot, text="Vale, otro rato.", mood="calm", wait=True)
            return f"titular ({robot}): respuesta «{transcript}» → no"
        try:
            # Random story among the top ones, never one told in the last 3 days
            # (shared file in %TEMP%, survives restarts; person asked 13-dic).
            title = fetch_random_headline(os.environ.get("STACKCHAN_NEWS_RSS", "").strip() or DEFAULT_NEWS_RSS)
        except Exception as exc:
            logger.warning("Duo titular: could not read news: %s", exc)
            title = None
        if not title:
            say(robot=robot, text="Uy, hoy no consigo leer las noticias.", mood="sad", wait=True)
            return f"titular ({robot}): sí, pero sin noticias"
        with self.duo.mics_paused((robot,)):  # its mic just heard the answer
            say(robot=robot, text=f"Ahí va: {title.rstrip(' .')}.", mood="tranquilo", wait=True)
        return f"titular ({robot}): «{title}»"

    # ---- spoken orders ("David, baila"; person asked 13-dic) ----------------

    def _voice_tick(self) -> bool:
        """Check the robots' microphones once. True = an order was carried out.
        Also in the quiet hours (person, 1-ene): they answer what they are told, but
        make no noise of their own, so then an order needs the name or a touch."""
        voice = self.voice
        if voice is None:
            return False
        if not self.voice_announced:
            self.voice_announced = True
            voice_log(f"escucha de órdenes activa (servidor pid {os.getpid()})")
        night = self.navidad is not None and self.navidad.night_open()  # New Year's Eve
        quiet = self.in_quiet_hours() and not night
        if person_busy() or self.duo.lock.locked():
            voice.pause()  # the person is using the robots
            heard_log.listening("ocupados")
            now = time.monotonic()
            self.deaf_since = self.deaf_since or now
            if not self.deaf_logged and now - self.deaf_since > 20.0:
                self.deaf_logged = True
                voice_log("no escucho órdenes: hay una herramienta usando los robots")
            return False
        if self.deaf_logged:
            voice_log("vuelvo a escuchar órdenes")
        self.deaf_since, self.deaf_logged = 0.0, False
        try:
            heard = voice.poll()
            heard_log.listening(deaf=tuple(r for r in ("A", "B") if time.monotonic() < voice.offline_until[r] + 5.0))
        except Exception as exc:
            logger.warning("Voice orders: check failed: %s", exc)
            return False
        if heard is None:
            return False if quiet else self.thank_caress() or self._music_tick()
        said, said_at = self.last_said
        if time.monotonic() - said_at < ECHO_KEEP_S and is_echo(heard.text, said):
            voice_log(f"{heard.robot}: es lo que acaba de decir un robot, no una orden")
            return False
        called_back = time.monotonic() <= voice.followup[heard.robot]  # before order_for() clears it
        order = voice.order_for(heard)
        if order is not None and quiet and heard.source != "touch" and not called_back:
            name, rest = find_name(order.text)
            if name is None or (order.command is None and len(rest.split()) > 1):
                voice_log(f"{heard.robot}: de noche solo con el nombre y una orden clara («{heard.text}»)")
                order = None  # the TV or a chat: no answer at night
        why = "sin nombre ni toque en la cabeza"
        if (order is not None and order.command is None and heard.source == "touch" and not called_back
                and find_name(order.text)[0] is None and not self._late_answer(order.text)):
            # 2-ene: about 70 touches nobody meant on Leti in a day, and she told the noise
            # of the keyboard that she had not understood.
            order, why = None, "toque en la cabeza, pero sin nombre ni orden clara: no contesto"
        if order is not None or heard.source == "touch":
            self.humor.talked(heard.robot)
        if order is None and not quiet and "buenos dias" in normalize(heard.text) and self.morning.pending():
            # The first "buenos días" of the day needs no name.
            order = Order(robot=heard.robot, command="saludo", text=normalize(heard.text))
        if order is None:
            if self.music is not None and self.music.is_music(heard.music):
                return self.dance_to_music(heard.robot, heard.music)  # lyrics are not for the inbox
            voice_log(f"{heard.robot}: no es una orden ({why})")
            heard_log.record(heard.robot, heard.text, heard.source == "touch", "other")
            if heard.text.strip():  # not for us: keep it for stackchan_voice_inbox
                try:
                    append_event({"timestamp": time.strftime("%Y-%m-%dT%H:%M:%S"), "text": heard.text,
                                  "robot": heard.robot, "source": heard.source, "language": "es"})
                except Exception:
                    pass
            return False
        shown = heard_log.record(heard.robot, heard.text, heard.source == "touch", "wait")  # in /status
        started = time.monotonic()
        self.instance_lock.try_acquire(f"escena: orden de voz desde {time.strftime('%H:%M:%S')}")
        try:
            with autopilot_context():
                done = self.run_order(order, heard.robot)
        except Exception as exc:
            done = f"falló ({exc})"
            logger.warning("Voice order failed: %s", exc)
        finally:
            voice.pause()  # the robots just talked: start listening afresh
            said, said_at = self.last_said
            voice.answered_at = said_at if said_at > started and not names_a_robot(said) else -math.inf
            if not quiet:
                self.birthday.notice(heard.robot)  # that day, the party comes right after the answer
            note_seen(self.duo, heard.robot)
            self.humor.company()  # after the answer: "¿cómo estás?" still knows how long it was alone
        heard_log.finish(shown, done)
        self.last_order = f"{time.strftime('%H:%M')} {robot_label(heard.robot)} oyó «{heard.text}» → {done}"
        logger.info("Voice order: %s", self.last_order)
        voice_log(f"orden: {self.last_order}")
        return True

    def _music_tick(self) -> bool:
        """Ask a robot for the last seconds of the room: music too quiet to start
        a recording. True = they danced."""
        ear, voice = self.music, self.voice
        if ear is None or voice is None or time.monotonic() < self.paused_until or self.in_quiet_hours():
            return False
        robot, score = ear.ask(voice.quiet_since, voice.offline_until)
        if not ear.is_music(score):
            return False
        voice_log(f"{robot}: música floja en la habitación ({score:.0%})")
        return self.dance_to_music(robot, score)

    def dance_to_music(self, robot: str, score: float) -> bool:
        """There is music in the room: both robots dance, without beeps (or only the one
        that answers). True = they danced."""
        ear = self.music
        # Asked first: it also keeps track of how long the music has been on.
        if (ear is None or not ear.wants_dance(score) or self.in_quiet_hours()
                or time.monotonic() < self.paused_until):
            return False
        try:
            if self.robots_busy(ignore_mic=True, one_is_enough=True) or ear.own_music():  # the mics keep recording the music
                voice_log(f"{robot}: oye música, pero algún robot está sonando o dormido; no bailan")
                ear.wait(60.0)
                return False
        except Exception:
            voice_log(f"{robot}: oye música, pero ningún robot responde; no bailan")
            ear.wait(60.0)
            return False
        if person_busy() or not self.instance_lock.try_acquire(f"escena: música desde {time.strftime('%H:%M:%S')}"):
            ear.wait(60.0)
            return False
        style = random.choice(list(RANDOM_DANCES))
        result = "❌"
        try:
            with autopilot_context():
                result = self.tools["dance"](style=style, sound=False)
                self.rest_faces()
        except Exception as exc:
            logger.warning("Dance to music failed: %s", exc)
        finally:
            ear.dance_done(stopped=result.startswith("⏹"), failed=result.startswith("❌"))
            if self.voice is not None:
                self.voice.pause()
        self.last = f"{time.strftime('%H:%M')} {robot_label(robot)} oyó música ({score:.0%}): baile {style}"
        voice_log(f"{self.last}: {result.splitlines()[0]}")
        return True

    def _make_ahead(self, robot: str, text: str) -> None:
        if "say_ahead" in self.tools:
            self.tools["say_ahead"](robot, text)

    def _speak(self, robot: str, text: str, mood: str = "") -> None:
        # The voice is made while the mic is being switched off (25-dic: faster answers).
        self._make_ahead(robot, text)
        self.last_said = (text, math.inf)
        # Replies to a spoken order: the mic just recorded it (crackle fix).
        with self.duo.mics_paused((robot,)):
            self.tools["say"](robot=robot, text=text, mood=mood, wait=True)
        self.last_said = (text, time.monotonic())

    def _get_voice_ready(self) -> None:
        """Before the first order: Whisper in memory and the fixed answers spoken."""
        try:
            if self.prepare_phrases is not None:
                self.prepare_phrases()
            if self.voice is not None:
                t0 = time.monotonic()
                audio_processing.load_whisper_now()
                voice_log(f"Whisper cargado en {time.monotonic() - t0:.1f} s")
        except Exception as exc:
            logger.warning("Voice not ready ahead: %s", exc)

    def _guess_answers(self, robot: str, source: str, seconds: float, clear: bool) -> None:
        """Whisper is about to work for a second: meanwhile make the two short answers
        that change, the time and the temperature, in case one is the order (1-ene)."""
        touch = source == "touch"
        if "say_ahead" not in self.tools or not (touch or (clear and seconds <= GUESS_MAX_S)):
            return
        robots = [robot] if touch else ["A", "B"]  # without a touch the name decides who answers
        try:
            now = time.localtime()
            for r in robots:
                self.tools["say_ahead"](r, time_in_words(now.tm_hour, now.tm_min), guess=True)
            for r in robots:
                self.duo.guess_pool.submit(self._guess_temperature, r)
        except Exception as exc:
            logger.warning("Answers not made ahead: %s", exc)

    def _guess_temperature(self, robot: str) -> None:
        at, text = self.temperatures.get(robot, (-math.inf, ""))
        if time.monotonic() - at >= TEMPERATURE_KEEP_S:
            text = self.temperature_line(robot)
            self.temperatures[robot] = (time.monotonic(), text)
        if text:
            self.tools["say_ahead"](robot, text, guess=True)

    def temperature_line(self, robot: str) -> str:
        """What the robot says about its sensor, or the other one's ("" = neither answers)."""
        for r in (robot, self.duo.other(robot)):
            try:
                data = self.duo.client(r).read_env()
            except Exception:
                continue
            temp = data.get("temperature") if data.get("success", True) else None
            if isinstance(temp, (int, float)) and temp == temp:
                text = f"Aquí hace {temp:.1f} grados".replace(".", ",")
                hum = data.get("humidity")
                if isinstance(hum, (int, float)) and hum == hum:
                    text += f", con un {hum:.0f} por ciento de humedad"
                return text + "."
        return ""

    def next_joke(self) -> list[tuple[str, str, str]]:
        """A joke: first those of the week not told yet, then the fixed ones,
        none repeated until all have been told."""
        pending = week_jokes.pending()
        if pending:
            return random.choice(pending)
        old = GEEK_DIALOGUES + GEEK_DIALOGUES_2
        jokes = old + ABSURD_DIALOGUES
        if not self.joke_bag:
            first = list(range(len(old), len(jokes)))  # ABSURD_DIALOGUES are told first
            rest = list(range(len(old)))
            random.shuffle(first)
            random.shuffle(rest)
            self.joke_bag = rest + first  # pop() takes from the end
        return jokes[self.joke_bag.pop()]

    def _play_lines(self, script: list[tuple[str, str, str]], first: str) -> None:
        """Play a dialogue; the robot that was asked starts it (roles swapped if needed)."""
        swap = first in ("A", "B") and script[0][0] != first
        lines = [{"robot": ({"A": "B", "B": "A"}[r] if swap else r), "text": t, "mood": m} for r, t, m in script]
        week_jokes.played(script, self.tools["dialogue"](lines=lines, joke=True))

    def _final_faces_time(self) -> None:
        """After a joke: leave its faces a moment before those of their mood (rest_faces)."""
        end = time.monotonic() + FINAL_FACES_S + 1
        while time.monotonic() < end and not person_busy():
            time.sleep(0.25)

    def tell_top_headlines(self, speaker: str, more: bool = False) -> str:
        """The main stories of the front page, 5 at a time, one line each
        (24-dic). After each batch, if the page has more, it asks "¿Quieres
        cinco más?" (person asked 24-dic); never the same story twice.
        more=True ("dame cinco titulares más" as an order): go on where the
        last batch stopped, if it was less than MORE_HEADLINES_S ago."""
        state = getattr(self, "headline_state", None)
        if more and state and time.monotonic() - state["at"] < MORE_HEADLINES_S \
                and state["told"] < len(state["titles"]):
            titles, told = state["titles"], state["told"]
        else:
            url = os.environ.get("STACKCHAN_NEWS_RSS", "").strip() or DEFAULT_NEWS_RSS
            try:
                titles = fetch_all_headlines(url)
            except Exception as exc:
                logger.warning("Voice order titulares: %s", exc)
                titles = []
            told = 0
            if more and titles and state:  # a new page: skip what was already told
                seen = set(state["titles"][:state["told"]])
                titles = [t for t in titles if t not in seen] or titles
        if not titles:
            self._speak(speaker, "Uy, ahora no consigo leer las noticias.", "triste")
            return "titulares (sin noticias)"
        start = told
        name = ROBOT_NAMES[speaker]

        def headline(i: int, title: str) -> str:
            return f"{SPANISH_ORDINAL.get(i, str(i))}: {title.rstrip(' .')}."

        def more_question(done: int) -> str:
            left = min(TOP_HEADLINES, len(titles) - done)
            ask = "¿Quieres uno más?" if left == 1 else f"¿Quieres {SPANISH_COUNT.get(left, str(left))} titulares más?"
            return f"{ask} Dime: sí, sí. O: no, no."

        for batch in range(TOP_HEADLINES_MAX_BATCHES):
            chunk = titles[told:told + TOP_HEADLINES]
            count = SPANISH_COUNT.get(len(chunk), str(len(chunk)))
            self._make_ahead(speaker, headline(1, chunk[0]))
            if told == 0:
                self._speak(speaker, f"Estos son los {count} titulares principales de hoy.", "tranquilo")
            elif len(chunk) == 1:
                self._speak(speaker, "Ahí va la última.", "tranquilo")
            else:
                self._speak(speaker, f"Ahí van {count} más.", "tranquilo")
            for i, title in enumerate(chunk, 1):
                # The next line is made while this one is read: no long pauses (25-dic).
                if i < len(chunk):
                    self._make_ahead(speaker, headline(i + 1, chunk[i]))
                elif told + len(chunk) < len(titles):
                    self._make_ahead(speaker, more_question(told + len(chunk)))
                self._speak(speaker, headline(i, title), "tranquilo")
                remember_told(title)  # "dame un titular" will pick another one
            told += len(chunk)
            self.headline_state = {"titles": titles, "told": told, "at": time.monotonic()}
            if told >= len(titles) or told - start >= TOP_HEADLINES * TOP_HEADLINES_MAX_BATCHES:
                self._speak(speaker, "Y esos son todos los de la portada.", "tranquilo")
                break
            transcript, answer = "", None
            for question in (more_question(told),
                             "Perdona, no te he entendido. Dime: sí, sí. O: no, no."):
                self.ask_quietly(speaker, question)
                transcript = self.wait_answer(speaker)
                answer = parse_titular_answer(transcript)
                if answer is not None or not transcript.strip():
                    break
            try:
                self.duo.led(speaker, (0, 0, 0))
            except Exception:
                pass
            if answer == "yes":
                continue
            if answer is None:  # 24-dic 16:00: no answer reached the robot
                self.headline_unanswered = time.monotonic()
                self._speak(speaker, f"No te he oído. Si quieres más, dime: {name}, dame cinco titulares más.",
                            "tranquilo")
            else:
                self._speak(speaker, f"Vale. Si luego quieres más, dime: {name}, dame cinco titulares más.",
                            "tranquilo")
            break
        return f"titulares del día ({start + 1}-{told})" if start else f"titulares del día ({told})"

    def _late_answer(self, text: str) -> str | None:
        """"yes" or "no" to the headlines, said after "no te he oído"."""
        if time.monotonic() - getattr(self, "headline_unanswered", -1e9) >= LATE_ANSWER_S:
            return None
        return parse_titular_answer(text)

    def run_order(self, order: Order, mic: str) -> str:
        duo = self.duo
        target = order.robot if order.robot in ("A", "B", "both") else mic
        speaker = mic if target == "both" else target
        robots = ["A", "B"] if target == "both" else [target]
        cmd = order.command
        if cmd is None:
            _, rest = find_name(order.text)
            late = self._late_answer(rest or order.text)  # "David, no, no" (25-dic)
            if late is not None:
                self.headline_unanswered = -1e9
            if late == "yes":
                return self.tell_top_headlines(speaker, more=True)
            if late == "no":
                self._speak(speaker, "Vale, pues ya está.", "tranquilo")
                return "titulares: no quiere más"
            if len(rest.split()) <= 1:  # only the name: "¿Sí?" and wait for the order
                duo.face(speaker, "happy")
                self._speak(speaker, "¿Sí? Dime.", "contento")
                self.voice.call_back(speaker)
                return "llamada (esperando la orden)"
            self._speak(speaker, "No te he entendido. Prueba con: baila, saca una foto, o cuéntame un chiste.",
                        "confundido")
            return "no entendida"
        if cmd in {"recuerda", "recuerdame", "recuerdos", "olvida"}:
            return self.memory_order(order, speaker)
        if cmd == "churu":
            results = {r: duo.client(r).pet(churu=True) for r in robots}
            if not results[speaker].get("success"):
                raise RuntimeError(str(results[speaker].get("error")))
            if results[speaker].get("reason") == "full":
                self._speak(speaker, "Uf, no me cabe ni uno más. Luego otro.", "contento")
            else:
                self._speak(speaker, random.choice(["¡Ñam! Gracias.", "¡Churu! Qué rico.", "¡Mmm! ¿Hay otro?"]),
                            "contento")
            return "churu para " + " y ".join(ROBOT_NAMES[r] for r in robots)
        if cmd == "ropa":
            if not all([duo.client(r).pet(wear=order.arg).get("success") for r in robots]):
                self._speak(speaker, "Eso aún no lo tengo. Hazme caricias y subiré de nivel.", "vergüenza")
                return f"ropa: {order.arg} (le falta nivel)"
            self._speak(speaker, "Vale, me lo quito." if order.arg == "nada" else "¿Qué tal me queda?", "contento")
            return f"ropa: {order.arg}"
        if cmd == "animo":
            text, mood = self.humor.how_are_you(speaker)
            self._speak(speaker, text, mood)
            return f"humor ({self.humor.mood(speaker)})"
        if cmd == "navidad" and self.navidad is not None:
            return self.navidad.order(order.arg, speaker)
        if cmd == "silencio":
            minutes = max(1.0, _env_float("STACKCHAN_VOICE_PAUSE_MIN", 60.0))
            self.paused_until = time.monotonic() + minutes * 60
            self._speak(speaker, "Vale, nos callamos un rato. Para volver, dime: despertad.", "tranquilo")
            return f"silencio {minutes:.0f} min"
        if cmd == "despertar":
            self.paused_until = 0.0
            self._speak(speaker, "¡Aquí estamos otra vez!", "contento")
            return "despertar"
        if cmd == "volumen":
            step = VOLUME_STEP if order.arg == "up" else -VOLUME_STEP
            before = get_volume(speaker)
            values = {r: set_volume(r, get_volume(r) + step) for r in robots}
            if values[speaker] == before:
                text = "Ya estoy al máximo." if step > 0 else "Más bajo ya no puedo."
            else:
                text = "¿Así está bien?" if step > 0 else "Vale, hablo más bajito. ¿Así?"
            self._speak(speaker, text, "contento" if step > 0 else "tranquilo")
            return "volumen " + ", ".join(f"{r} {v} %" for r, v in values.items())
        if cmd == "luz":
            colours = ["red", "green", "blue", "yellow", "orange", "purple", "pink", "cyan"]
            for r in robots:
                colour = random.choice(colours) if order.arg == "random" else order.arg
                duo.led(r, parse_colour(colour))
            self.tools["sound"](robot=target, sound="ping")
            return f"luz {order.arg}"
        if cmd == "hora":
            now = time.localtime()
            self._speak(speaker, time_in_words(now.tm_hour, now.tm_min), "tranquilo")
            return "hora"
        if cmd == "tiempo":
            return self.weather.tell(speaker, order.arg)
        if cmd == "temperatura":
            at, text = self.temperatures.get(speaker, (-math.inf, ""))
            if not text or time.monotonic() - at >= TEMPERATURE_KEEP_S:
                text = self.temperature_line(speaker)
            if text:
                self._speak(speaker, text, "tranquilo")
                return f"temperatura: {text}"
            self._speak(speaker, "Uy, ahora mismo no puedo leer el sensor.", "triste")
            return "temperatura (sin sensor)"
        if cmd == "foto":
            result = self.tools["photo"](photographer=speaker, announce="¡Patata!")
            if isinstance(result, str):
                self._speak(speaker, "Vaya, la cámara no me deja.", "triste")
                return f"foto falló: {result}"
            saved = ""
            for item in result:
                m = re.search(r"guardada en (.+?\.jpg)", str(item))
                if m:
                    src = Path(m.group(1))
                    dest_dir = Path(__file__).resolve().parent.parent / "fotos"
                    dest_dir.mkdir(exist_ok=True)
                    dest = dest_dir / time.strftime(f"foto_{robot_label(speaker)}_%Y%m%d_%H%M%S.jpg")
                    dest.write_bytes(src.read_bytes())
                    saved = str(dest)
            self._speak(duo.other(speaker), "¡Ha quedado genial!", "contento")
            self._speak(speaker, "Te la he guardado en la carpeta de fotos.", "contento")
            return f"foto ({saved or 'sin guardar'})"
        if cmd == "juegan":  # "jugad": between them (26-dic)
            result = self.play_each_other(order.arg)
            if result.startswith("❌"):
                self._speak(speaker, "Uy, ahora no podemos jugar.", "triste")
            return f"juegan entre ellos: {result}"
        if cmd == "juego":  # "¿jugamos?": one of the two games
            cmd = random.choice(["trivial", "piedra"])
        if cmd in ("trivial", "piedra"):
            try:
                result = self.tools["trivial"]() if cmd == "trivial" else self.tools["rps"](robot=speaker)
            except Exception as exc:
                logger.warning("Voice order %s: %s", cmd, exc)
                result = f"❌ {exc}"
            if result.startswith("❌"):
                self._speak(speaker, "Uy, ahora no puedo jugar.", "triste")
            return f"juego {cmd}: {result.splitlines()[0]}"
        if cmd == "chiste":
            self._play_lines(self.next_joke(), speaker)
            return "chiste"
        if cmd == "charla":
            self._play_lines(next_dialogue(), speaker)
            return "charla"
        if cmd == "noticia" and wants_more_headlines(order.text):
            return self.tell_top_headlines(speaker, more=True)
        if cmd == "noticia" and wants_top_headlines(order.text):
            return self.tell_top_headlines(speaker)
        if cmd == "noticia":
            try:
                title = fetch_random_headline(os.environ.get("STACKCHAN_NEWS_RSS", "").strip() or DEFAULT_NEWS_RSS)
            except Exception as exc:
                logger.warning("Voice order noticia: %s", exc)
                title = None
            if not title:
                self._speak(speaker, "Uy, ahora no consigo leer las noticias.", "triste")
                return "noticia (sin noticias)"
            self._speak(speaker, f"Ahí va: {title.rstrip(' .')}.", "tranquilo")
            return f"noticia «{title}»"
        if cmd == "miraos":
            self.tools["look"](mode="each_other", speed=40)
            return "miraos"
        if cmd == "mirame":
            for r in robots:
                x = _env_float(f"STACKCHAN_VOICE_LOOK_X_{r}", 0.0)
                duo.move(r, x, 40, 40)  # big turns become slow glides
                duo.face(r, "happy")
            self._speak(speaker, "¡Hola! Te estoy mirando.", "contento")
            return "mírame"
        if cmd == "baila":
            self.last_choreo = time.monotonic()
            name = random.choice([*CHOREOGRAPHIES, *RANDOM_DANCES])
            self.tools["dance"](style=name)
            return f"baila ({name})"
        if cmd == "saludo" and "buenos dias" in order.text and time.localtime().tm_hour < 14:
            return self.morning.greet(speaker)
        if cmd == "saludo":
            self._speak(speaker, random.choice(["¡Hola! ¿Qué tal estás?", "¡Hola, hola!", "¡Buenas! Aquí estamos."]),
                        "contento")
            return "saludo"
        return f"orden desconocida {cmd}"
