"""Phrases the robots always say the same way, kept already spoken (1-ene).

Their answers to the spoken orders took 1.5-2 s just to make the voice. These WAVs are
made once per voice and kept in the audio folder. Only the phrases listed here: nothing
with the person's own words is ever kept. test_ready_phrases.py checks that the list has
every fixed answer in duo.py and weather_offer.py."""

from __future__ import annotations

import hashlib
import logging
import os
import shutil
import time
from collections.abc import Callable
from pathlib import Path
from typing import Any

logger = logging.getLogger(__name__)

VERSION = "1"  # change it if the sound of the voices changes (filters, silences)
PREFIX = "fija_"

PHRASES = (
    "¿Sí? Dime.",
    "No te he entendido. Prueba con: baila, saca una foto, o cuéntame un chiste.",
    "Vale, pues ya está.",
    "Uf, no me cabe ni uno más. Luego otro.",
    "¡Ñam! Gracias.",
    "¡Churu! Qué rico.",
    "¡Mmm! ¿Hay otro?",
    "Eso aún no lo tengo. Hazme caricias y subiré de nivel.",
    "Vale, me lo quito.",
    "¿Qué tal me queda?",
    "Vale, nos callamos un rato. Para volver, dime: despertad.",
    "¡Aquí estamos otra vez!",
    "Ya estoy al máximo.",
    "Más bajo ya no puedo.",
    "¿Así está bien?",
    "Vale, hablo más bajito. ¿Así?",
    "Uy, ahora mismo no puedo leer el sensor.",
    "Vaya, la cámara no me deja.",
    "¡Ha quedado genial!",
    "Te la he guardado en la carpeta de fotos.",
    "Uy, ahora no podemos jugar.",
    "Uy, ahora no puedo jugar.",
    "Uy, ahora no consigo leer las noticias.",
    "¡Hola! Te estoy mirando.",
    "¡Hola! ¿Qué tal estás?",
    "¡Hola, hola!",
    "¡Buenas! Aquí estamos.",
    "Ahí va la última.",
    "Y esos son todos los de la portada.",
    "Estos son los cinco titulares principales de hoy.",
    "Ahí van cinco más.",
    "Para borrar todos los recuerdos, pídeselo a Claude en el ordenador.",
    "No recuerdo nada de eso.",
    "Uy, ahora mismo no puedo usar mi memoria.",
    "Solo me sé el tiempo de hoy y el de mañana.",
    "Uy, ahora mismo no consigo la previsión del tiempo.",
    "Vale, otro rato.",
    "No te he entendido. Luego te lo vuelvo a preguntar.",
)


class ReadyPhrases:
    """make(text, voice) -> WAV path, already trimmed."""

    def __init__(self, folder: Path, make: Callable[[str, str], Any], phrases: tuple[str, ...] = PHRASES):
        self.folder = folder
        self.make = make
        self.phrases = frozenset(phrases)
        self.order = phrases

    def path(self, text: str, voice: str) -> Path:
        key = hashlib.sha256(f"{VERSION}|{voice}|{text}".encode()).hexdigest()[:20]
        return self.folder / f"{PREFIX}{key}.wav"

    def find(self, text: str, voice: str) -> Path | None:
        if text not in self.phrases:
            return None
        path = self.path(text, voice)
        return path if path.is_file() else None

    def get(self, text: str, voice: str) -> Any:
        """The WAV of any line; the listed ones are kept."""
        ready = self.find(text, voice)
        if ready is not None:
            return ready
        made = self.make(text, voice)
        if made is None or text not in self.phrases:
            return made
        try:
            path = self.path(text, voice)
            tmp = path.with_suffix(f".{os.getpid()}.tmp")
            shutil.copyfile(made, tmp)
            os.replace(tmp, path)
            return path
        except OSError as exc:
            logger.warning("Ready phrase not kept: %s", exc)
            return made

    def prepare_all(self, voices: list[str], submit: Callable[..., Any], log: Callable[[str], Any]) -> None:
        """Make the missing ones in the background, one by one. Each step submits the
        next, so it holds up nothing and stops when the server closes."""
        wanted = [(t, v) for t in self.order for v in dict.fromkeys(voices)]
        names = {self.path(t, v).stem for t, v in wanted}
        for old in self.folder.glob(f"{PREFIX}*.wav"):  # phrases that changed (and their _volNN copies)
            if old.stem.split("_vol")[0] not in names:
                old.unlink(missing_ok=True)
        todo = [(t, v) for t, v in wanted if self.find(t, v) is None]
        started, state = time.monotonic(), {"bad": 0}

        def step() -> None:
            text, voice = todo.pop(0)
            try:
                if self.get(text, voice) is None:
                    return  # this voice engine gives no files: nothing to keep
                state["bad"] = 0
            except Exception as exc:
                logger.warning("Ready phrase not made: %s", type(exc).__name__)
                state["bad"] += 1
                if state["bad"] >= 3:
                    log("frases fijas: sin conexión con la voz; se harán al usarlas")
                    return
            if todo:
                submit(step)
            else:
                log(f"frases fijas preparadas en {time.monotonic() - started:.0f} s")

        if todo:
            log(f"frases fijas: preparo {len(todo)} de {len(wanted)}")
            submit(step)
        else:
            log(f"frases fijas: las {len(wanted)} ya estaban preparadas")
