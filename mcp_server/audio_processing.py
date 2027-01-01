import asyncio
import logging
import os
import shutil
import struct
import subprocess
import sys
import threading
import time
import uuid
import wave
from pathlib import Path

import requests

from .audio_server import AUDIO_DIR, TEMP_AUDIO_DIR
from .elevenlabs_tts import TtsSynthesisError, collect_pcm, synthesize_pcm
from .stackchan_config import (
    EDGE_VOICES,
    PCM_CHANNELS,
    PCM_CONTENT_TYPE,
    PCM_SAMPLE_RATE,
    PCM_SAMPLE_WIDTH,
    StackchanConfig,
)
from .whisper_gpu import WhisperGpu
from .whisper_gpu_worker import load_wav_16k_mono

logger = logging.getLogger(__name__)


def new_tts_stem() -> str:
    return f"tts_{int(time.time() * 1000)}_{uuid.uuid4().hex}"


def raise_for_fish_status(resp: requests.Response) -> None:
    try:
        resp.raise_for_status()
        return
    except requests.HTTPError as exc:
        try:
            detail = resp.text.strip()
        except Exception:
            detail = ""
        if len(detail) > 500:
            detail = detail[:500] + "…"
        message = str(exc)
        if detail:
            message = f"{message}; Fish response: {detail}"
        raise requests.HTTPError(message, response=resp) from exc


def validate_playback_wav(wav_path: Path) -> None:
    try:
        with wave.open(str(wav_path), "rb") as wav:
            channels = wav.getnchannels()
            sample_rate = wav.getframerate()
            sample_width = wav.getsampwidth()
            compression = wav.getcomptype()
            frame_count = wav.getnframes()

            if (
                compression != "NONE"
                or channels != 1
                or sample_rate != PCM_SAMPLE_RATE
                or sample_width != PCM_SAMPLE_WIDTH
            ):
                raise ValueError(
                    "unsupported WAV format: "
                    f"compression={compression} channels={channels} "
                    f"rate={sample_rate} width={sample_width}"
                )
            if frame_count <= 0:
                raise ValueError("WAV has no audio frames")

            pcm = wav.readframes(frame_count)
            expected_bytes = frame_count * channels * sample_width
            if len(pcm) != expected_bytes:
                raise ValueError(f"truncated WAV data: got={len(pcm)} expected={expected_bytes}")
    except (EOFError, wave.Error) as exc:
        raise ValueError(f"invalid WAV file: {exc}") from exc


def publish_validated_wav(temp_wav_path: Path, final_stem: str) -> Path:
    validate_playback_wav(temp_wav_path)
    final_path = AUDIO_DIR / f"{final_stem}.wav"
    os.replace(temp_wav_path, final_path)
    return final_path


def require_executable(name: str) -> str:
    executable = shutil.which(name)
    if not executable:
        raise RuntimeError(f"Required executable not found on PATH: {name}")
    return executable


_edge_tts = None  # the edge_tts module, imported in the main thread by preimport_edge()
EDGE_TIMEOUT_S = 20.0


def preimport_edge() -> None:
    """edge-tts inside this process: starting a Python for every line cost 0.5 s or more
    (1-ene). Imported in the main thread at start, like Whisper's libraries (see there).
    STACKCHAN_EDGE_INSIDE=0 goes back to one process per line."""
    global _edge_tts
    if os.environ.get("STACKCHAN_EDGE_INSIDE", "1").strip().lower() in {"0", "false", "no"}:
        return
    try:
        import edge_tts

        _edge_tts = edge_tts
    except Exception as exc:  # noqa: BLE001 - the process per line still works
        logger.warning("edge-tts not imported: %s", type(exc).__name__)


def _edge_inside(text: str, voice: str, mp3_path: Path) -> bool:
    """False = make it with a process, as before. The text never goes to the logs."""
    if _edge_tts is None:
        return False

    async def save() -> None:
        await asyncio.wait_for(_edge_tts.Communicate(text, voice).save(str(mp3_path)), EDGE_TIMEOUT_S)

    try:
        asyncio.run(save())
        return mp3_path.stat().st_size > 0
    except TimeoutError:
        mp3_path.unlink(missing_ok=True)
        raise subprocess.TimeoutExpired("edge_tts", EDGE_TIMEOUT_S) from None
    except Exception as exc:  # noqa: BLE001
        logger.warning("edge-tts inside the server failed (%s); using a process", type(exc).__name__)
        return False


