"""Whisper on the NVIDIA card, in a process of its own (1-ene).

It runs with the Python of a separate folder (C:\\Users\\<you>\\stackchan-gpu), never
inside the server: loading the NVIDIA libraries from a background thread could hang
the server on Windows (13-dic), and a fault of the card only ends this process.
Only the standard library and faster-whisper are imported here.

It reads one JSON request per line ({"wav", "language", "prompt"}) and answers with
one JSON line. It ends when the server closes the pipe.

  python whisper_gpu_worker.py --test    measures the card and the processor
"""

from __future__ import annotations

import json
import os
import sys
import time
import wave
from pathlib import Path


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


def test(model_name: str) -> None:
    import numpy as np

    add_nvidia_libraries()
    noise = np.random.default_rng(1).normal(0, 0.01, 48000).astype(np.float32)
    took = {}
    for device, label in (("cuda", "Tarjeta NVIDIA"), ("cpu", "Procesador")):
        try:
            print(f"{label}: cargando...", flush=True)
            model = load(model_name, device)
            best = 99.0
            for _ in range(3):
                t0 = time.perf_counter()
                # One fixed phrase length, so both do the same work.
                list(model.transcribe(noise, language="es", vad_filter=False, max_new_tokens=12,
                                      temperature=0.0, no_speech_threshold=None)[0])
                best = min(best, time.perf_counter() - t0)
            took[device] = best
            print(f"{label}: {best:.2f} s", flush=True)
        except Exception as exc:  # noqa: BLE001
            print(f"{label}: NO funciona ({type(exc).__name__}: {exc})", flush=True)
    if "cuda" in took:
        print("RESULTADO: la tarjeta funciona." +
              (f" Es {took['cpu'] / took['cuda']:.0f} veces más rápida." if "cpu" in took else ""))
    else:
        print("RESULTADO: la tarjeta no funciona; los robots seguirán usando el procesador.")


if __name__ == "__main__":
    name = os.environ.get("STACKCHAN_GPU_MODEL") or os.environ.get("WHISPER_MODEL") or "small"
    test(name) if "--test" in sys.argv else serve(name)
