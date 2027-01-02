"""Spoken orders for the two robots (person asked 13-dic).

The normal firmware already records any voice it hears (RMS trigger, ~0.3 s)
and keeps the last recording until someone reads GET /audio. The autopilot
thread polls both robots while it waits between scenes; a fresh recording is
downloaded, transcribed with the local Whisper and parsed here:

  * "David, baila" / "Leti, cuéntame un chiste" / "chicos, ..."  (name)
  * long press on the head, then the order (source "touch", no name needed)
  * just the name ("¡Leti!") -> "¿Sí? Dime." and the next phrase of that
    robot counts without the name for a few seconds.

Recordings that may hold one of the robots' own voices (the other robot hears
it), or that are of unknown age (made while a scene was running), are dropped
without being transcribed. In the quiet hours (23-8) they listen too (1-ene).

Settings in .env:
  STACKCHAN_VOICE_COMMANDS="1"     0 = do not listen for orders
  STACKCHAN_VOICE_POLL_S="1.0"     seconds between checks of each robot
  STACKCHAN_VOICE_PAUSE_MIN="60"   minutes that "silencio" pauses the autopilot
  STACKCHAN_VOICE_LOOK_X_A="0"     yaw for "mírame" (where the person usually is)
  STACKCHAN_VOICE_LOOK_X_B="0"
Volume ("sube/baja el volumen") is kept per robot in %TEMP%/stackchan_volumen.json.
"""

from __future__ import annotations

import array
import difflib
import io
import math
import os
import logging
import re
import sys
import time
import wave
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Callable

from .activity import seconds_idle
from .memories import after_name, parse_about_me, parse_memory
from .news import normalize

logger = logging.getLogger(__name__)

# What the robots heard and did, for the person to check (*.log is git-ignored).
VOICE_LOG = Path(__file__).resolve().parent.parent / "voz.log"
VOICE_LOG_MAX = 200_000


def voice_log(message: str) -> None:
    """One line in voz.log (never raises; starts over past VOICE_LOG_MAX bytes)."""
    try:
        mode = "w" if VOICE_LOG.exists() and VOICE_LOG.stat().st_size > VOICE_LOG_MAX else "a"
        with open(VOICE_LOG, mode, encoding="utf-8") as f:
            f.write(f"{time.strftime('%Y-%m-%d %H:%M:%S')} {message}\n")
    except Exception:
        pass

# Whisper writes the names in many ways in Spanish. Normalized text (no accents).
# Names since 25-dic: David (A) and Leti (B), much easier to tell apart than
# "Claudio" and "Claudia". The old ones still work:
#  * the spellings that keep the last vowel decide the robot;
#  * the ones that lose it ("Claudi", "Clau") are for the robot that heard them;
#  * "Claude" (its name until 24-dic) and what Whisper made of it stay as A;
#  * a name whose start the mic cut ("audio", "avid", "eti") counts only as the
#    first word.
HEARD_BY = "mic"  # called by name, but not clear which one: the robot that heard it
NAME_PATTERNS = (
    ("B", r"leti|letis|letti|letty|lety|lettie|leticia|letizia|ledi|lepti|lecti|leiti|liti|yeti|beti|betti|betty|"
          r"let it|le ti|^eti|^etti|"
          r"claudia|clodia|glaudia|klaudia|cloudia|laudia|plaudia|flaudia|^audia"),
    ("A", r"david|davids|davit|davi|davis|davide|davied|daviz|davidt|dabid|dabit|dabi|deivid|deyvid|deivi|dave|"
          r"tavid|da vid|da bid|^avid|^abid|^avit|"
          r"claudio|claudios|clodio|glaudio|klaudio|cloudio|laudio|plaudio|flaudio|^audio|"
          r"claude|claud|clod|clode|cloud|klaud|glod|clow|clot|club|clob|glob|close|clos|clous|clauss"),
    (HEARD_BY, r"claudi|clau"),
    ("both", r"chicos|chicas|robots|robotitos|los dos|ambos|stack ?chan|stackchans?|stakchan"),
)
_NAME_RE = [(robot, re.compile(rf"\b(?:{pattern})\b")) for robot, pattern in NAME_PATTERNS]
OFFLINE_LOG_S = 300.0  # how often voz.log repeats that a robot does not answer
SHORT_ORDER_WORDS = 4  # "¡Baila!", "cuéntame un chiste": an order even without the name
NAME_MAX_WORD = 2  # the name must be among the first 3 words ("oye, David, ...")

COLOUR_WORDS = {
    "rojo": "red", "roja": "red", "verde": "green", "azul": "blue", "amarillo": "yellow",
    "amarilla": "yellow", "naranja": "orange", "morado": "purple", "morada": "purple",
    "lila": "purple", "violeta": "purple", "rosa": "pink", "rosita": "pink", "cian": "cyan",
    "celeste": "cyan", "blanco": "white", "blanca": "white", "calido": "warm", "calida": "warm",
}

