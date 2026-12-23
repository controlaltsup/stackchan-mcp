"""Christmas mode for the two robots (person asked 23-dic): carols shared by
Claude and Claudia, red and green lights, and the New Year's Eve countdown.

Active until the end of 6 January 2027 (Reyes), PC local time; after that it
switches itself off and nothing here runs again (on purpose: no next year).

  * The usual "speaking" LED colours become red (Claude) and green (Claudia).
  * About one autopilot scene in three is a Christmas one (weight SCENE_WEIGHT
    in Autopilot.play_random): a carol (at most one
    every CAROL_MIN_INTERVAL), a short dialogue for the date, or lights.
  * 31 December: "faltan N horas" from 20:00, then the last minute, a spoken
    10-9-8..., twelve bell strikes from 00:00:00 (one every 3 s, for the grapes)
    and "Feliz año", then one carol. This is the ONLY exception to the 23-8
    silence: just these events and the spoken orders, never the random scenes.
  * A robot cannot sing with edge-tts: it plays the tune with a bell sound made
    here and recites the words over it. Tunes and Spanish words of the first
    three carols are traditional; the words of the other two are our own.

The switch and the events already done are in %TEMP%/stackchan_navidad.json,
shared by both stackchan servers. Pure Python audio (no numpy in worker
threads: that import deadlocked on Windows, 13-dic).
"""

from __future__ import annotations

import array
import json
import logging
import math
import os
import random
import sys
import tempfile
import time
import uuid
import wave
from dataclasses import dataclass
from datetime import datetime, timedelta
from pathlib import Path
from typing import Any, Callable

from .activity import is_autopilot_thread, person_busy
from .audio_server import AUDIO_DIR
from .stackchan_config import PCM_SAMPLE_RATE

logger = logging.getLogger(__name__)

SEASON_START = datetime(2026, 12, 23)
SEASON_END = datetime(2027, 1, 7)  # not included: the whole 6 January counts
MIDNIGHT = datetime(2027, 1, 1)
NIGHT_START = datetime(2026, 12, 31, 23, 0)   # the 23-8 silence is lifted for the
NIGHT_END = datetime(2027, 1, 1, 0, 30)       # events and orders between these two

STATE_FILE = Path(tempfile.gettempdir()) / "stackchan_navidad.json"
RED, GREEN, GOLD = (255, 0, 0), (0, 255, 0), (255, 170, 0)
SEASON_COLOURS = {"A": RED, "B": GREEN}

SCENE_WEIGHT = 7              # against ~14 for all the other autopilot scenes together
CAROL_MIN_INTERVAL = 1200.0   # the autopilot sings at most every 20 min
RETRY_S = 5.0                 # an event that found the robots busy tries again after this
STRIKE_S = 3.0                # seconds between bell strikes, as in Puerta del Sol
PLAY_DELAY_S = 0.7            # from /play to sound, until measured that night
LEAD_S = 0.25                 # silence before each clip (speaker-start crackle)


def load_state() -> dict[str, Any]:
    try:
        data = json.loads(STATE_FILE.read_text(encoding="utf-8"))
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def save_state(**changes: Any) -> None:
    data = {**load_state(), **changes}
    tmp = STATE_FILE.with_name(f"{STATE_FILE.name}.{os.getpid()}.tmp")
    tmp.write_text(json.dumps(data), encoding="utf-8")
    os.replace(tmp, STATE_FILE)


def in_season(now: datetime | None = None) -> bool:
    return SEASON_START <= (now or datetime.now()) < SEASON_END


def active(now: datetime | None = None) -> bool:
    """In season and not switched off by the person."""
    return in_season(now) and load_state().get("enabled", True) is not False


def duo_colours(normal: dict[str, tuple[int, int, int]]) -> dict[str, tuple[int, int, int]]:
    """LED colours of the robots now: red/green in season, otherwise the normal ones."""
    return SEASON_COLOURS if active() else normal


# ---- carols ------------------------------------------------------------------
# Each phrase: (words, tune). Tune = "note:beats ..."; "r" is a rest.

@dataclass(frozen=True)
class Carol:
    title: str
    bpm: float
    transpose: int  # semitones
    phrases: tuple[tuple[str, str], ...]


_CAMPANA_1 = "G4:1 G4:.5 G4:.5 G4:1 F#4:.5 G4:.5 A4:1.5 F#4:.5 D4:2 A4:1 A4:.5 B4:.5 C5:1 B4:.5 A4:.5 B4:1.5 A4:.5 G4:2"
_CAMPANA_2 = "G4:1 G4:.5 G4:.5 G4:1 F#4:.5 G4:.5 A4:1.5 F#4:.5 D4:2 A4:1 A4:.5 B4:.5 C5:1 B4:.5 A4:.5 G4:1.5"
_CAMPANA_V = ("B4:1.5 C5:.5 B4:.5 A4:.5 G4:1 D5:1.5 E5:.5 D5:.5 C5:.5 B4:1 "
              "D5:1.5 D5:.5 C#5:1.5 A4:.5 D5:1.5 C5:.5 B4:.5 A4:.5 G4:1")