def tts_edge(text: str, lang: str, config: StackchanConfig) -> Path:
    # lang can also be a full edge-tts voice name (e.g. "es-ES-ElviraNeural"),
    # so each Stack-chan in a duo can have its own voice.
    if lang.endswith("Neural") and lang.count("-") >= 2:
        voice = lang
    else:
        voice = EDGE_VOICES.get(lang, EDGE_VOICES["zh"])
    stem = new_tts_stem()
    mp3_path = TEMP_AUDIO_DIR / f"{stem}.mp3"
    temp_wav_path = TEMP_AUDIO_DIR / f"{stem}.wav"
    ffmpeg_bin = require_executable("ffmpeg")
    inside = config.edge_tts_bin == "edge-tts" and _edge_inside(text, voice, mp3_path)
    try:
        # On Windows "edge-tts" is a launcher .exe that spawns python; a timeout
        # would only kill the launcher. Run the module with this interpreter.
        edge_cmd = (
            [sys.executable, "-m", "edge_tts"]
            if config.edge_tts_bin == "edge-tts"
            else [config.edge_tts_bin]
        )
        if not inside:
            subprocess.run(  # noqa: S603 - shell=False and executable/args are controlled.
                [
                    *edge_cmd,
                    "--voice",
                    voice,
                    "--text",
                    text,
                    "--write-media",
                    str(mp3_path),
                ],
                check=True,
                stdout=subprocess.DEVNULL,  # no pipes: a timeout kill never waits on
                stderr=subprocess.DEVNULL,  # a grandchild that still holds them (Windows)
                stdin=subprocess.DEVNULL,
                timeout=25,
            )
    except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as exc:
        mp3_path.unlink(missing_ok=True)
        exc.cmd = "edge_tts"  # its text ends up in the logs, and it may be a private message
        raise
    try:
        subprocess.run(  # noqa: S603 - shell=False and executable/args are controlled.
            [
                ffmpeg_bin,
                "-y",
                "-i",
                str(mp3_path),
                # Soften very sharp "s" sounds above 7 kHz: the robot's small
                # speaker/amp crackled on them (19-dic, same line crackled
                # every time; the WAV had sample jumps of ~15000).
                "-af",
                "lowpass=f=7000:poles=2,lowpass=f=7000:poles=2",
                "-ar",
                str(PCM_SAMPLE_RATE),
                "-ac",
                "1",
                "-sample_fmt",
                "s16",
                str(temp_wav_path),
            ],
            check=True,
            stdout=subprocess.DEVNULL,  # no pipes: a timeout kill never waits on
            stderr=subprocess.DEVNULL,  # a grandchild that still holds them (Windows)
            stdin=subprocess.DEVNULL,
            timeout=15,
        )
        return publish_validated_wav(temp_wav_path, stem)
    finally:
        mp3_path.unlink(missing_ok=True)
        temp_wav_path.unlink(missing_ok=True)


def tts_fish(text: str, lang: str, config: StackchanConfig) -> Path:
    model_id = config.fish_audio_model_zh if lang == "zh" else config.fish_audio_model_en
    stem = new_tts_stem()
    raw_path = TEMP_AUDIO_DIR / f"{stem}_raw.wav"
    temp_wav_path = TEMP_AUDIO_DIR / f"{stem}.wav"
    ffmpeg_bin = require_executable("ffmpeg")
    try:
        resp = requests.post(
            "https://api.fish.audio/v1/tts",
            headers={
                "Authorization": f"Bearer {config.fish_audio_key}",
                "Content-Type": "application/json",
            },
            json={
                "text": text,
                "reference_id": model_id,
                "format": "wav",
                "sample_rate": PCM_SAMPLE_RATE,
            },
            timeout=config.fish_tts_timeout,
        )
        raise_for_fish_status(resp)
        raw_path.write_bytes(resp.content)
        subprocess.run(  # noqa: S603 - shell=False and executable/args are controlled.
            [
                ffmpeg_bin,
                "-y",
                "-i",
                str(raw_path),
                "-af",
                "loudnorm=I=-16:TP=-3:LRA=11,alimiter=limit=0.9:attack=0.1:release=50",
                "-ar",
                str(PCM_SAMPLE_RATE),
                "-ac",
                "1",
                "-sample_fmt",
                "s16",
                str(temp_wav_path),
            ],
            check=True,
            stdout=subprocess.DEVNULL,  # no pipes: a timeout kill never waits on
            stderr=subprocess.DEVNULL,  # a grandchild that still holds them (Windows)
            stdin=subprocess.DEVNULL,
            timeout=15,
        )
        return publish_validated_wav(temp_wav_path, stem)
    finally:
        raw_path.unlink(missing_ok=True)
        temp_wav_path.unlink(missing_ok=True)