# (command, words). Checked in this order; a word ending in "*" matches the
# start of a word. Whole normalized words only.
COMMANDS = (
    ("navidad", ("villancico*", "navid*", "canta", "cantad", "cantame", "cantanos", "cantais", "nochevieja",
                 "campanadas", "cuenta atras", "cuanto falta", "cuantos dias faltan", "cuantos dias quedan",
                 "feliz ano", "felices fiestas", "felices reyes")),
    ("despertar", ("despierta*", "despertad*", "despertaos", "volved", "activaos", "ya podeis hablar")),
    ("silencio", ("silencio", "callaos", "callate", "calla", "callad", "a dormir", "dormid", "duerme*",
                  "dejad de hablar", "basta", "para ya", "parad")),
    ("volumen", ("volumen", "mas alto", "mas fuerte", "mas bajo", "mas flojo", "mas suave", "mas bajito",
                 "habla alto", "habla bajo", "hablad alto", "hablad bajo", "bajito", "no se te oye",
                 "no te oigo", "sube*", "baja el", "baja la", "bajad")),
    ("trivial", ("trivial*", "hazme preguntas", "hazme una pregunta", "preguntas frikis")),
    ("piedra", ("piedra*", "tijera*")),
    ("churu", ("churu*", "churru*", "churro*", "chucheria*")),
    ("ropa", ("gorro", "bufanda", "pajarita", "corona", "la ropa")),
    ("luz", ("luz", "luces", "led", "leds", "color", "colores")),
    ("hora", ("que hora", "hora es", "la hora")),
    ("temperatura", ("temperatura", "tempera", "que calor", "que frio", "humedad", "grados", "cuanto calor",
                     "cuanto frio")),
    ("foto", ("foto*", "sacame", "retrato", "selfi*", "patata")),
    ("chiste", ("chiste*", "gracioso", "graciosa", "hazme reir", "algo divertido")),
    ("noticia", ("noticia*", "titular*", "periodico", "que pasa en el mundo", "principales")),
    ("charla", ("hablad", "charlad", "conversad", "dialogo", "charla*", "conversacion",
                "hablar entre", "hablad entre", "habla con", "hablas entre", "habla entre",
                "hablen entre", "entre vosotros", "entre ustedes", "entre los dos")),
    ("miraos", ("miraos", "mirarse", "miraros", "mirad entre", "mirate con", "cara a cara")),
    ("mirame", ("mirame", "miradme", "mira aqui", "mirad aqui", "aqui estoy")),
    ("baila", ("baila*", "bailad", "baile*", "coreografia*", "danza*", "a bailar")),
    ("animo", ("como estas", "como estais", "que tal estas", "que tal estais", "como te sientes",
               "como te encuentras", "que te pasa", "estas bien", "estas triste", "estas content*",
               "estas aburrid*", "estas enfadad*")),
    ("juego", ("jugamos", "juguemos", "a jugar", "jugar a algo", "jugar conmigo", "juega conmigo",
               "jugad conmigo")),
    ("saludo", ("hola", "buenos dias", "buenas tardes", "buenas noches", "buenas", "que tal")),
)


def _term_re(term: str) -> str:
    if term.endswith("*"):
        return rf"\b{re.escape(term[:-1])}"
    return rf"\b{re.escape(term)}\b"


_COMMAND_RE = [(cmd, re.compile("|".join(_term_re(t) for t in terms))) for cmd, terms in COMMANDS]


@dataclass
class Order:
    robot: str | None   # "A", "B", "both" or None (no name heard)
    command: str | None  # see COMMANDS, None = not understood
    arg: str = ""       # colour name for "luz", the fact for "recuerda"
    text: str = ""      # normalized transcript


def phonetic(text: str) -> str:
    """Spanish sound-alike spelling, for words Whisper hears slightly wrong:
    "payla" and "vaila" both become "baila"."""
    t = f" {text} "
    for a, b in (("ll", "i"), ("y", "i"), ("v", "b"), ("p", "b"), ("qu", "c"), ("k", "c"),
                 ("ce", "se"), ("ci", "si"), ("z", "s"), ("w", "u"), ("h", "")):
        t = t.replace(a, b)
    return " ".join(t.split())


_PHON_COMMAND_RE = [
    (cmd, re.compile("|".join(_term_re(phonetic(t[:-1]) + "*" if t.endswith("*") else phonetic(t))
                              for t in terms)))
    for cmd, terms in COMMANDS
]


_CHAT_RE = re.compile(r"\bhabl\w*\b.*\b(?:vosotros|vosotras|ustedes)\b")
FUZZY_MIN_LEN = 5
# Single order words for the "one letter wrong" pass. Not lights/volume/hello
# (short or common words), not silence/wake up ("pared" must not pause the
# robots for an hour) and not "hablad" ("¿me hablas?" is not a chat order).
_FUZZY_WORDS = [
    (cmd, tuple(t.rstrip("*") for t in terms
                if " " not in t and len(t.rstrip("*")) >= FUZZY_MIN_LEN and not t.startswith("habl")))
    for cmd, terms in COMMANDS if cmd not in {"churu", "ropa", "navidad", "luz", "volumen", "saludo", "juego", "animo", "silencio", "despertar"}
]


def _one_edit(a: str, b: str) -> bool:
    """True if a and b differ in at most one letter (change, add or drop)."""
    if a == b:
        return True
    if abs(len(a) - len(b)) > 1:
        return False
    if len(a) == len(b):
        return sum(x != y for x, y in zip(a, b)) == 1
    if len(a) > len(b):
        a, b = b, a
    for i in range(len(b)):
        if a == b[:i] + b[i + 1:]:
            return True
    return False


# Phrases Whisper makes up from noise or silence (YouTube subtitles credits).
HALLUCINATIONS = re.compile(
    r"amara\s*org|subtitulos (?:por|realizados|en espanol)|iglesia de jesucristo|suscribete|gracias por ver|www\s|\.org\b|\.com\b")


