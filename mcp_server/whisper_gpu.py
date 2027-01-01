"""The server's side of whisper_gpu_worker.py: starts it, asks it, and gives None
whenever the card cannot answer, so the caller uses the processor as always.

It is used only if its folder exists (~/stackchan-gpu, or STACKCHAN_GPU_PYTHON = path
of its python). STACKCHAN_WHISPER_GPU=0 turns it off."""

from __future__ import annotations

import json
import logging
import os
import queue
import subprocess
import sys
import threading
import time
from collections.abc import Callable
from pathlib import Path
from typing import Any

logger = logging.getLogger(__name__)

WORKER = Path(__file__).with_name("whisper_gpu_worker.py")
LOAD_S = 180.0    # the model may have to be downloaded the first time
ANSWER_S = 8.0    # an order takes well under 1 s; after this the processor does it
RETRY_S = 600.0   # after a failure


def gpu_python() -> Path | None:
    if os.environ.get("STACKCHAN_WHISPER_GPU", "1").strip().lower() in {"0", "false", "no"}:
        return None
    own = os.environ.get("STACKCHAN_GPU_PYTHON", "").strip()
    path = Path(own) if own else Path.home() / "stackchan-gpu" / (
        "Scripts/python.exe" if sys.platform == "win32" else "bin/python")
    return path if path.is_file() else None


class WhisperGpu:
    def __init__(self, log: Callable[[str], Any] = logger.info, command: list[str] | None = None,
                 stderr_file: Path | None = None):
        self.log = log
        self.command = command
        self.stderr_file = stderr_file
        self.process: subprocess.Popen | None = None
        self.answers: queue.Queue = queue.Queue()
        self.ready = False
        self.started = 0.0
        self.retry_at = 0.0
        self.lock = threading.Lock()

    def start(self) -> bool:
        """Start loading in the background. True if it is running."""
        with self.lock:
            return self._start()

    def _start(self) -> bool:
        if self.process is not None:
            return True
        if time.monotonic() < self.retry_at:
            return False
        command = self.command
        if command is None:
            python = gpu_python()
            if python is None:
                return False
            command = [str(python), "-u", str(WORKER)]
        try:
            with open(self.stderr_file or os.devnull, "ab") as err:
                self.process = subprocess.Popen(  # noqa: S603 - fixed command, no shell
                    command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=err,
                    creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        except OSError as exc:
            self._failed(f"no arranca ({exc})")
            return False
        self.ready, self.started = False, time.monotonic()
        self.answers = queue.Queue()
        threading.Thread(target=self._read, args=(self.process, self.answers),
                         name="whisper-gpu", daemon=True).start()
        return True

    @staticmethod
    def _read(process: subprocess.Popen, answers: queue.Queue) -> None:
        try:
            for line in process.stdout:  # type: ignore[union-attr]
                answers.put(json.loads(line))
        except (OSError, ValueError):
            pass
        answers.put(None)  # it ended

    def _failed(self, why: str) -> None:
        self.log(f"tarjeta NVIDIA: {why}; uso el procesador y lo reintento en {RETRY_S / 60:.0f} min")
        process, self.process, self.ready = self.process, None, False
        self.retry_at = time.monotonic() + RETRY_S
        if process is not None:
            process.kill()

    def _is_ready(self) -> bool:
        if self.ready:
            return True
        try:
            first = self.answers.get_nowait()
        except queue.Empty:
            if time.monotonic() - self.started > LOAD_S:
                self._failed("no termina de cargar")
            return False
        if first is None or not first.get("ready"):
            self._failed(str((first or {}).get("error") or "se ha cerrado al cargar"))
            return False
        self.ready = True
        self.log("tarjeta NVIDIA: lista para entender la voz")
        return True

    def transcribe(self, wav_path: Path, language: str | None, prompt: str | None) -> dict | None:
        """None = not available now: use the processor. Never raises."""
        with self.lock:
            if self.process is None or not self._is_ready():
                return None
            try:
                ask = json.dumps({"wav": str(wav_path), "language": language, "prompt": prompt})
                self.process.stdin.write(ask.encode() + b"\n")  # type: ignore[union-attr]
                self.process.stdin.flush()  # type: ignore[union-attr]
                result = self.answers.get(timeout=ANSWER_S)
            except queue.Empty:
                self._failed(f"no contesta en {ANSWER_S:.0f} s")
                return None
            except OSError as exc:
                self._failed(f"se ha cerrado ({type(exc).__name__})")
                return None
            if result is None or "text" not in result:
                self._failed(str((result or {}).get("error") or "se ha cerrado"))
                return None
            return result