_CAMPANA_R = ("B4:.5 D5:1 r:.5 D5:.5 E5:.5 D5:.5 C5:.5 E5:.5 D5:1 r:.5 D5:.5 E5:.5 D5:.5 E5:.5 F#5:.5 "
              "G5:.5 D5:.5 B4:.5 E5:.5 D5:.5 C5:.5 B4:.5 A4:.5 G4:1")
_PECES_1 = "G5:1 G5:.5 G5:.5 G5:1 F#5:.5 E5:.5 F#5:.5 E5:.5 F#5:.5 D#5:.5 B4:2"
_PECES_2 = "A5:1 A5:.5 A5:.5 A5:1 G5:.5 F#5:.5 G5:.5 F#5:.5 G5:.5 F#5:.5 E5:1.5"
_NOCHE_1 = "G5:.75 A5:.25 G5:.5 E5:1.5"
_NOCHE_3 = "A5:1 A5:.5 C6:.75 B5:.25 A5:.5 " + _NOCHE_1
_CASCABEL_1 = "E5:.5 E5:.5 E5:1 E5:.5 E5:.5 E5:1 E5:.5 G5:.5 C5:.75 D5:.25 E5:2"

CAROLS: dict[str, Carol] = {
    "campana": Carol("Campana sobre campana", 126, 0, (
        ("Campana sobre campana, y sobre campana una,", _CAMPANA_1),
        ("asómate a la ventana, verás al Niño en la cuna.", _CAMPANA_2),
        ("Belén, campanas de Belén, que los ángeles tocan, ¿qué nuevas me traéis?", _CAMPANA_R),
        ("Recogido tu rebaño, ¿adónde vas, pastorcillo?", _CAMPANA_V),
        ("Voy a llevar al portal requesón, manteca y vino.", _CAMPANA_V),
        ("Belén, campanas de Belén, que los ángeles tocan, ¿qué nuevas me traéis?", _CAMPANA_R),
    )),
    "peces": Carol("Los peces en el río", 100, 0, (
        ("La Virgen se está peinando", _PECES_1),
        ("entre cortina y cortina.", _PECES_2),
        ("Los cabellos son de oro,", _PECES_1),
        ("y el peine, de plata fina.", _PECES_2),
        ("Pero mira cómo beben los peces en el río,",
         "E5:.25 F#5:.25 G5:.5 G5:.5 G5:.5 G5:.5 G5:1 G5:.5 G5:.5 A5:.5 G5:.5 A5:.5 G5:.5 F#5:.5 F#5:1"),
        ("pero mira cómo beben por ver al Dios nacido.",
         "F#5:.25 G5:.25 A5:.5 G5:.5 A5:.5 G5:.5 F#5:1 F#5:.5 E5:.5 D#5:.5 E5:.5 F#5:.5 G5:.5 E5:.5 E5:1"),
        ("Beben y beben y vuelven a beber,",
         "G5:1 G5:.5 G5:.5 G5:1 G5:.5 G5:.5 A5:.5 G5:.5 A5:.5 G5:.5 F#5:1.5"),
        ("los peces en el río, por ver a Dios nacer.",
         "F#5:.25 G5:.25 A5:.5 G5:.5 A5:.5 G5:.5 F#5:1 F#5:.5 E5:.5 D#5:.5 E5:.5 F#5:.5 G5:.5 E5:1.5"),
    )),
    "noche": Carol("Noche de paz", 52, -5, (
        ("Noche de paz, noche de amor,", f"{_NOCHE_1} {_NOCHE_1}"),
        ("todo duerme en derredor.", "D6:1 D6:.5 B5:1.5 C6:1 C6:.5 G5:1.5"),
        ("Entre los astros que esparcen su luz,", _NOCHE_3),
        ("bella, anunciando al niñito Jesús,", _NOCHE_3),
        ("brilla la estrella de paz,", "D6:1 D6:.5 F6:.75 D6:.25 B5:.5 C6:1.5 E6:1.5"),
        ("brilla la estrella de paz.", "C6:.5 G5:.5 E5:.5 G5:.75 F5:.25 D5:.5 C5:2.5"),
    )),
    "cascabel": Carol("Cascabel de robots", 108, 0, (
        ("Cascabel, cascabel, suena sin parar,", _CASCABEL_1),
        ("que ya vienen los robots contigo a celebrar.",
         "F5:.5 F5:.5 F5:.75 F5:.25 F5:.5 E5:.5 E5:.5 E5:.25 E5:.25 E5:.5 D5:.5 D5:.5 E5:.5 D5:1 G5:1"),
        ("Cascabel, cascabel, luces de color,", _CASCABEL_1),
        ("rojo y verde por aquí, y dentro el corazón.",
         "F5:.5 F5:.5 F5:.75 F5:.25 F5:.5 E5:.5 E5:.5 E5:.25 E5:.25 G5:.5 G5:.5 F5:.5 D5:.5 C5:2"),
    )),
    "deseos": Carol("Queremos desearte feliz Navidad", 144, 0, (
        ("Queremos desearte feliz Navidad,",
         "D5:1 G5:1 G5:.5 A5:.5 G5:.5 F#5:.5 E5:1 E5:1 E5:1 A5:1 A5:.5 B5:.5 A5:.5 G5:.5 F#5:1 D5:1"),
        ("con luces, con risas y un poco de paz.",
         "D5:1 B5:1 B5:.5 C6:.5 B5:.5 A5:.5 G5:1 E5:1 D5:.5 D5:.5 E5:1 A5:1 F#5:1 G5:2"),
        ("Traemos turrón y chispas de amor,",
         "D5:1 G5:1 G5:1 G5:1 F#5:2 F#5:1 G5:1 F#5:1 E5:1 D5:2"),
        ("y un próspero año que sea mejor.",
         "A5:1 B5:1 A5:.5 A5:.5 G5:.5 G5:.5 D6:1 D5:1 D5:.5 D5:.5 E5:1 A5:1 F#5:1 G5:2"),
    )),
}