def is_hallucination(transcript: str) -> bool:
    text = normalize(transcript or "")
    raw = (transcript or "").lower()
    if text in {"gracias", "muchas gracias"}:
        return True  # a noise, for the big model: Leti answered it at 00:52 and 02:15 (2-ene)
    if HALLUCINATIONS.search(text) or re.search(r"www\.|\.org\b|\.com\b", raw):
        return True
    # With a hint, Whisper may "hear" the hint itself in noise.
    hint = whisper_hint()
    return bool(hint) and len(text.split()) >= 5 and text in normalize(hint)


# Hint for Whisper with the words of the orders, so it writes "baila" and not
# "maila" (19-dic). STACKCHAN_VOICE_PROMPT overrides it; "0" turns it off.
# "¿qué recuerdas?" is not in it: "¿qué hora es?" was written that way (25-dic).
WHISPER_HINT = ("David, Leti, chicos: baila, bailad, hablad entre vosotros, cuéntame un chiste, "
                "una noticia, saca una foto, miraos, mírame, ¿qué hora es?, ¿qué tiempo hace hoy?, ¿qué tiempo hará mañana?, jugamos al trivial, "
                "piedra, papel o tijera, jugad entre vosotros, tres en raya, silencio, despertad, cantad un villancico, "
                "recuerda que, olvida eso, ¿cómo estás?")


def whisper_hint() -> str | None:
    value = os.environ.get("STACKCHAN_VOICE_PROMPT", "").strip()
    if value in {"0", "off", "no"}:
        return None
    return value or WHISPER_HINT


def find_name(text: str) -> tuple[str | None, str]:
    """(robot, text after the name). The name must be among the first words.
    HEARD_BY: they said a name, but it could be either of the two."""
    words = text.split()
    head = " ".join(words[:NAME_MAX_WORD + 1])
    best: tuple[int, int, str] | None = None
    for robot, regex in _NAME_RE:
        m = regex.search(head)
        if m and (best is None or m.start() < best[0]):
            best = (m.start(), m.end(), robot)
    if best is None:
        return None, text
    return best[2], text[best[1]:].strip()


# "Jugad" (you two) is for them to play against each other (26-dic); "jugamos"
# or "jugad conmigo" is with the person. "Jugad a tres en raya" was heard as
# "Juga, está interesante", so "juga" counts too.
_THREE_RE = re.compile(r"\b(?:tres|3) en (?:raya|rayas|ralla|rallas|linea)\b")
_YOU_PLAY_RE = re.compile(r"\b(?:jugad|juga|jugat|jugaz)\b|\bj(?:ug|ueg)\w* .*\bentre (?:vosotros|vosotras|ustedes|ellos|los dos)\b"
                          r"|\bjueg(?:uen|an) (?:los dos|juntos)\b")
_WITH_ME_RE = re.compile(r"\b(?:conmigo|trivial\w*|preguntas)\b")


def parse_robot_game(text: str) -> str | None:
    """"raya", "piedra" or "" (any) if they are told to play between them, else None."""
    if _THREE_RE.search(text):
        return "raya"
    if _YOU_PLAY_RE.search(text) and not _WITH_ME_RE.search(text):
        return "piedra" if re.search(r"\b(?:piedra|papel|tijera)", text) else ""
    return None


_DRESS_RE = re.compile(r"\b(?:pon|ponte|ponle|poned|poneos|viste|vistete|vestios|lleva|quita\w*|fuera)\b")


# The weather (1-ene): "¿qué tiempo hace hoy?", "¿qué tiempo hará mañana?". The
# mic may cut the "qué". Not "¿cuánto tiempo hace que...?".
_WEATHER_RE = re.compile(
    r"(?<!cuanto )\btiempo (?:hace|hara|ara|hay|habra|tenemos|tendremos|va a hacer|va a haber)\b(?! (?:que|de)\b)"
    r"|\b(?:di|dime|dinos|cuenta|cuentame|cuentanos) (?:el|que) tiempo\b|\bel tiempo (?:de|para) (?:hoy|manana)\b"
    r"|\b(?:temperatura|frio|calor|grados) (?:hara|va a hacer)\b|\b(?:hara|va a hacer) (?:frio|calor)\b")
_RAIN_RE = re.compile(r"\b(?:llovera|va a llover|prevision del tiempo|pronostico)\b")
_OTHER_DAY_RE = re.compile(r"\bpasado manana\b|\b(?:lunes|martes|miercoles|jueves|viernes|sabado|domingo|semana)\b")


def parse_weather(text: str) -> str | None:
    """"hoy", "manana", "los dos" or "otro" (a day they do not know), else None."""
    if not (_WEATHER_RE.search(text) or _RAIN_RE.search(text)):
        return None
    if _OTHER_DAY_RE.search(text):
        return "otro"
    tomorrow = re.search(r"(?<!esta )(?<!por la )(?<!de la )\bmanana\b", text)
    if tomorrow:
        return "los dos" if re.search(r"\bhoy\b", text) else "manana"
    return "hoy"


