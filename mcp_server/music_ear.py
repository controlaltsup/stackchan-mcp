"""The robots dance when they hear music in the room (person asked 23-dic).

The firmware already records any sound that lasts (up to 8 s) and the autopilot
thread fetches those recordings to look for spoken orders. Here each one also
goes through YAMNet, a small sound classifier that runs on this PC: no audio
leaves the house and nothing is saved. Whisper still hears it, so "Claudio,
silencio" works with music on; an order always wins over a dance.

Music that is too quiet to start a recording: every few seconds one robot is
asked for the last 5 s it heard (GET /audio/ambient, firmware from 23-dic). It
only answers with audio if there was sound nearly all the time.

One recording that is clearly music is enough, or two likely ones close
together. While the music goes on they dance a few times and then rest. They
do not dance to a robot's own radio or SD music: the extra Wi-Fi traffic would
make it stutter.

Settings in .env:
  STACKCHAN_MUSIC="1"             0 = off (stackchan_duo_music also switches it)
  STACKCHAN_MUSIC_DANCES="3"      dances in a row before a rest
  STACKCHAN_MUSIC_REST_MIN="10"   minutes of that rest
  STACKCHAN_MUSIC_MIN_SCORE="0.35"  how sure it must be (0-1)
"""

from __future__ import annotations

import io
import json
import logging
import os
import time
import wave
from collections.abc import Callable
from pathlib import Path
from typing import Any

from .stackchan_config import env_float
from .voice_commands import voice_log

logger = logging.getLogger(__name__)

MODEL_FILE = Path(__file__).resolve().parent / "models" / "yamnet.onnx"
STATE_FILE = Path.home() / ".stackchan" / "musica.json"
RATE = 16000
WINDOW = 15600            # samples YAMNet hears at a time (0.975 s)
SPEECH, MUSIC = 0, 132    # YAMNet classes
MIN_SECONDS = 4.0         # shorter recordings are voices, knocks or ringtones
SURE_SCORE = 0.55         # one recording like this is enough (real songs at home: 0.50-0.80; noises: 0.50 at most, church bells more)
PAIR_S = 120.0            # two likely recordings must be this close together
SONG_GAP_S = 120.0        # no music for this long: the next one starts afresh
ASK_S = 4.0               # between questions about quiet music, A and B in turns
ASK_AGAIN_S = 15.0        # after sound that was not music (TV, people)
AMBIENT_S = 6.0           # the robots' own voices must be older than what is asked for (5 s)
NO_ANSWER_S = 60.0        # a robot that does not answer
FAILED_REST_S = 60.0      # after a dance that broke off (weak Wi-Fi)
OLD_FIRMWARE_S = 600.0    # a robot without /audio/ambient
SLOW_S = 1.5              # an answer that takes longer means weak Wi-Fi: leave that robot alone
HINT_SCORE = 0.1          # worth a second listen without the background hiss
TARGET_RMS = 0.1          # quiet recordings are turned up before listening
MAX_GAIN = 100.0