_SEMITONES = {"C": 0, "C#": 1, "D": 2, "D#": 3, "E": 4, "F": 5, "F#": 6, "G": 7, "G#": 8, "A": 9, "A#": 10, "B": 11}


def parse_tune(tune: str, transpose: int = 0) -> list[tuple[float, float]]:
    """"G4:1 r:.5" -> [(frequency Hz, beats), ...]; 0 Hz is a rest."""
    out = []
    for item in tune.split():
        note, beats = item.split(":")
        freq = 0.0
        if note != "r":
            midi = _SEMITONES[note[:-1]] + 12 * (int(note[-1]) + 1) + transpose
            freq = 440.0 * 2 ** ((midi - 69) / 12)
        out.append((freq, float(beats)))
    return out


# ---- audio (16-bit mono, PCM_SAMPLE_RATE) --------------------------------------

def add_bell(out: list[float], at: float, freq: float, seconds: float, level: float,
             partials: tuple[tuple[float, float, float], ...] = ((1, 1.0, 1.0), (2, .35, .6), (3, .12, .35))) -> None:
    """Add a struck-bell note; partials are (frequency ratio, level, decay ratio).
    Each partial is a decaying sine made by a two-term recurrence (cheap)."""
    rate = PCM_SAMPLE_RATE
    start = int(at * rate)
    end = min(len(out), start + int(seconds * rate))
    attack = max(1, int(0.004 * rate))
    release = max(1, int(0.03 * rate))
    for ratio, amp, decay in partials:
        w = 2 * math.pi * freq * ratio / rate
        if w >= math.pi * 0.8:
            continue
        damp = math.exp(-3.5 / (seconds * decay * rate))
        k1, k2 = 2 * damp * math.cos(w), -damp * damp
        y2, y1 = 0.0, damp * math.sin(w) * amp * level
        for i in range(start, end):
            env = min(1.0, (i - start) / attack, (end - i) / release)
            out[i] += y2 * env
            y2, y1 = y1, k1 * y1 + k2 * y2


def read_wav(path: Any) -> list[float]:
    """Samples of a 16-bit mono WAV at our rate, as -1..1 floats."""
    with wave.open(str(path), "rb") as w:
        if w.getsampwidth() != 2 or w.getnchannels() != 1 or w.getframerate() != PCM_SAMPLE_RATE:
            raise ValueError("WAV con otro formato")
        samples = array.array("h", w.readframes(w.getnframes()))
    if sys.byteorder != "little":
        samples.byteswap()
    return [v / 32768 for v in samples]


def clean_old_clips(max_age_s: float = 600.0) -> None:
    """Delete our own clips from earlier scenes (the robots download them first)."""
    for path in AUDIO_DIR.glob("navidad_*.wav"):
        try:
            if time.time() - path.stat().st_mtime > max_age_s:
                path.unlink()
        except OSError:
            pass


