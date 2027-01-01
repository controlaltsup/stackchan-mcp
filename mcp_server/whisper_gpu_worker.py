"""Whisper on the NVIDIA card, in a process of its own (1-ene).

It runs with the Python of a separate folder (C:\\Users\\<you>\\stackchan-gpu), never
inside the server: loading the NVIDIA libraries from a background thread could hang
the server on Windows (13-dic), and a fault of the card only ends this process.
Only the standard library and faster-whisper are imported here.

It reads one JSON request per line ({"wav", "language", "prompt"}) and answers with
one JSON line. It ends when the server closes the pipe.

  python whisper_gpu_worker.py --test    compares the processor and the card (downloads the big model)
"""

from __future__ import annotations

import json
import os
import sys
import time
import wave
from pathlib import Path

BIG = "large-v3-turbo"  # 1.6 GB; much better than the "small" the processor uses


def load_wav_16k_mono(wav_path):
    """Decode the device WAV without PyAV (avoids PyAV/faster-whisper version clashes)."""
    import numpy as np

    with wave.open(str(wav_path), "rb") as wav:
        channels = wav.getnchannels()
        width = wav.getsampwidth()
        rate = wav.getframerate()
        frames = wav.readframes(wav.getnframes())
    if width == 2:
        audio = np.frombuffer(frames, dtype="<i2").astype(np.float32) / 32768.0
    elif width == 4:
        audio = np.frombuffer(frames, dtype="<i4").astype(np.float32) / 2147483648.0
    elif width == 1:
        audio = (np.frombuffer(frames, dtype=np.uint8).astype(np.float32) - 128.0) / 128.0
    else:
        raise ValueError(f"unsupported WAV sample width: {width}")
    if channels > 1:
        audio = audio.reshape(-1, channels).mean(axis=1)
    if rate != 16000 and len(audio) > 1:
        target_len = int(round(len(audio) * 16000 / rate))
        audio = np.interp(
            np.linspace(0, len(audio) - 1, target_len), np.arange(len(audio)), audio
        ).astype(np.float32)
    return audio


def add_nvidia_libraries() -> None:
    """cuBLAS comes from pip (nvidia-cublas-cu12); Windows does not look there by itself."""
    if sys.platform != "win32":
        return
    for folder in Path(sys.prefix).glob("Lib/site-packages/nvidia/*/bin"):
        os.add_dll_directory(str(folder))
        os.environ["PATH"] = f"{folder}{os.pathsep}{os.environ.get('PATH', '')}"


def load(model_name: str, device: str = "cuda"):
    """The model, already used once: the first run on the card is much slower."""
    import numpy as np
    from faster_whisper import WhisperModel

    # INT8 is not available on RTX 50 cards in CTranslate2: FP16.
    model = WhisperModel(model_name, device=device,
                         compute_type="float16" if device == "cuda" else "int8")
    noise = np.random.default_rng(0).normal(0, 0.01, 32000).astype(np.float32)
    list(model.transcribe(noise, language="es", vad_filter=False)[0])
    return model


def transcribe(model, wav: str, language: str | None, prompt: str | None) -> dict:
    segments, info = model.transcribe(load_wav_16k_mono(wav), language=language, vad_filter=True,
                                      initial_prompt=prompt or None)
    text = "".join(segment.text for segment in segments).strip()
    return {"text": text, "duration": float(info.duration), "language": info.language}


def serve(model_name: str) -> None:
    # The answers keep the real stdout; anything a library prints goes to stderr.
    answers = os.fdopen(os.dup(1), "w", encoding="utf-8")
    os.dup2(2, 1)

    def answer(data: dict) -> None:
        answers.write(json.dumps(data) + "\n")
        answers.flush()

    try:
        add_nvidia_libraries()
        if not downloaded(model_name):
            # The small model on the card seemed to understand worse (1-ene).
            raise FileNotFoundError(f"falta descargar el modelo {model_name}")
        model = load(model_name)
    except Exception as exc:  # noqa: BLE001 - told to the server, which uses the processor
        answer({"error": f"{type(exc).__name__}: {str(exc)[:200]}"})
        return
    answer({"ready": True})
    for line in sys.stdin.buffer:
        try:
            ask = json.loads(line)
            answer(transcribe(model, ask["wav"], ask.get("language"), ask.get("prompt")))
        except Exception as exc:  # noqa: BLE001
            answer({"error": f"{type(exc).__name__}: {str(exc)[:200]}"})


def downloaded(model_name: str) -> bool:
    from faster_whisper.utils import download_model

    try:
        return bool(download_model(model_name, local_files_only=True))
    except Exception:  # noqa: BLE001 - not in the cache
        return False


def known_phrases() -> list[tuple[str, object]]:
    """Some fixed answers of the robots, with the noise of a room: we know what they say."""
    import tempfile

    import numpy as np
    from ready_phrases import PHRASES, ReadyPhrases  # same folder; standard library only

    folder = Path(os.environ.get("STACKCHAN_AUDIO_DIR") or Path(tempfile.gettempdir()) / "stackchan_audio")
    kept = ReadyPhrases(folder, lambda text, voice: None)
    noise, out = np.random.default_rng(2), []
    for i, text in enumerate(PHRASES):
        path = kept.find(text, ("es-ES-AlvaroNeural", "es-ES-ElviraNeural")[i % 2])
        if path is not None and len(text) > 15:
            audio = load_wav_16k_mono(path)
            level = float(np.sqrt(np.mean(audio**2)))
            out.append((text, (audio + noise.normal(0, level * 0.5, len(audio))).astype(np.float32)))
    return out[:15]


def words(text: str) -> list[str]:
    return "".join(c if c.isalnum() else " " for c in text.lower()).split()


def hits(said: str, heard: str) -> float:
    import difflib

    a, b = words(said), words(heard)
    same = sum(m.size for m in difflib.SequenceMatcher(None, a, b, autojunk=False).get_matching_blocks())
    return same / max(len(a), len(b), 1)


def test() -> None:
    """How well and how fast each one understands the same noisy phrases."""
    add_nvidia_libraries()
    phrases = known_phrases()
    if not phrases:
        print("No encuentro las frases guardadas de los robots: abre Claude Desktop y espera 3 minutos.")
        return
    print(f"{len(phrases)} frases con ruido:", flush=True)
    for label, name, device in (("Procesador, modelo pequeño", "small", "cpu"),
                                ("Tarjeta, modelo pequeño", "small", "cuda"),
                                ("Tarjeta, modelo grande", BIG, "cuda")):
        try:
            model = load(name, device)
            good, t0 = 0.0, time.perf_counter()
            for text, audio in phrases:
                segments, _ = model.transcribe(audio, language="es", vad_filter=True)
                good += hits(text, "".join(s.text for s in segments))
            print(f"{label}: entiende el {good / len(phrases):.0%} de las palabras, "
                  f"{(time.perf_counter() - t0) / len(phrases):.2f} s por frase", flush=True)
        except Exception as exc:  # noqa: BLE001
            print(f"{label}: NO funciona ({type(exc).__name__}: {exc})", flush=True)


if __name__ == "__main__":
    if "--test" in sys.argv:
        test()
    else:
        serve(os.environ.get("STACKCHAN_GPU_MODEL") or BIG)