class MusicDetector:
    """How much a robot's recording sounds like music, 0-1."""

    def __init__(self, model: Path = MODEL_FILE):
        # Built in the main thread at server start: on Windows, loading these
        # libraries from a background thread hung the server (13-dic).
        import numpy as np
        import onnxruntime  # comes with faster-whisper
        self.np: Any = np
        options = onnxruntime.SessionOptions()
        options.intra_op_num_threads = 1
        options.inter_op_num_threads = 1
        self.session = onnxruntime.InferenceSession(str(model), options, providers=["CPUExecutionProvider"])
        self.input = self.session.get_inputs()[0].name
        self.detail = ""  # what the last recording sounded like, for voz.log

    def score(self, data: bytes) -> float | None:
        """None if the recording is too short to tell or is not 16 kHz mono."""
        np = self.np
        with wave.open(io.BytesIO(data)) as w:
            if (w.getframerate(), w.getnchannels(), w.getsampwidth()) != (RATE, 1, 2):
                return None
            samples = np.frombuffer(w.readframes(w.getnframes()), dtype="<i2").astype(np.float32) / 32768
        if len(samples) < MIN_SECONDS * RATE:
            return None
        samples = samples - samples.mean()
        rms = float(np.sqrt(np.mean(samples ** 2)))
        if rms <= 0:
            return 0.0
        samples = samples * min(TARGET_RMS / rms, MAX_GAIN)
        music, speech = self._classify(samples)
        if music >= HINT_SCORE:
            # Perhaps music under the hiss of a quiet recording: listen again without the hiss.
            clean_music, clean_speech = self._classify(self._without_hiss(samples))
            music, speech = max(music, clean_music), max(speech, clean_speech)
        self.detail = f"música {music:.0%}, voz {speech:.0%}"
        # People talking over background music: they are not to be interrupted.
        return 0.0 if speech > music else music

    def _classify(self, samples: Any) -> tuple[float, float]:
        """(music, speech), 0-1. Music comes and goes in a song: its best quarter counts."""
        np = self.np
        samples = np.clip(samples, -1, 1).astype(np.float32)
        out = np.stack([self.session.run(None, {self.input: samples[i:i + WINDOW]})[0][0]
                        for i in range(0, len(samples) - WINDOW + 1, WINDOW)])
        return float(np.percentile(out[:, MUSIC], 75)), float(np.median(out[:, SPEECH]))

    def _without_hiss(self, samples: Any) -> Any:
        """Spectral subtraction: takes away the noise that is there all the time."""
        np = self.np
        size, hop = 512, 128
        window = np.hanning(size + 1)[:-1]
        padded = np.pad(samples, size)
        starts = range(0, len(padded) - size, hop)
        spectra = np.fft.rfft(np.stack([padded[i:i + size] * window for i in starts]))
        level = np.maximum(np.abs(spectra), 1e-9)
        noise = np.percentile(level, 15, axis=0) * 1.6
        frames = np.fft.irfft(spectra * np.maximum(1 - noise / level, 0.1)) * window
        out = np.zeros(len(padded))
        for i, frame in zip(starts, frames, strict=True):
            out[i:i + size] += frame
        return out[size:size + len(samples)] / 1.5  # the windows add up to 1.5