def generate_tts(
    text: str, lang: str, config: StackchanConfig, *, details: dict[str, str] | None = None
) -> Path:
    if config.tts_engine == "elevenlabs":
        pcm, engine = prepare_elevenlabs_pcm(text, lang, config)
        if details is not None:
            details["engine"] = engine
        stem = new_tts_stem()
        temp_wav_path = TEMP_AUDIO_DIR / f"{stem}.wav"
        try:
            with wave.open(str(temp_wav_path), "wb") as wav:
                wav.setnchannels(PCM_CHANNELS)
                wav.setsampwidth(PCM_SAMPLE_WIDTH)
                wav.setframerate(PCM_SAMPLE_RATE)
                wav.writeframes(pcm)
            return publish_validated_wav(temp_wav_path, stem)
        finally:
            temp_wav_path.unlink(missing_ok=True)
    if config.tts_engine == "fish-audio" and config.fish_audio_key:
        return tts_fish(text, lang, config)
    return tts_edge(text, lang, config)


def prepare_elevenlabs_pcm(text: str, lang: str, config: StackchanConfig) -> tuple[bytes, str]:
    try:
        return synthesize_pcm(text, config), "elevenlabs"
    except TtsSynthesisError as exc:
        if not config.fish_audio_key:
            raise TtsSynthesisError(f"{exc}; Fish fallback is not configured") from None
        logger.warning("ElevenLabs unavailable; synthesizing once with Fish: %s", exc)

    # Never expose a partial provider response to the body before switching voices.
    chunks = iter_fish_pcm_stream(text, lang, config)
    try:
        pcm = collect_pcm(
            chunks,
            max_bytes=config.max_pcm_payload_bytes,
            deadline=time.monotonic() + config.fish_tts_timeout,
        )
    except (requests.RequestException, ValueError) as exc:
        raise TtsSynthesisError(f"Fish fallback failed ({type(exc).__name__})") from None
    finally:
        chunks.close()
    return pcm, "fish-audio"


def iter_wav_pcm(wav_path: Path):
    """Read validated TTS audio without forwarding the WAV container to the device."""
    validate_playback_wav(wav_path)
    with wave.open(str(wav_path), "rb") as wav:
        while chunk := wav.readframes(24 * 1024):
            yield chunk


def validate_pcm_contract(sample_rate: int, channels: int, sample_width: int) -> None:
    if sample_rate != PCM_SAMPLE_RATE or channels != PCM_CHANNELS or sample_width != PCM_SAMPLE_WIDTH:
        raise ValueError(
            f"unsupported PCM format: rate={sample_rate} channels={channels} width={sample_width}"
        )


def condition_pcm_chunk(chunk: bytes, *, gain: float, limit: float) -> tuple[bytes, int]:
    if not chunk:
        return chunk, 0
    if len(chunk) % PCM_SAMPLE_WIDTH != 0:
        raise ValueError(f"invalid PCM payload size: {len(chunk)}")

    peak = int(32767 * limit)
    out = bytearray(len(chunk))
    limited = 0
    for offset in range(0, len(chunk), PCM_SAMPLE_WIDTH):
        sample = struct.unpack_from("<h", chunk, offset)[0]
        scaled = int(sample * gain)
        if scaled > peak:
            scaled = peak
            limited += 1
        elif scaled < -peak:
            scaled = -peak
            limited += 1
        struct.pack_into("<h", out, offset, scaled)
    return bytes(out), limited


def declick_pcm_segment(segment: bytes, previous_tail_sample: int | None, samples: int) -> tuple[bytes, int]:
    if previous_tail_sample is None or samples == 0:
        return segment, 0
    if len(segment) % PCM_SAMPLE_WIDTH != 0:
        raise ValueError(f"invalid PCM payload size: {len(segment)}")

    sample_count = len(segment) // PCM_SAMPLE_WIDTH
    ramp_samples = min(samples, sample_count)
    out = bytearray(segment)
    for index in range(ramp_samples):
        current = struct.unpack_from("<h", segment, index * PCM_SAMPLE_WIDTH)[0]
        weight = (index + 1) / (ramp_samples + 1)
        smoothed = round(previous_tail_sample + (current - previous_tail_sample) * weight)
        struct.pack_into("<h", out, index * PCM_SAMPLE_WIDTH, smoothed)
    return bytes(out), ramp_samples