def parse_command(text: str) -> tuple[str | None, str]:
    """(command, arg) for normalized text without the name."""
    game = parse_robot_game(text)
    if game is not None:
        return "juegan", game
    day = parse_weather(text)
    if day is not None:
        return "tiempo", day
    for cmd, regex in _COMMAND_RE:
        if regex.search(text):
            if cmd == "ropa" and not _DRESS_RE.search(text):
                continue  # "me han puesto una corona", "baila con la bufanda"
            if cmd == "volumen":
                down = re.search(r"\b(baj\w*|flojo|suave)\b", text)
                return cmd, "down" if down else "up"
            if cmd == "navidad":
                if re.search(r"\bfeli(?:z|ces)\b", text):
                    return cmd, "feliz"
                if re.search(r"\b(?:luz|luces|leds?)\b", text):
                    return cmd, "luces"
                falta = re.search(r"\b(?:cuanto|cuantos|cuenta|nochevieja|campanadas)\b", text)
                return cmd, "falta" if falta else ""
            if cmd == "ropa":
                if re.search(r"\b(?:quita\w*|fuera)\b", text):
                    return cmd, "nada"
                if "fiesta" in text:
                    return cmd, "fiesta"
                worn = re.search(r"\b(gorro|bufanda|pajarita|corona)\b", text)
                return (cmd, worn.group(1)) if worn else (None, "")
            if cmd == "luz":
                if re.search(r"\b(apaga\w*|quita\w*|fuera)\b", text):
                    return cmd, "off"
                for word in text.split():
                    if word in COLOUR_WORDS:
                        return cmd, COLOUR_WORDS[word]
                return cmd, "random"
            return cmd, ""
    # "habla centra vosotros" (19-dic): any "habl..." plus "vosotros" is a chat.
    if _CHAT_RE.search(text):
        return "charla", ""
    # Second try with sound-alike spelling ("payla" = "baila").
    # Not for the churu: "curro" (work) sounds the same there.
    sounds = phonetic(text)
    for cmd, regex in _PHON_COMMAND_RE:
        if cmd not in {"luz", "ropa", "churu"} and regex.search(sounds):
            return cmd, ""
    # Third try: one letter wrong in an order word ("maila" = "baila",
    # "hablas" = "hablad"; 19-dic). Only words of 5+ letters.
    for word in text.split():
        if len(word) < FUZZY_MIN_LEN:
            continue
        for cmd, keywords in _FUZZY_WORDS:
            if any(_one_edit(word, kw) for kw in keywords):
                return cmd, ""
    # "rojo" alone after the name also means lights
    for word in text.split():
        if word in COLOUR_WORDS:
            return "luz", COLOUR_WORDS[word]
    return None, ""


# What Whisper wrote for "David, ¿qué hora es?" twice (1-ene). Only after a name.
MISHEARD_TIME = {"que habras", "que veras"}


def parse_order(transcript: str, *, need_name: bool = True) -> Order | None:
    """The order in a transcript, or None if it is not for the robots (no name
    when one is needed). Order.command None = they were called but the order
    was not understood (or only the name was said)."""
    text = normalize(transcript or "")
    if not text or is_hallucination(transcript):
        return None
    robot, rest = find_name(text)
    if robot is None:
        rest = text
    # Things to remember go first: "recuerda que mañana tengo baile" is not a
    # dance order. Only when they talk to the robots (name, touch or follow-up).
    to_us = robot is not None or not need_name
    raw = after_name(transcript, len(text.split()) - len(rest.split())) if robot else transcript
    memory = parse_memory(raw) if to_us else None
    if memory is not None:
        return Order(robot=None if robot == HEARD_BY else robot, command=memory[0], arg=memory[1], text=text)
    command, arg = parse_command(rest)
    if command is None and robot is not None and rest.strip() in MISHEARD_TIME:
        command = "hora"
    if robot == HEARD_BY:
        robot = None
    if command is None and to_us:
        fact = parse_about_me(raw)  # "Leti, mañana tengo médico"
        if fact:
            return Order(robot=robot, command="recuerda", arg=fact, text=text)
    if not to_us and command == "tiempo" and _RAIN_RE.search(text):
        return None  # "va a llover" between people is not an order
    if not to_us and command == "navidad" and arg in {"falta", "feliz"}:
        return None  # "¿cuánto falta?" between people is not an order
    if not to_us:
        # The mic often cuts the first word ("David, baila" arrives as "¡Baila!"),
        # so a short phrase that is just an order also counts (13-dic test).
        if command is None or command in {"saludo", "juego", "animo", "churu", "ropa"} or len(text.split()) > SHORT_ORDER_WORDS:
            return None
    return Order(robot=robot, command=command, arg=arg, text=text)


NUMBERS = ["doce", "una", "dos", "tres", "cuatro", "cinco", "seis", "siete", "ocho", "nueve",
           "diez", "once", "doce"]


def time_in_words(hour: int, minute: int) -> str:
    """Spanish clock time: "Son las cinco y cuarto de la tarde"."""
    if minute > 30 and minute not in (31, 32, 33, 34):
        hour, minute, sign = hour + 1, 60 - minute, "menos"
    else:
        sign = "y"
    hour %= 24
    h12 = NUMBERS[hour % 12]
    verb = "Es la" if h12 == "una" else "Son las"
    if minute == 0:
        mins = " en punto"
    elif minute == 15:
        mins = f" {sign} cuarto"
    elif minute == 30:
        mins = " y media"
    else:
        mins = f" {sign} {minute}"
    if 6 <= hour < 13:
        part = "de la mañana"
    elif 13 <= hour < 21:
        part = "de la tarde"
    elif hour == 0 or hour >= 21:
        part = "de la noche"
    else:
        part = "de la madrugada"
    if hour == 12:
        part = "del mediodía"
    return f"{verb} {h12}{mins} {part}."