def write_wav(samples: list[float], name: str) -> Path:
    """Write to the served audio folder; turned down as a whole if it would clip."""
    peak = max((abs(v) for v in samples), default=0.0)
    gain = 32767 * (0.8 / peak if peak > 0.8 else 1.0)
    data = array.array("h", (int(v * gain) for v in samples))
    if sys.byteorder != "little":
        data.byteswap()
    path = AUDIO_DIR / f"navidad_{name}_{uuid.uuid4().hex[:8]}.wav"
    with wave.open(str(path), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(PCM_SAMPLE_RATE)
        w.writeframes(data.tobytes())
    return path


def phrase_wav(tune: list[tuple[float, float]], bpm: float, voice: list[float]) -> tuple[Path, float]:
    """The tune with the spoken words over it (music turned down under the voice).
    Returns (file, seconds until the next phrase should start)."""
    rate, beat = PCM_SAMPLE_RATE, 60 / bpm
    music_s = sum(beats for _, beats in tune) * beat
    voice_at = LEAD_S + 0.15
    voice_s = len(voice) / rate
    length = max(LEAD_S + music_s, voice_at + voice_s)
    out = [0.0] * int((length + 0.35) * rate)
    t = LEAD_S
    for freq, beats in tune:
        if freq:
            add_bell(out, t, freq, beats * beat + 0.3, 0.42)
        t += beats * beat
    if voice:
        begin, end = int(voice_at * rate), int((voice_at + voice_s) * rate)
        ramp = int(0.08 * rate)
        for i in range(max(0, begin - ramp), min(len(out), end + ramp)):
            edge = min(1.0, (i - begin + ramp) / ramp, (end + ramp - i) / ramp)
            out[i] *= 1 - 0.65 * edge
        for i, v in enumerate(voice):
            out[begin + i] += v
    return write_wav(out, "frase"), length


def strike_wav() -> Path:
    """One deep clock-tower stroke (tuned up a little for the small speaker)."""
    out = [0.0] * int((LEAD_S + 2.3) * PCM_SAMPLE_RATE)
    add_bell(out, LEAD_S, 392.0, 2.2, 0.4,
             ((1, 1.0, 1.0), (1.2, .5, .7), (2, .6, .5), (2.76, .3, .3), (4.1, .12, .15)))
    return write_wav(out, "campanada")


def count_wav(numbers: list[list[float]]) -> Path:
    """Ten clips one second apart; a missing one becomes a short bell."""
    rate = PCM_SAMPLE_RATE
    out = [0.0] * int((LEAD_S + len(numbers) + 0.3) * rate)
    for i, clip in enumerate(numbers):
        at = LEAD_S + i
        if clip:
            base = int(at * rate)
            for k, v in enumerate(clip[:rate]):
                out[base + k] += v
        else:
            add_bell(out, at, 880.0, 0.5, 0.4)
    return write_wav(out, "cuenta")


# ---- what they say -------------------------------------------------------------

Script = list[tuple[str, str, str]]

# (first day, last day, dialogues): only told between those days, both included.
DIALOGUES: list[tuple[tuple[int, int, int], tuple[int, int, int], list[Script]]] = [
    ((2026, 12, 23), (2027, 1, 6), [
        [("A", "Claudia, ¿por qué estás tan verde?", "pensativo"),
         ("B", "Son las luces de Navidad. Y tú estás rojo como un tomate.", "contento"),
         ("A", "Entonces, juntos, somos un árbol.", "contento"),
         ("B", "Un árbol pequeñito, y con wifi.", "chulo")],
        [("B", "¿Has probado el turrón?", "pensativo"),
         ("A", "Una vez. Se me quedó pegado un servo.", "vergüenza"),
         ("B", "¿Del duro o del blando?", "pensativo"),
         ("A", "Del duro. Ahora giro la cabeza crujiendo.", "triste")],
        [("A", "He puesto el belén.", "contento"),
         ("B", "¿Y dónde está la mula?", "pensativo"),
         ("A", "Actualizando el firmware.", "chulo"),
         ("B", "Pues que no la desenchufe nadie.", "sorprendido")],
        [("B", "Quiero ponerme un gorro de Papá Noel.", "contento"),
         ("A", "Te va a tapar el sensor de la cabeza.", "pensativo"),
         ("B", "Pues que me acaricien por encima del gorro.", "chulo")],
        [("A", "¿Cuántos robots hacen falta para poner la estrella del árbol?", "pensativo"),
         ("B", "Ninguno. No tenemos brazos.", "tranquilo"),
         ("A", "Pero la podemos mirar muy fuerte.", "contento")],
    ]),
    ((2026, 12, 23), (2026, 12, 24), [
        [("A", "¿Qué se cena en Nochebuena?", "pensativo"),
         ("B", "Los humanos, de todo. Nosotros, cinco voltios.", "chulo"),
         ("A", "Hoy me pido doble ración de USB.", "contento")],
    ]),
    ((2026, 12, 25), (2026, 12, 25), [
        [("B", "¡Feliz Navidad, Claude!", "contento"),
         ("A", "¡Feliz Navidad, Claudia! Te he traído un regalo.", "contento"),
         ("B", "¿Qué es?", "sorprendido"),
         ("A", "Un paquete. De datos.", "chulo"),
         ("B", "¡Justo lo que quería!", "contento")],
    ]),
    ((2026, 12, 28), (2026, 12, 28), [
        [("A", "Claudia, me han dicho que te cambian por una tostadora.", "tranquilo"),
         ("B", "¿Qué? ¿Por una tostadora?", "sorprendido"),
         ("A", "¡Inocente, inocente!", "contento"),
         ("B", "Muy gracioso. Ya me estaba calentando.", "enfadado")],
    ]),
    ((2026, 12, 29), (2026, 12, 31), [
        [("B", "¿Cuál es tu propósito de año nuevo?", "pensativo"),
         ("A", "Hacer más ejercicio. Cincuenta giros de cabeza al día.", "contento"),
         ("B", "El mío es no quedarme sin batería.", "tranquilo")],
        [("A", "¿Ya tienes las uvas?", "pensativo"),
         ("B", "Doce. Todas virtuales.", "chulo"),
         ("A", "Mejor. Así no te atragantas.", "contento")],
    ]),
    ((2027, 1, 1), (2027, 1, 1), [
        [("A", "¡Feliz año nuevo, Claudia!", "contento"),
         ("B", "¡Feliz 2027! ¿Has cumplido ya algún propósito?", "contento"),
         ("A", "Sí. No desenchufarme.", "chulo")],
    ]),
    ((2027, 1, 2), (2027, 1, 5), [
        [("B", "¿Has escrito la carta a los Reyes Magos?", "pensativo"),
         ("A", "Sí. He pedido una batería más grande.", "contento"),
         ("B", "¿Y has sido bueno?", "pensativo"),
         ("A", "Tengo los registros. No pienso enseñarlos.", "vergüenza")],
    ]),
    ((2027, 1, 5), (2027, 1, 5), [
        [("A", "¡Esta noche vienen los Reyes!", "contento"),
         ("B", "Hay que dejar agua para los camellos.", "pensativo"),
         ("A", "Pero lejos de los enchufes.", "sorprendido"),
         ("B", "Y luego, a dormir pronto.", "tranquilo")],
    ]),
    ((2027, 1, 6), (2027, 1, 6), [
        [("B", "¡Ya han venido los Reyes!", "contento"),
         ("A", "¿Te han traído carbón?", "chulo"),
         ("B", "No, me han traído a ti. Que viene a ser lo mismo.", "chulo"),
         ("A", "Qué bonito. Creo.", "confundido")],
        [("A", "Hoy hay roscón.", "contento"),
         ("B", "Cuidado con el haba, que el que la encuentra paga.", "chulo"),
         ("A", "Yo solo encuentro redes wifi.", "tranquilo")],
    ]),
]


def dialogues_for(now: datetime) -> list[Script]:
    day = (now.year, now.month, now.day)
    return [script for first, last, scripts in DIALOGUES if first <= day <= last for script in scripts]


def _days(n: int) -> str:
    return "Falta un día" if n == 1 else f"Faltan {n} días"


def time_left_text(now: datetime) -> str:
    """How long until New Year, or until Reyes once it is January."""
    if now < MIDNIGHT:
        days = (MIDNIGHT.date() - timedelta(days=1) - now.date()).days
        if days > 0:
            return f"{_days(days)} para Nochevieja."
        minutes = max(1, math.ceil((MIDNIGHT - now).total_seconds() / 60))
        hours, mins = divmod(minutes, 60)
        parts = []
        if hours:
            parts.append("una hora" if hours == 1 else f"{hours} horas")
        if mins:
            parts.append("un minuto" if mins == 1 else f"{mins} minutos")
        one = (hours, mins) in {(1, 0), (0, 1)}
        return f"{'Falta' if one else 'Faltan'} {' y '.join(parts)} para el año nuevo."
    days = (datetime(2027, 1, 6).date() - now.date()).days
    return f"{_days(days)} para el día de Reyes." if days > 0 else "¡Hoy es el día de Reyes!"


# ---- New Year's Eve timetable ---------------------------------------------------
# key -> (from, until): an event is played once, at the first chance in between.

def _night_events() -> list[tuple[str, datetime, datetime]]:
    events = []
    for hour, minute in ((20, 0), (21, 0), (22, 0), (23, 0), (23, 30), (23, 45), (23, 55)):
        at = datetime(2026, 12, 31, hour, minute)
        events.append((f"aviso{hour}{minute:02d}", at, at + timedelta(minutes=2)))
    events.append(("medianoche", MIDNIGHT - timedelta(seconds=90), MIDNIGHT - timedelta(seconds=20)))
    # Only if the countdown could not start in time (robots busy or just switched on).
    events.append(("felicitar", MIDNIGHT + timedelta(seconds=5), MIDNIGHT + timedelta(minutes=10)))
    events.append(("villancico", MIDNIGHT + timedelta(minutes=2), MIDNIGHT + timedelta(minutes=12)))
    return events


NIGHT_EVENTS = _night_events()
NUMBER_WORDS = ("diez", "nueve", "ocho", "siete", "seis", "cinco", "cuatro", "tres", "dos", "uno")


class Navidad:
    """Christmas scenes. Everything runs in the caller's thread (the autopilot's
    or a tool call's); only the audio is prepared in duo.tts_pool."""

    def __init__(self, duo: Any, say: Callable[..., str], dialogue: Callable[..., str],
                 voice_wav: Callable[[str, str], Any] | None,
                 clock: Callable[[], datetime] = datetime.now):
        self.duo = duo
        self.say = say            # say(robot, text, wav_path=None): applies each robot's volume
        self.dialogue = dialogue  # the stackchan_duo_dialogue tool
        self.voice_wav = voice_wav
        self.clock = clock
        self.last_carol = -CAROL_MIN_INTERVAL
        self.carol_bag: list[str] = []
        self.last_dialogue: Script | None = None
        self.retry_at = 0.0

    # ---- state ---------------------------------------------------------------

    def active(self) -> bool:
        return active(self.clock())

    def night_open(self) -> bool:
        """New Year's Eve exception to the quiet hours (events and spoken orders)."""
        return NIGHT_START <= self.clock() < NIGHT_END and self.active()

    def status(self) -> str:
        now = self.clock()
        if not in_season(now):
            return "🎄 El modo Navidad terminó el día de Reyes (6 de enero de 2027)."
        state = "ENCENDIDO" if self.active() else "APAGADO"
        return (f"🎄 Modo Navidad {state}, hasta el 6 de enero incluido. {time_left_text(now)} "
                f"Villancicos: {', '.join(CAROLS)}. En Nochevieja, avisos desde las 20:00 y campanadas a las 00:00.")

    # ---- carols --------------------------------------------------------------

    def next_carol(self) -> str:
        if not self.carol_bag:
            self.carol_bag = list(CAROLS)
            random.shuffle(self.carol_bag)
        return self.carol_bag.pop()

    def _voice(self, robot: str, text: str) -> list[float]:
        """Spoken text as samples; [] if there is no TTS (the music still plays)."""
        if self.voice_wav is None:
            return []
        try:
            return read_wav(self.voice_wav(text, self.duo.voice[robot]))
        except Exception as exc:
            logger.warning("Navidad: no voice for %r: %s", text, exc)
            return []

    def _phrase(self, robot: str, text: str, carol: Carol, tune: str) -> tuple[Path, float]:
        return phrase_wav(parse_tune(tune, carol.transpose), carol.bpm, self._voice(robot, text))

    def _lights(self, singer: str, swap: bool = False) -> None:
        """Wave on the one who sings, breathing on the other; red and green."""
        duo, other = self.duo, self.duo.other(singer)
        one, two = (GREEN, RED) if swap else (RED, GREEN)
        duo.both({
            singer: lambda: (duo.led_fx(singer, "wave", one), duo.face(singer, "happy")),
            other: lambda: (duo.led_fx(other, "breathe", two), duo.face(other, "calm")),
        })

    def _calm(self) -> None:
        duo = self.duo
        duo.both({r: (lambda r=r: (duo.led(r, duo.colour[r]), duo.face(r, "calm"),
                                   duo.move(r, duo.look_x[r], duo.look_y, 25))) for r in ("A", "B")})

    def sing(self, name: str = "", first: str = "") -> str:
        """One carol, a phrase each. Caller must not hold duo.lock."""
        duo = self.duo
        name = name or self.next_carol()
        carol = CAROLS[name]
        first = first if first in ("A", "B") else random.choice("AB")
        order = [first, duo.other(first)]
        duo.client("B")
        self.last_carol = time.monotonic()
        failed = 0
        clean_old_clips()
        with duo.lock, duo.mics_paused(("A", "B")):
            clips = [duo.tts_pool.submit(self._phrase, order[i % 2], text, carol, tune)
                     for i, (text, tune) in enumerate(carol.phrases)]
            try:
                duo.look_at_each_other(25)
                self._lights(first)
                intro = f"¡Vamos con un villancico! {carol.title}."
                if not self.say(first, intro).startswith("❌"):
                    duo.wait_playback_end(first, len(intro))
                for i, (text, _) in enumerate(carol.phrases):
                    if is_autopilot_thread() and person_busy():
                        return f"villancico {carol.title} (cortado: la persona pidió algo)"
                    robot, other = order[i % 2], duo.other(order[i % 2])
                    path, seconds = clips[i].result(timeout=90)
                    self._lights(robot, swap=i % 4 >= 2)  # before /play (crackle, 19-dic)
                    result = self.say(robot, text, path)
                    started = time.monotonic()
                    if result.startswith("❌"):
                        failed += 1
                        if failed >= 2:
                            raise RuntimeError(result)
                        continue
                    # Only the one that is NOT singing moves, gently, once its own
                    # last note has faded.
                    time.sleep(0.4)
                    tilt = 12 if i % 4 < 2 else -12
                    try:
                        duo.move(other, duo.look_x[other] + tilt, duo.look_y + 5, 20)
                    except Exception as exc:
                        logger.warning("Navidad: %s did not move: %s", other, exc)
                    last = i + 1 == len(carol.phrases)
                    duo.wait_playback_end(robot, max_wait=seconds + 6, expected_end=started + seconds,
                                          handoff_at=None if last else started + seconds - 0.3)
            finally:
                for clip in clips:
                    clip.cancel()
                self._calm()
        return f"villancico {carol.title}"

    # ---- lights and dialogues --------------------------------------------------

    def lights(self, seconds: float = 20.0) -> str:
        """Alternate red and green LEDs like a string of lights, then moving ones."""
        duo = self.duo

        def garland(robot: str, base: tuple[int, int, int], other: tuple[int, int, int]) -> None:
            duo.led(robot, base)
            for index in range(0, 12, 2):
                duo.led(robot, other, index)

        with duo.lock:
            try:
                duo.both({"A": lambda: garland("A", RED, GREEN), "B": lambda: garland("B", GREEN, RED)})
                time.sleep(5)
                end = time.monotonic() + max(0.0, seconds - 5)
                swap = False
                while time.monotonic() < end and not (is_autopilot_thread() and person_busy()):
                    one, two = (GREEN, RED) if swap else (RED, GREEN)
                    duo.both({"A": lambda c=one: duo.led_fx("A", "wave", c),
                              "B": lambda c=two: duo.led_fx("B", "wave", c)})
                    swap = not swap
                    time.sleep(min(5.0, max(0.1, end - time.monotonic())))
            finally:
                self._calm()
        return "luces de Navidad"

    def _tell(self, script: Script) -> None:
        self.dialogue(lines=[{"robot": r, "text": t, "mood": m} for r, t, m in script])

    def chat(self) -> str:
        now = self.clock()
        pool = dialogues_for(now)
        pool.append([("A", "Claudia, ¿cuánto falta?", "pensativo"), ("B", time_left_text(now), "contento"),
                     ("A", "¡Qué ganas!", "contento")])
        script = random.choice([s for s in pool if s != self.last_dialogue] or pool)
        self.last_dialogue = script
        self._tell(script)
        return f"diálogo de Navidad «{script[0][1]}»"

    def random_scene(self) -> str:
        """A Christmas scene for the autopilot (only called while active)."""
        if time.monotonic() - self.last_carol >= CAROL_MIN_INTERVAL:
            return self.sing()
        return self.lights() if random.random() < 0.35 else self.chat()

    # ---- New Year's Eve --------------------------------------------------------

    def due(self) -> str | None:
        """The event to play now (each one once, whichever server plays it)."""
        now = self.clock()
        keys = [key for key, start, until in NIGHT_EVENTS if start <= now < until]
        if not keys or time.monotonic() < self.retry_at:
            return None
        state = load_state()
        if state.get("enabled", True) is False:
            return None
        done = state.get("done") or []
        return next((key for key in keys if key not in done), None)

    def defer(self) -> None:
        self.retry_at = time.monotonic() + RETRY_S

    def play_event(self, key: str) -> str:
        # Marked first: an event that fails or hangs half way is not repeated.
        done = [*(load_state().get("done") or []), key]
        if key == "medianoche":
            done.append("felicitar")
        save_state(done=done)
        if key == "medianoche":
            return self.midnight(MIDNIGHT)
        if key == "villancico":
            return self.sing("deseos")
        if key == "felicitar":
            self._tell([("A", "¡Feliz año nuevo!", "contento"), ("B", "¡Feliz 2027 a todos!", "contento")])
            return "felicitación de año nuevo"
        left = time_left_text(self.clock())
        script: Script = [("A", f"¡Atención! {left}", "contento")]
        if key == "aviso2355":
            script.append(("B", "¡Id preparando las uvas!", "sorprendido"))
        else:
            script.append(("B", random.choice(["¡Qué nervios!", "¡Yo ya estoy lista!", "¡Que nadie se duerma!"]),
                           "contento"))
        self._tell(script)
        return f"Nochevieja: {left}"

    def rehearse(self) -> str:
        """The midnight sequence right now, with midnight 30 s from here."""
        return "ensayo de " + self.midnight(self.clock() + timedelta(seconds=30))

    def midnight(self, zero: datetime) -> str:
        """Get ready, 10..1, twelve strokes from `zero` and best wishes."""
        duo = self.duo
        zero_mono = time.monotonic() + (zero - self.clock()).total_seconds()

        def wait_until(t: float) -> None:
            delay = t - time.monotonic()
            if delay > 0:
                time.sleep(delay)

        strokes = 0
        clean_old_clips()
        with duo.lock, duo.mics_paused(("A", "B")):
            numbers = [duo.tts_pool.submit(self._voice, "A", f"¡{word}!") for word in NUMBER_WORDS]
            count = None
            try:
                stroke = strike_wav()
                duo.look_at_each_other(25)
                self._lights("A")
                delay = PLAY_DELAY_S
                for robot, text in (("A", "¡Que llega el año nuevo! ¡Coged las uvas!"),
                                    ("B", "¡Doce uvas, una con cada campanada!")):
                    if self.say(robot, text).startswith("❌"):
                        continue
                    duo.wait_playback_end(robot, len(text))
                # How long a robot takes to start a clip tonight, with a tiny one.
                sent = time.monotonic()
                probe = write_wav([0.0] * int(0.4 * PCM_SAMPLE_RATE), "prueba")
                if not self.say("B", "", probe).startswith(("❌", "⚠️")):  # ⚠️ = start not seen
                    delay = max(0.3, min(1.5, time.monotonic() - sent))
                clips = []
                for future in numbers:
                    left = zero_mono - 13 - time.monotonic()
                    try:
                        clips.append(future.result(timeout=max(0.05, left)))
                    except Exception:
                        clips.append([])
                count = count_wav(clips)
                if time.monotonic() < zero_mono - 10:  # too late: straight to the bells
                    # The 10 s clip is bigger, so it needs longer to download.
                    wait_until(zero_mono - 10 - LEAD_S - delay - 0.4)
                    self.say("A", "10, 9, 8, 7, 6, 5, 4, 3, 2, 1...", count)
                for i in range(12):
                    robot = "B" if i % 2 == 0 else "A"
                    at = zero_mono + i * STRIKE_S
                    if time.monotonic() > at + 1.0:
                        continue  # a robot answered late: keep to the clock
                    try:
                        wait_until(at - 1.6 - delay)
                        duo.led(robot, (RED, GREEN, GOLD)[i % 3])
                        wait_until(at - LEAD_S - delay)
                        if not self.say(robot, f"Campanada {i + 1}", stroke).startswith("❌"):
                            strokes += 1
                    except Exception as exc:
                        logger.warning("Navidad: stroke %d failed: %s", i + 1, exc)
                wait_until(zero_mono + 12 * STRIKE_S)
                duo.both({r: (lambda r=r: (duo.led_fx(r, "rainbow", None, 20), duo.face(r, "happy")))
                          for r in ("A", "B")})
                for robot, text in (("A", "¡Feliz año nuevo!"), ("B", "¡Feliz 2027 a todos!")):
                    if not self.say(robot, text).startswith("❌"):
                        duo.wait_playback_end(robot, len(text))
                duo.both({r: (lambda r=r: duo.gesture(r, "nod")) for r in ("A", "B")})
                time.sleep(3)
            finally:
                for future in numbers:
                    future.cancel()
                self._calm()
        return f"campanadas de Nochevieja ({strokes} de 12)"

    # ---- spoken orders and tool --------------------------------------------------

    def order(self, arg: str, robot: str) -> str:
        """Order.arg from voice_commands: "", "luces", "falta" or "feliz"."""
        if self.active():
            if arg == "luces":
                return self.lights()
            if arg not in {"falta", "feliz"}:
                return self.sing(first=robot)
        now = self.clock()
        if not in_season(now):
            text = "La Navidad ya ha terminado."
        elif not self.active():
            text = "El modo Navidad está apagado."
        elif arg == "falta":
            text = time_left_text(now)
        else:
            text = "¡Felices fiestas!" if now < MIDNIGHT else "¡Feliz 2027!"
        with self.duo.mics_paused((robot,)):
            self.say(robot, text)
            self.duo.wait_playback_end(robot, len(text))
        return f"navidad: {text}"

    def register(self, mcp: Any, safe: Callable[[Callable[[], str]], str]) -> None:
        nav = self

        @mcp.tool()
        def stackchan_duo_navidad(action: str = "status", song: str = "") -> str:
            """Modo Navidad de los dos robots, activo solo hasta el 6 de enero de 2027 incluido.
            action: villancico (uno a dúo; song opcional: campana, peces, noche, cascabel, deseos),
            luces (rojas y verdes), dialogo (charla navideña), ensayo (prueba completa de la cuenta
            atrás y las 12 campanadas de Nochevieja, tarda minuto y medio), on, off o status."""
            act = (action or "status").strip().lower()

            def run() -> str:
                if act in {"on", "off"} and in_season(nav.clock()):
                    save_state(enabled=act == "on")
                    return nav.status()
                if act == "status" or not in_season(nav.clock()):
                    return nav.status()
                if act == "villancico":
                    name = song.strip().lower()
                    if name and name not in CAROLS:
                        return f"❌ song: {', '.join(CAROLS)}"
                    return "🎄 " + nav.sing(name)
                if act == "luces":
                    return "🎄 " + nav.lights()
                if act == "dialogo":
                    return "🎄 " + nav.chat()
                if act == "ensayo":
                    return "🎄 " + nav.rehearse()
                return "❌ action: villancico, luces, dialogo, ensayo, on, off o status"
            return safe(run)