def choose_pcm_segment_cut(buffer: bytearray, target_bytes: int, zero_cross_window: int) -> int:
    target_bytes -= target_bytes % PCM_SAMPLE_WIDTH
    if len(buffer) <= target_bytes or zero_cross_window == 0:
        return target_bytes

    target_sample = target_bytes // PCM_SAMPLE_WIDTH
    start_sample = max(1, target_sample - zero_cross_window)
    best_sample = target_sample
    best_score = abs(struct.unpack_from("<h", buffer, target_bytes - PCM_SAMPLE_WIDTH)[0])

    for sample_index in range(start_sample, target_sample):
        prev_sample = struct.unpack_from("<h", buffer, (sample_index - 1) * PCM_SAMPLE_WIDTH)[0]
        sample = struct.unpack_from("<h", buffer, sample_index * PCM_SAMPLE_WIDTH)[0]
        score = abs(sample)
        if (prev_sample <= 0 <= sample) or (prev_sample >= 0 >= sample):
            score = -1
        if score < best_score:
            best_score = score
            best_sample = sample_index
            if score == -1:
                break

    return max(PCM_SAMPLE_WIDTH, best_sample * PCM_SAMPLE_WIDTH)


def iter_fish_pcm_stream(text: str, lang: str, config: StackchanConfig):
    validate_pcm_contract(PCM_SAMPLE_RATE, PCM_CHANNELS, PCM_SAMPLE_WIDTH)
    model_id = config.fish_audio_model_zh if lang == "zh" else config.fish_audio_model_en
    resp = requests.post(
        "https://api.fish.audio/v1/tts",
        headers={
            "Authorization": f"Bearer {config.fish_audio_key}",
            "Content-Type": "application/json",
            "Accept": PCM_CONTENT_TYPE,
        },
        json={
            "text": text,
            "reference_id": model_id,
            "format": "pcm",
            "sample_rate": PCM_SAMPLE_RATE,
        },
        stream=True,
        timeout=config.fish_tts_timeout,
    )
    try:
        raise_for_fish_status(resp)
        for chunk in resp.iter_content(chunk_size=config.fish_stream_chunk_bytes):
            if chunk:
                yield chunk
    finally:
        resp.close()


_whisper_model = None
_whisper_lock = threading.Lock()
VALID_ASR_ENGINES = {"whisper", "fish-audio"}


def asr_engine() -> str:
    """ASR_ENGINE=whisper (local, free, default) or fish-audio."""
    engine = os.environ.get("ASR_ENGINE", "whisper").strip().lower()
    if engine == "fish":
        engine = "fish-audio"
    if engine not in VALID_ASR_ENGINES:
        raise ValueError(f"ASR_ENGINE must be one of {sorted(VALID_ASR_ENGINES)}, got {engine!r}")
    return engine


# Under Claude Desktop nobody may read the server's stderr: once that pipe is
# full, any direct write to it (progress bars and warnings of the model
# download/check, tqdm) blocks forever. 13-dic the first spoken order hung
# inside Whisper this way. Whisper never writes to the real stderr.
os.environ.setdefault("HF_HUB_DISABLE_PROGRESS_BARS", "1")
os.environ.setdefault("TQDM_DISABLE", "1")
os.environ.setdefault("HF_HUB_DISABLE_TELEMETRY", "1")
WHISPER_STDERR_LOG = AUDIO_DIR / "whisper_stderr.log"


def preimport_whisper() -> None:
    """Import Whisper's compiled libraries now, in the main thread at server start.

    13-dic: the first spoken order hung forever inside `import numpy` (loading its
    DLL) in the autopilot thread, just like the 12-dic "cannot start a thread"
    hang. On Windows, loading those DLLs from a background thread of this
    process deadlocks; loaded once at start they are never loaded again.
    STACKCHAN_WHISPER_PREIMPORT=0 turns it off."""
    if os.environ.get("STACKCHAN_WHISPER_PREIMPORT", "1").strip().lower() in {"0", "false", "no"}:
        return
    try:
        if asr_engine() != "whisper":
            return
    except ValueError:
        return
    with _whisper_stderr():
        for name in ("numpy", "av", "ctranslate2", "tokenizers", "faster_whisper", "onnxruntime"):
            try:
                __import__(name)
            except Exception as exc:  # noqa: BLE001 - optional: listen reports real errors
                logger.warning("Whisper pre-import of %s failed: %s", name, exc)