def wav_seconds(data: bytes) -> float:
    try:
        with wave.open(io.BytesIO(data)) as w:
            return w.getnframes() / float(w.getframerate() or 16000)
    except Exception:
        return max(0.0, (len(data) - 44) / 32000.0)  # 16 kHz, 16 bit, mono


BOOST_LEVEL = 0.08   # voice level (RMS) that louder() aims at
MAX_BOOST = 10.0
VOICE_OVER_ROOM = 4.0  # voice level / room level that makes a recording worth boosting
NAME_WAIT_S = 1.5  # an order came without a name: wait this long for the other robot's recording
TALKED_RECENTLY_S = 10.0
AFTER_ANSWER_S = 15.0  # a question said on top of the end of an answer is looked at this long after it
DROPPED_KEEP_S = 8.0  # a recording thrown away is still looked at this long for a name
FRESH_MAX_S = 30.0  # longest gap between two checks that still counts as listening
TOUCH_KEEP_S = 30.0  # a question made by touching the head while the other robot talked: up to this old


def _mono_samples(data: bytes) -> tuple[array.array, int]:
    with wave.open(io.BytesIO(data)) as w:
        if w.getsampwidth() != 2 or w.getnchannels() != 1:
            raise ValueError("not 16 bit mono")
        samples = array.array("h", w.readframes(w.getnframes()))
        rate = w.getframerate()
    if sys.byteorder != "little":
        samples.byteswap()
    return samples, rate