class MusicEar:
    """Decides when to dance. Used by the autopilot thread and stackchan_duo_music."""

    def __init__(self, duo: Any, names: dict[str, str], detector: Callable[[], Any] = MusicDetector,
                 state_file: Path = STATE_FILE):
        self.duo = duo
        self.names = names
        self.state_file = state_file
        self.dances = max(1, int(env_float("STACKCHAN_MUSIC_DANCES", 3)))
        self.rest_s = max(0.0, env_float("STACKCHAN_MUSIC_REST_MIN", 10.0)) * 60
        self.min_score = min(0.95, max(0.2, env_float("STACKCHAN_MUSIC_MIN_SCORE", 0.35)))
        self.last_music = 0.0   # monotonic time of the last recording with music (0 = none)
        self.danced = 0         # dances in a row to the music that is on
        self.rest_until = 0.0
        self.next_ask = 0.0
        self.ask_robot = "A"
        self.no_ask_until = {"A": 0.0, "B": 0.0}
        self.last_heard = "nada todavía"
        self.problem = ""
        self.detector: Any = None
        try:
            self.detector = detector()
        except Exception as exc:  # no model, no onnxruntime...: everything else still works
            self.problem = f"no puedo distinguir la música: {exc}"
            logger.warning("Music ear: %s", exc)

    # ---- switch, shared by both servers --------------------------------------

    def enabled(self) -> bool:
        default = os.environ.get("STACKCHAN_MUSIC", "1").strip().lower() not in {"0", "false", "no"}
        try:
            return bool(json.loads(self.state_file.read_text(encoding="utf-8"))["enabled"])
        except (OSError, ValueError, KeyError, TypeError):
            return default

    def set_enabled(self, on: bool) -> None:
        self.state_file.parent.mkdir(parents=True, exist_ok=True)
        tmp = self.state_file.with_suffix(f".{os.getpid()}.tmp")
        tmp.write_text(json.dumps({"enabled": bool(on)}), encoding="utf-8")
        os.replace(tmp, self.state_file)

    def describe(self) -> str:
        lines = [f"🎵 Bailar al oír música: {'ENCENDIDO' if self.enabled() else 'APAGADO'}. "
                 f"Hasta {self.dances} bailes seguidos y {self.rest_s / 60:.0f} min de descanso.",
                 f"Última grabación analizada en este servidor: {self.last_heard}."]
        rest = self.rest_until - time.monotonic()
        if rest > 0:
            lines.append(f"Descansando {rest / 60:.0f} min más.")
        if self.problem:
            lines.append(f"⚠️ {self.problem}")
        return "\n".join(lines)

    # ---- called by the autopilot thread --------------------------------------

    def listen(self, robot: str, source: str, data: bytes) -> float:
        """Score of a fresh recording (0 = not music, or nobody asked)."""
        if self.detector is None or source == "touch" or not self.enabled():
            return 0.0
        try:
            score = self.detector.score(data)
        except Exception as exc:
            self.problem = f"no pude analizar una grabación: {exc}"
            logger.warning("Music ear: %s", exc)
            return 0.0
        if score is None:
            return 0.0
        self.problem = ""
        self.last_heard = f"{time.strftime('%H:%M')} {self.names[robot]}, música {score:.0%}"
        voice_log(f"{robot}: suena a {getattr(self.detector, 'detail', '')}" + (" (música floja)" if source == "ambient" else ""))
        return score

    def wait(self, seconds: float) -> None:
        self.next_ask = time.monotonic() + seconds

    def ask(self, quiet_since: float, offline_until: dict[str, float]) -> tuple[str, float]:
        """(robot, score) of the last seconds one robot heard; 0 = no music, or not now."""
        now = time.monotonic()
        robot = self.ask_robot
        if (now < self.next_ask or now < self.rest_until or now - quiet_since < AMBIENT_S
                or self.detector is None or not self.enabled()):
            return robot, 0.0
        self.wait(ASK_S)
        self.ask_robot = "B" if robot == "A" else "A"
        if now < max(self.no_ask_until[robot], offline_until[robot]):
            return robot, 0.0
        try:
            client = self.duo.client(robot)
            resp = client.request("get", f"{client.base_url}/audio/ambient",
                                  timeout=min(3.0, self.duo.config.http_probe_timeout))
        except Exception:
            self.no_ask_until[robot] = now + NO_ANSWER_S
            return robot, 0.0
        if time.monotonic() - now > SLOW_S:
            self.no_ask_until[robot] = now + NO_ANSWER_S
        if resp.status_code == 404:
            self.no_ask_until[robot] = now + OLD_FIRMWARE_S
        if resp.status_code != 200:
            return robot, 0.0
        score = self.listen(robot, "ambient", resp.content)
        if not self.is_music(score):
            self.wait(ASK_AGAIN_S)
        return robot, score

    def is_music(self, score: float) -> bool:
        return score >= self.min_score

    def wants_dance(self, score: float) -> bool:
        """Call once per recording. True = this music deserves a dance now."""
        if not self.is_music(score):
            return False
        now = time.monotonic()
        gap = now - self.last_music if self.last_music else float("inf")
        self.last_music = now
        if gap > SONG_GAP_S:
            self.danced = 0
        if now < self.rest_until:
            return False
        return score >= SURE_SCORE or self.danced > 0 or gap <= PAIR_S

    def own_music(self) -> bool:
        """Is a robot itself playing music from its SD card? The radio is seen by
        Autopilot.robots_busy. Raises if neither robot answers."""
        silent = 0
        for robot in ("A", "B"):
            client = self.duo.client(robot)
            try:
                resp = client.request("get", f"{client.base_url}/sd/status",
                                      timeout=min(3.0, self.duo.config.http_probe_timeout))
            except Exception:
                silent += 1
                if silent == 2:
                    raise
                continue
            if resp.status_code == 200 and resp.json().get("playing"):
                return True
        return False

    def dance_done(self, stopped: bool, failed: bool = False) -> None:
        """After each dance; `stopped` = the person stopped it, `failed` = a robot did not answer."""
        now = time.monotonic()
        if failed:
            self.rest_until = now + FAILED_REST_S
            return
        self.last_music = now  # the dance itself is not a silence
        self.danced += 1
        if stopped or self.danced >= self.dances:
            self.danced = 0
            self.rest_until = now + self.rest_s


def register_music(mcp: Any, ear: MusicEar, safe: Callable[[Callable[[], Any]], Any]) -> None:
    @mcp.tool()
    def stackchan_duo_music(action: str = "status") -> str:
        """Bailar al oír música: si los micros de los robots oyen música en la habitación,
        los dos bailan solos (varios bailes seguidos y luego descansan). No bailan de 23 a 8,
        ni en silencio, ni con la radio o la SD de los propios robots.
        action: status (encendido o no y qué oyeron por última vez), on u off."""
        act = (action or "status").strip().lower()

        def run() -> str:
            if act in {"on", "off"}:
                ear.set_enabled(act == "on")
            elif act != "status":
                return "❌ action: status, on u off"
            return ear.describe()
        return safe(run)