class _whisper_stderr:
    """Send sys.stderr to a file while Whisper runs (one at a time: _whisper_lock)."""

    def __enter__(self):
        self.saved = sys.stderr
        try:
            self.file = open(WHISPER_STDERR_LOG, "a", encoding="utf-8")  # noqa: SIM115
        except OSError:
            self.file = open(os.devnull, "w", encoding="utf-8")  # noqa: SIM115
        sys.stderr = self.file
        return self

    def __exit__(self, *exc):
        sys.stderr = self.saved
        self.file.close()
        return False


# Where the time goes between the ready voice and the sound (ms), for voz.log.
say_timing: dict[str, int] = {}


def last_say_timing() -> str:
    names = {"status": "estado", "play_post": "enviar", "playback_wait": "descargar y sonar"}
    parts = [f"{label} {say_timing[key] / 1000:.1f}" for key, label in names.items() if key in say_timing]
    return f" ({', '.join(parts)})" if parts else ""


def whisper_threads() -> int:
    """CTranslate2 uses 4 unless told otherwise; half the processor, 8 at most."""
    return max(4, min(8, (os.cpu_count() or 8) // 2))


# The NVIDIA card, if its folder is there. Only the server with the autopilot starts it.
whisper_gpu = WhisperGpu(stderr_file=AUDIO_DIR / "whisper_gpu.log")


def load_whisper_now() -> None:
    """Have Whisper ready before the first order. Called from the autopilot thread, the
    one that uses it, when its libraries are already imported."""
    if asr_engine() != "whisper":
        return
    whisper_gpu.start()
    _get_whisper_model()  # also with the card: it is the spare


def _get_whisper_model():
    global _whisper_model
    with _whisper_lock:
        if _whisper_model is None:
            with _whisper_stderr():
                from faster_whisper import WhisperModel

                _whisper_model = WhisperModel(
                    os.environ.get("WHISPER_MODEL", "small"), device="cpu", compute_type="int8",
                    cpu_threads=whisper_threads(),
                )
        return _whisper_model


def warm_whisper_async() -> None:
    """Load the Whisper model in the background so the first listen is fast.

    Off by default since 12-dic: on Windows, loading the model in a background
    thread at startup left the process unable to start any new thread (the duo
    autopilot hung in Thread.start()). Set STACKCHAN_WHISPER_WARMUP=1 to enable."""
    if os.environ.get("STACKCHAN_WHISPER_WARMUP", "0").strip() not in {"1", "true", "yes"}:
        return
    try:
        if asr_engine() != "whisper":
            return
    except ValueError:
        return

    def _warm():
        try:
            _get_whisper_model()
            logger.info("Whisper model loaded")
        except Exception as exc:  # noqa: BLE001 - logged; listen will report it
            logger.warning("Whisper warm-up failed: %s", exc)

    threading.Thread(target=_warm, name="whisper-warmup", daemon=True).start()


def transcribe_whisper(wav_path: Path, lang: str, prompt: str | None = None) -> dict:
    # WHISPER_LANGUAGE: "es" by default; "auto" lets Whisper detect it.
    language = os.environ.get("WHISPER_LANGUAGE", "es").strip().lower()
    if language == "auto":
        language = lang if lang and len(lang) == 2 and lang != "zh" else None
    result = whisper_gpu.transcribe(wav_path, language, prompt)
    if result is not None:
        return result
    model = _get_whisper_model()
    audio = load_wav_16k_mono(wav_path)
    with _whisper_lock, _whisper_stderr():
        # prompt: words we expect (voice orders), so Whisper spells them right.
        segments, info = model.transcribe(audio, language=language, vad_filter=True,
                                          initial_prompt=prompt or None)
        text = "".join(segment.text for segment in segments).strip()  # runs here (lazy)
    return {"text": text, "duration": float(info.duration), "language": info.language}


def transcribe_audio(wav_path: Path, lang: str, config: StackchanConfig,
                     prompt: str | None = None) -> dict:
    if asr_engine() == "whisper":
        return transcribe_whisper(wav_path, lang, prompt)
    with open(wav_path, "rb") as f:
        resp = requests.post(
            "https://api.fish.audio/v1/asr",
            headers={"Authorization": f"Bearer {config.fish_audio_key}"},
            files={"audio": f},
            data={"language": lang},
            timeout=config.fish_asr_timeout,
        )
    resp.raise_for_status()
    return resp.json()