def _voice_and_room(samples: array.array, rate: int) -> tuple[float, float]:
    """Level (RMS, 0-1) of the voice (third loudest 100 ms, so a knock does not
    count) and of the room. The same measure as the firmware."""
    step = max(1, rate // 10)
    levels = sorted(math.sqrt(sum(x * x for x in samples[i:i + step]) / step) / 32768.0
                    for i in range(0, len(samples) - step + 1, step))
    return (levels[-min(3, len(levels))], levels[len(levels) // 5]) if levels else (0.0, 0.0)


def wav_levels(data: bytes) -> str:
    """How loud the voice and the room were, for voz.log (numbers, no sound)."""
    try:
        return ", voz {:.4f}, fondo {:.4f}".format(*_voice_and_room(*_mono_samples(data)))
    except Exception:
        return ""


def has_s_sound(data: bytes) -> bool:
    """True if the voice has an "s" ("sí, sí"): a hiss clearly over the room for
    0.06 s or more. A "no, no" never has one."""
    try:
        samples, rate = _mono_samples(data)
        step = max(1, rate // 50)
        frames = []
        for i in range(1, len(samples) - step, step):
            energy = sum(x * x for x in samples[i:i + step])
            change = sum((samples[k] - samples[k - 1]) ** 2 for k in range(i, i + step))
            frames.append((energy / step, change / energy if energy else 0.0))
        if not frames:
            return False
        room = max(1.0, sorted(e for e, _ in frames)[len(frames) // 5])
        run = 0
        for energy, hiss in frames:
            run = run + 1 if energy > 9.0 * room and hiss > 1.0 else 0
            if run >= 3:
                return True
    except Exception:
        pass
    return False


def stands_out(data: bytes) -> bool:
    """True if something in the recording is clearly over the noise of the room."""
    try:
        voice, room = _voice_and_room(*_mono_samples(data))
        return voice >= VOICE_OVER_ROOM * room
    except Exception:
        return False


def names_a_robot(said: str) -> bool:
    return any(regex.search(normalize(said)) for _, regex in _NAME_RE)


def is_echo(heard: str, said: str) -> bool:
    """True if what a mic heard is what a robot has just said (1-ene: Leti, touched while
    David told the time, took «Son las diez menos ocho de la noche» for an order)."""
    a, b = normalize(heard).split(), normalize(said).split()
    if len(a) < 3 or not b:
        return False
    same = sum(m.size for m in difflib.SequenceMatcher(None, a, b, autojunk=False).get_matching_blocks())
    return same / len(a) >= 0.8


def louder(data: bytes) -> bytes:
    """A quiet recording made louder: Whisper's voice filter throws away speech
    that is too low (Leti's questions came out empty, 25-dic). The same
    recording if it is loud enough, silent, or anything fails."""
    try:
        samples, rate = _mono_samples(data)
        voice, _ = _voice_and_room(samples, rate)
        gain = min(MAX_BOOST, BOOST_LEVEL / voice) if voice > 0.0005 else 1.0
        if gain < 1.2:
            return data
        out = array.array("h", (max(-32768, min(32767, int(x * gain))) for x in samples))
        if sys.byteorder != "little":
            out.byteswap()
        buf = io.BytesIO()
        with wave.open(buf, "wb") as w:
            w.setnchannels(1)
            w.setsampwidth(2)
            w.setframerate(rate)
            w.writeframes(out.tobytes())
        return buf.getvalue()
    except Exception:
        return data


@dataclass
class Heard:
    robot: str     # robot whose microphone recorded it
    source: str    # "voice" or "touch"
    text: str      # transcript
    music: float = 0.0  # how much it sounds like music (music_ear.py)


class VoiceListener:
    """Checks both robots for fresh recordings. Runs in the autopilot thread only
    (no thread of its own), between scenes."""

    def __init__(self, clients: Callable[[str], Any], transcribe: Callable[[Path], str],
                 audio_dir: Path, poll_s: float = 0.5, probe_timeout: float = 3.0):
        self.clients = clients
        self.transcribe = transcribe
        self.audio_dir = audio_dir
        self.poll_s = max(0.5, poll_s)
        self.probe_timeout = probe_timeout
        self.last_poll = 0.0
        # Last time the robot had no recording ready (monotonic). A recording that
        # is ready without an empty check just before it is of unknown age.
        self.last_seen_empty: dict[str, float] = {"A": 0.0, "B": 0.0}
        # The mic was recording when the robots stopped talking: that recording
        # probably holds a robot's voice.
        self.drop_next: dict[str, bool] = {"A": False, "B": False}
        self.touch_kept: dict[str, bool] = {"A": False, "B": False}  # see robots_talked()
        self.offline_until: dict[str, float] = {"A": 0.0, "B": 0.0}
        self.offline_since: dict[str, float] = {}  # monotonic start of the current outage
        self.offline_logged: dict[str, float] = {}
        self.mic_off_since: dict[str, float] = {}  # mic in booth mode (off) since
        self.mic_off_logged: dict[str, float] = {}
        self.followup: dict[str, float] = {"A": 0.0, "B": 0.0}  # name only: next phrase counts
        self.need_reset = True
        self.quiet_since = 0.0  # monotonic time the robots were last seen to stop talking
        self.busy_since = 0.0  # monotonic start of the transcription running now (0 = none)
        self.on_transcribe: Callable[[], Any] | None = None  # e.g. mark the lease as busy
        self.on_status: Callable[[str, dict], None] | None = None  # every GET /audio/status (caresses)
        # Recordings thrown away because a robot was talking: one may still hold the
        # name that the robot just called missed (see who_was_named).
        self.dropped: dict[str, tuple[float, bytes]] = {}
        self.answered_at = -math.inf  # end of the last answer without robot names in it
        self.quick: Callable[[], bool] = lambda: False  # True: understanding takes 0.2 s (NVIDIA card)
        self.on_recording: Callable[[str, str, float, bool], None] | None = None  # (robot, source, seconds, clear voice)
        self.on_audio: Callable[[str, str, bytes], float] | None = None  # (robot, source, wav) -> music score

    def pause(self) -> None:
        """Something else is using the robots (a scene, the person, quiet hours):
        whatever they record meanwhile is not an order for us."""
        self.need_reset = True

    def robots_talked(self) -> None:
        """Call right after the robots stop talking. A recording that is ready now
        is old; one that is still being recorded holds a robot's voice. But a recent
        one made by touching the head is a question to that robot while the other
        was talking: it is kept (25-dic)."""
        self.need_reset = False
        now = self.quiet_since = time.monotonic()
        for robot in ("A", "B"):
            seen_empty = self.last_seen_empty[robot]
            self.last_seen_empty[robot] = 0.0
            self.drop_next[robot] = self.touch_kept[robot] = False
            client = self.clients(robot)
            if client is None or now < self.offline_until[robot]:
                continue
            try:
                audio = client.audio_status(timeout=self.probe_timeout)
                mic = str(client.playback_status(timeout=self.probe_timeout).get("mic_state", "")).lower()
            except Exception:
                continue
            if mic not in {"", "idle"}:
                self.drop_next[robot] = True
            if not audio.get("ready"):
                self.last_seen_empty[robot] = time.monotonic()
            elif str(audio.get("source") or "").lower() == "touch":
                self.touch_kept[robot] = seen_empty > 0 and now - seen_empty <= TOUCH_KEEP_S

    def poll(self) -> Heard | None:
        if self.need_reset:
            self.robots_talked()
        now = time.monotonic()
        if now - self.last_poll < self.poll_s:
            return None
        self.last_poll = now
        for robot in ("A", "B"):
            heard = self._poll_robot(robot)
            if heard is not None:
                return heard
        return None

    def _poll_robot(self, robot: str) -> Heard | None:
        now = time.monotonic()
        if now < self.offline_until[robot]:
            return None
        client = self.clients(robot)
        if client is None:
            return None
        try:
            status = client.audio_status(timeout=self.probe_timeout)
        except Exception as exc:
            # 26-dic: Leti failed here for 40 min with a single log line. Say it
            # again every OFFLINE_LOG_S, with the error, and say when it is back.
            since = self.offline_since.get(robot, 0.0)
            if not since:
                self.offline_since[robot] = now
                voice_log(f"{robot}: no responde ({type(exc).__name__}), lo intento cada 30 s")
            elif now - self.offline_logged.get(robot, since) >= OFFLINE_LOG_S:
                voice_log(f"{robot}: sigue sin responder desde hace {(now - since) / 60:.0f} min "
                          f"({type(exc).__name__}: {str(exc)[:120]}); no le llegan órdenes")
                self.offline_logged[robot] = now
            self.offline_until[robot] = now + 30.0  # off or unreachable: try later
            self.last_seen_empty[robot] = 0.0
            return None
        if self.offline_since.get(robot):
            voice_log(f"{robot}: vuelve a responder tras {(now - self.offline_since[robot]) / 60:.0f} min")
            self.offline_since[robot] = 0.0
            self.offline_logged.pop(robot, None)
        if self.on_status is not None:
            self.on_status(robot, status)
        if status.get("booth_mode"):
            # 26-dic: Leti kept its mic off for an hour after a failed resume and
            # nothing said so. Say it after OFFLINE_LOG_S, and again every OFFLINE_LOG_S.
            since = self.mic_off_since.setdefault(robot, now)
            last = self.mic_off_logged.get(robot)
            if now - since >= OFFLINE_LOG_S and (last is None or now - last >= OFFLINE_LOG_S):
                voice_log(f"{robot}: micro apagado (modo salida) desde hace {(now - since) / 60:.0f} min; "
                          "no le llegan órdenes")
                self.mic_off_logged[robot] = now
            return None
        if self.mic_off_since.pop(robot, None) is not None and self.mic_off_logged.pop(robot, None):
            voice_log(f"{robot}: micro encendido otra vez")
        if not status.get("ready"):
            self.last_seen_empty[robot] = now
            return None
        source = str(status.get("source") or "voice").lower()
        seen_empty = self.last_seen_empty[robot]
        gap = now - seen_empty
        # A slow silent job between two checks (the cat look takes photos) does not make
        # an order old (26-dic), unless a tool may have made the robots talk meanwhile.
        fresh = seen_empty > 0 and (gap <= max(4.0, self.poll_s * 3 + 1.0) or gap <= min(FRESH_MAX_S, seconds_idle()))
        try:  # never download while it plays something (a robot hung on that, 13-dic)
            playback = client.playback_status(timeout=self.probe_timeout)
        except Exception:
            return None
        if playback.get("playing") or int(playback.get("audio_queue_depth") or 0) > 0:
            voice_log(f"{robot}: grabación lista pero está sonando algo; la descarto luego")
            self.drop_next[robot] = True  # it may also hold that sound
            return None
        contaminated = self.drop_next[robot]
        fresh = fresh or (source == "touch" and self.touch_kept[robot])
        self.drop_next[robot] = self.touch_kept[robot] = False
        try:
            data = client.get_audio()  # reading it clears it on the robot
        except Exception as exc:
            logger.warning("Voice orders: could not read %s's recording: %s", robot, exc)
            voice_log(f"{robot}: no pude descargar la grabación ({exc})")
            return None
        self.last_seen_empty[robot] = time.monotonic()
        if not data:
            return None
        if contaminated and source != "touch":
            text = self._question_after_answer(robot, data) if fresh else ""
            if text:
                voice_log(f"{robot}: orden dicha nada más acabar una respuesta: «{text}»")
                return Heard(robot=robot, source=source, text=text)
            logger.info("Voice orders: dropped %s's recording (robots were talking)", robot)
            voice_log(f"{robot}: grabación descartada (los robots estaban hablando)")
            self.dropped[robot] = (time.monotonic(), data)
            return None
        if not fresh:
            logger.info("Voice orders: dropped an old recording of %s", robot)
            why = "de durante una escena" if seen_empty <= 0 else f"hacía {gap:.0f} s que no miraba"
            voice_log(f"{robot}: grabación descartada (antigua, {why})")
            self.dropped[robot] = (time.monotonic(), data)
            return None
        seconds = wav_seconds(data)
        music = self.on_audio(robot, source, data) if self.on_audio is not None else 0.0
        path = self.audio_dir / f"voz_{robot}_{int(time.time() * 1000)}.wav"
        voice_log(f"{robot}: grabación nueva ({source}, {seconds:.1f} s{wav_levels(data)}), transcribiendo...")
        t0 = time.monotonic()
        try:
            if self.on_transcribe is not None:
                self.on_transcribe()
            self.busy_since = t0
            # Louder noise would only make Whisper invent phrases: without a touch,
            # only a voice well over the room, and not music (26-dic: orders said
            # from a distance came out empty).
            boost = source == "touch" or (music < 0.2 and stands_out(data))
            if self.on_recording is not None:
                self.on_recording(robot, source, seconds, boost)
            path.write_bytes(louder(data) if boost else data)
            text = self.transcribe(path) or ""
        except Exception as exc:
            logger.warning("Voice orders: transcription failed: %s", exc)
            voice_log(f"{robot}: Whisper falló: {exc}")
            return None
        finally:
            self.busy_since = 0.0
            try:
                path.unlink()
            except OSError:
                pass
        logger.info("Voice orders: %s heard (%s, %.1f s): %s", robot, source, seconds, text)
        voice_log(f"{robot}: oído en {time.monotonic() - t0:.1f} s: «{text}»" + (f" (música {music:.0%})" if music >= 0.2 else ""))
        if (source != "touch" and text.strip() and time.monotonic() > self.followup[robot]
                and find_name(normalize(text))[0] is None and self._other_touched(robot)):
            other = "B" if robot == "A" else "A"
            voice_log(f"{robot}: se lo dicen a {other}, que está grabando porque le han tocado la cabeza")
            return None
        return Heard(robot=robot, source=source, text=text, music=music)

    def _other_touched(self, robot: str) -> bool:
        """2-ene 18:26: Leti was touched and asked the time, but David heard it too,
        finished recording first and answered. Is the other robot recording, or has it
        just recorded, because its head was touched? Then that one answers."""
        other = "B" if robot == "A" else "A"
        client = self.clients(other)
        if client is None or self.last_seen_empty[other] <= 0 or time.monotonic() < self.offline_until[other]:
            return False
        try:
            if client.playback_status(timeout=self.probe_timeout).get("mic_recording_source") == "touch":
                return True
            audio = client.audio_status(timeout=self.probe_timeout)  # it may have just finished
            return bool(audio.get("ready")) and str(audio.get("source") or "").lower() == "touch"
        except Exception:
            return False

    def call_back(self, robot: str, seconds: float = 12.0) -> None:
        """Only the name was said: the next phrase of this robot needs no name."""
        self.followup[robot] = time.monotonic() + seconds

    def _question_after_answer(self, robot: str, data: bytes) -> str:
        """1-ene 22:02: the time asked again right after an answer was thrown away,
        twice, as it could hold a robot's voice. From the name on, it is an order:
        the answer before it had no names. "" = nothing there for the robots."""
        if not self.quick() or time.monotonic() - self.answered_at > AFTER_ANSWER_S:
            return ""
        if self.on_recording is not None:  # the time is got ready meanwhile, as in _poll_robot()
            self.on_recording(robot, "voice", wav_seconds(data), stands_out(data))
        heard = self._other_heard(robot, data, 0.0)
        raw, words = heard.split(), normalize(heard).split()
        if len(raw) != len(words):
            raw = words
        for i in reversed(range(len(words))):
            if any(regex.match(words[i]) for _, regex in _NAME_RE):
                text = " ".join(raw[i:])
                order = parse_order(text)
                return text if order is not None and order.command is not None else ""
        return ""

    def who_was_named(self, robot: str) -> str | None:
        """Right after a robot talks its mic comes back late and misses the first word:
        1-ene "David, ¿qué hora es?" reached Leti as "¿qué hora es?" and she answered,
        twice. The other robot, whose mic was on, may have recorded it, mixed with Leti's
        voice: is its own name in there? If it is still recording, wait a little."""
        other = "B" if robot == "A" else "A"
        at, data = self.dropped.pop(other, (0.0, b""))
        if time.monotonic() - at > DROPPED_KEEP_S:
            data = b""
        # Only worth waiting for when a robot has just talked: otherwise this mic was on.
        talked = time.monotonic() - self.quiet_since < TALKED_RECENTLY_S
        text = self._other_heard(other, data, NAME_WAIT_S if talked else 0.0)
        names = [name for name, regex in _NAME_RE if name in ("A", "B") and regex.search(normalize(text))]
        return other if names == [other] else None

    def second_opinion(self, order: Order, robot: str) -> Order:
        """1-ene 21:56: David wrote "David, ¿qué habrás?" for "¿qué hora es?". The other
        robot recorded the same phrase: if it heard an order, that one is carried out."""
        other = "B" if robot == "A" else "A"
        if self.last_seen_empty[other] <= 0 or self.drop_next[other]:
            return order  # what it holds may be old, or a robot talking
        text = self._other_heard(other, b"", NAME_WAIT_S)
        better = parse_order(text, need_name=False) if text else None
        if better is None or better.command is None or better.robot not in (None, order.robot):
            return order
        voice_log(f"{robot}: no se entendía; {other} oyó «{text}»")
        better.robot = order.robot
        return better

    def _other_heard(self, other: str, data: bytes, wait_s: float) -> str:
        """What the other robot recorded: data, or else what it holds now. If it is
        still recording, up to wait_s are waited."""
        try:
            client = self.clients(other)
            deadline = time.monotonic() + wait_s
            while not data and client is not None and time.monotonic() >= self.offline_until[other]:
                playback = client.playback_status(timeout=self.probe_timeout)
                if playback.get("playing"):
                    break
                if client.audio_status(timeout=self.probe_timeout).get("ready"):
                    data = client.get_audio() or b""
                    self.drop_next[other] = False
                    break
                if str(playback.get("mic_state", "")).lower() not in {"recording", "sending"} \
                        or time.monotonic() > deadline:
                    break
                time.sleep(0.2)
            if not data:
                return ""
            path = self.audio_dir / f"voz_{other}_{int(time.time() * 1000)}_nombre.wav"
            try:
                path.write_bytes(louder(data))
                return self.transcribe(path) or ""
            finally:
                path.unlink(missing_ok=True)
        except Exception as exc:
            logger.warning("Voice orders: the other recording was not read: %s", exc)
            return ""

    def order_for(self, heard: Heard) -> Order | None:
        """The order in what a robot heard. Touch, or a phrase right after the
        robot was called by its name, needs no name."""
        need_name = heard.source != "touch" and time.monotonic() > self.followup[heard.robot]
        order = parse_order(heard.text, need_name=need_name)
        if order is None:
            return None
        self.followup[heard.robot] = 0.0
        if order.robot is None and heard.source != "touch" and self.quick():
            order.robot = self.who_was_named(heard.robot)
            if order.robot is not None:
                voice_log(f"{heard.robot}: la orden era para {order.robot}, que oyó su nombre")
        elif (order.command is None and order.robot is not None and heard.source != "touch"
                and find_name(order.text)[1].strip() and self.quick()):
            order = self.second_opinion(order, heard.robot)
        # The robot whose head was touched answers, whatever name was understood:
        # Whisper wrote "Claudio" for "Claudia" twice (25-dic). "Chicos" is still both.
        if order.robot is None or (heard.source == "touch" and order.robot != "both"):
            order.robot = heard.robot
        return order
