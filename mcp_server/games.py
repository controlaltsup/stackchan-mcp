# ruff: noqa: S311
"""Games of the two robots with the person (asked 23-dic).

  * trivial: Claudia (B) asks, Claude (A) gives useless hints, the person answers aloud.
  * piedra, papel o tijera: the person shows a hand to the camera; the robot
    picks its shape BEFORE looking, and both celebrate or get angry.

Started by voice ("Claudia, jugamos al trivial", "Claude, piedra papel o
tijera") or with the tool stackchan_duo_play. Everything happens on the PC and
the normal firmware; photos and recordings are not kept.
"""

from __future__ import annotations

import json
import logging
import os
import random
import re
import tempfile
import threading
import time
from collections.abc import Callable
from contextlib import suppress
from pathlib import Path
from typing import Any

from . import audio_processing
from .activity import is_autopilot_thread, person_busy
from .audio_server import AUDIO_DIR
from .news import normalize
from .stackchan_config import env_float
from .trivial_questions import QUESTIONS, Question
from .voice_commands import _one_edit, phonetic, voice_log

# On Windows, loading a DLL for the first time from a background thread can
# hang this process (13-dic): load OpenCV now, in the main thread.
with suppress(Exception):
    import cv2  # noqa: F401  # pyright: ignore[reportMissingImports]

logger = logging.getLogger("stackchan.games")

ASKED_FILE = Path(tempfile.gettempdir()) / "stackchan_trivial.json"
ANSWER_START_S = 10.0  # time to start answering
ANSWER_MAX_S = 18.0    # hard limit until the recording is ready
# Below the autopilot lease (240 s): after this, no new question or round.
GAME_LAST_START_S = 150.0
HAND_PHOTOS = 10
HAND_MAX_S = 8.0

BEATS = {"piedra": "tijera", "papel": "piedra", "tijera": "papel"}  # key beats value

_STOP_RE = re.compile(r"\b(?:basta|callaos|callate|silencio|dejalo|dejadlo|parad|se acabo|"
                      r"no quiero (?:jugar|seguir))\b|^para(?: ya)?$")
_PASS_RE = re.compile(r"\b(?:no lo se|no se|ni idea|paso|me rindo|no tengo ni idea)\b")

_game_lock = threading.Lock()


# ---- pure rules (tested without robots) ------------------------------------

def is_right(transcript: str, question: Question) -> bool:
    """True if one of the accepted answers is in what was heard. Long words may
    sound alike or have one letter wrong, as Whisper writes names its own way."""
    text = normalize(transcript or "")
    words = text.split()
    sounds = f" {phonetic(text)} "
    for ok in question.ok:
        if f" {ok} " in f" {text} ":
            return True
        if len(ok) >= 5 and not ok.isdigit():
            if f" {phonetic(ok)} " in sounds:
                return True
            if " " not in ok and any(len(w) >= 5 and _one_edit(w, ok) for w in words):
                return True
    return False


def judge(transcript: str, question: Question) -> str:
    """"right", "wrong", "pass", "stop" or "silence"."""
    text = normalize(transcript or "")
    if not text:
        return "silence"
    if is_right(text, question):
        return "right"
    if _STOP_RE.search(text):
        return "stop"
    return "pass" if _PASS_RE.search(text) else "wrong"


def winner(robot: str, person: str) -> str:
    """"robot", "person" or "draw"."""
    if robot == person:
        return "draw"
    return "robot" if BEATS[robot] == person else "person"


def pick_questions(count: int, path: Path = ASKED_FILE) -> list[Question]:
    """Random questions, none repeated until all have been asked (the list is
    shared by both servers and survives restarts)."""
    asked: list[str] = []
    with suppress(Exception):
        data = json.loads(path.read_text(encoding="utf-8"))
        if isinstance(data, list):
            asked = [str(q) for q in data]
    fresh = [q for q in QUESTIONS if q.q not in asked]
    if len(fresh) < count:
        asked, fresh = [], list(QUESTIONS)
    return random.sample(fresh, min(count, len(fresh)))


def remember_asked(question: Question, path: Path = ASKED_FILE) -> None:
    asked: list[str] = []
    with suppress(Exception):
        data = json.loads(path.read_text(encoding="utf-8"))
        if isinstance(data, list):
            asked = [str(q) for q in data]
    if len({q.q for q in QUESTIONS} - set(asked)) <= 1:
        asked = []
    with suppress(Exception):
        tmp = path.with_name(f"{path.name}.{os.getpid()}.tmp")
        tmp.write_text(json.dumps([*asked, question.q], ensure_ascii=False), encoding="utf-8")
        os.replace(tmp, path)


def answer_prompt(question: Question) -> str:
    """Names Whisper may hear: the right one hidden among others, so it spells
    them well without being pushed towards the right one."""
    others = random.sample([q.a for q in QUESTIONS if q.a != question.a], 7)
    names = [*others, question.a]
    random.shuffle(names)
    return "Respuestas de trivial: " + ", ".join(names) + "."


# ---- the games -------------------------------------------------------------

class Stopped(Exception):
    """The game ends early; the text says why."""


class Games:
    def __init__(self, duo: Any, say: Callable[..., str], lights: Callable[..., str],
                 sound: Callable[..., str]):
        self.duo = duo
        self._say = say
        self._lights = lights
        self._sound = sound

    # ---- helpers

    def say(self, robot: str, text: str, mood: str) -> None:
        if is_autopilot_thread() and person_busy():
            raise Stopped("la persona pidió otra cosa")
        # Mics off while talking (crackle fix of 19-dic), also so the robots
        # never record each other as if it were the person's answer.
        with self.duo.mics_paused(("A", "B")):
            result = self._say(robot=robot, text=text, mood=mood, wait=True)
        if "❌" in result:
            raise Stopped(f"{robot} no pudo hablar: {result}")

    def hear(self, robot: str, prompt: str) -> str:
        """What the person says to this robot now ("" = nothing in time)."""
        client = self.duo.client(robot)
        timeout = self.duo.config.http_probe_timeout
        with suppress(Exception):  # a recording that is ready now is older than the question
            if client.audio_status(timeout=timeout).get("ready"):
                client.get_audio()
        with suppress(Exception):
            self.duo.led(robot, (0, 255, 0))  # green = your turn
        started = time.monotonic()
        speaking = False
        try:
            while True:
                elapsed = time.monotonic() - started
                if elapsed > ANSWER_MAX_S or (not speaking and elapsed > ANSWER_START_S):
                    return ""
                with suppress(Exception):
                    if client.audio_status(timeout=timeout).get("ready"):
                        return self._transcribe(robot, client.get_audio(), prompt)
                    state = client.playback_status(timeout=timeout).get("mic_state", "")
                    speaking = speaking or str(state).lower() in {"triggering", "recording", "sending"}
                time.sleep(0.3)
        finally:
            with suppress(Exception):
                self.duo.led(robot, self.duo.colour[robot])

    def _transcribe(self, robot: str, data: bytes | None, prompt: str) -> str:
        if not data:
            return ""
        path = AUDIO_DIR / f"juego_{robot}_{int(time.time() * 1000)}.wav"
        try:
            path.write_bytes(data)
            result = audio_processing.transcribe_audio(path, "es", self.duo.config, prompt=prompt)
            text = str(result.get("text", "") or "")
        except Exception as exc:
            logger.warning("Game answer not transcribed: %s", exc)
            voice_log(f"juego: Whisper falló: {exc}")
            return ""
        finally:
            with suppress(OSError):
                path.unlink()
        # Whisper may write its own hint when it only hears noise.
        heard = normalize(text)
        if len(heard.split()) >= 5 and heard in normalize(prompt):
            text = ""
        voice_log(f"juego: {robot} oyó «{text}»")
        return text

    def celebrate(self) -> None:
        with suppress(Exception):
            self._sound(robot="both", sound="ta-da")
            self._lights(effect="aleatorio", robot="both", colour="propio", seconds=6)
            time.sleep(5.0)

    def _play(self, name: str, game: Callable[..., str], mics_off: tuple[str, ...], *args: Any) -> str:
        """Run a game; mics_off: robots that never listen during it."""
        if not _game_lock.acquire(blocking=False):
            return "❌ Ya hay un juego en marcha"
        ok = False
        try:
            self.duo.client("B")  # fail early if B is not configured
            with self.duo.mics_paused(mics_off):
                result = game(*args)
            ok = True
            return result
        except Stopped as exc:
            return f"🎲 {name} terminado antes: {exc}"
        finally:
            if not ok:
                self._wake_mics()
            for r in ("A", "B"):
                with suppress(Exception):
                    self.duo.face(r, "calm")
                    self.duo.led(r, self.duo.colour[r])
            _game_lock.release()

    def _wake_mics(self) -> None:
        """A robot that restarted in the middle of a game keeps its mic switched
        off (outing mode is saved on it): wait for it and switch it on again."""
        for r in ("A", "B"):
            deadline = time.monotonic() + 20.0
            while time.monotonic() < deadline:
                try:
                    self.duo.client(r).audio_status(timeout=2.0)
                    break
                except Exception:
                    time.sleep(1.0)
        with suppress(Exception):
            self.duo.recover_paused_mics()

    def _ready_for_camera(self, robot: str) -> None:
        """Wait until the robot closed its speaker and its mic is back.

        23-dic: Claudia restarted right after "¡ya!". With the mic switched off
        the firmware never closes the speaker after talking, so the camera
        started with it still open; every camera use that had worked before
        came after the mic was back, which closes the speaker first."""
        client = self.duo.client(robot)
        deadline = time.monotonic() + 6.0
        while time.monotonic() < deadline:
            with suppress(Exception):
                status = client.playback_status(timeout=self.duo.config.http_probe_timeout)
                if status.get("mic_running") and not status.get("playing"):
                    time.sleep(0.3)
                    return
            time.sleep(0.2)
        raise Stopped(f"el micro de {robot} no vuelve (¿modo paseo?) y así no enciendo la cámara")

    # ---- trivial

    def trivial(self, count: int = 3) -> str:
        return self._play("Trivial", self._trivial, ("A",), max(1, min(int(count), 5)))

    def _trivial(self, count: int) -> str:
        started = time.monotonic()
        questions = pick_questions(count)
        self.say("B", "¡Trivial friki! Yo pregunto y tú me contestas a mí, cuando me ponga verde. "
                      "Di la frase entera: la respuesta es, y lo que sea.", "contento")
        self.say("A", "Y yo doy las pistas. Soy buenísimo dando pistas.", "chulo")
        right, asked, log = 0, 0, []
        for question in questions:
            if asked and time.monotonic() - started > GAME_LAST_START_S:
                break
            asked += 1
            remember_asked(question)
            verdict, heard = self._ask(question)
            log.append(f"{question.q} → «{heard}» ({'acierto' if verdict == 'right' else 'fallo'})")
            if verdict == "stop":
                self.say("B", "Vale, lo dejamos aquí.", "tranquilo")
                return "🎲 Trivial parado por la persona\n" + "\n".join(log)
            right += verdict == "right"
        points = "un punto" if right == 1 else f"{right} puntos"
        if right == asked:
            self.say("B", f"¡Pleno! {points.capitalize()} de {asked}. ¡Qué nivel friki!", "contento")
            self.say("A", "Ha sido gracias a mis pistas.", "chulo")
            self.celebrate()
        elif right:
            self.say("B", f"Has sacado {points} de {asked}. ¡Nada mal!", "contento")
            self.say("A", "Sin mis pistas habría sido peor. Creo.", "pensativo")
        else:
            self.say("B", f"Cero de {asked}. La culpa es de Claude.", "chulo")
            self.say("A", "¡Oye! Mis pistas eran arte.", "enfadado")
        return f"🎲 Trivial: {right} de {asked}\n" + "\n".join(log)

    def _ask(self, question: Question) -> tuple[str, str]:
        prompt = answer_prompt(question)
        self.say("B", question.q, "pensativo")
        self.say("A", f"Una pista. {question.hint}", "chulo")
        heard, verdict = "", "silence"
        for attempt in (1, 2):
            heard = self.hear("B", prompt)
            verdict = judge(heard, question)
            if verdict == "right":
                self.say("B", f"¡Correcto! Es {question.a}.", "contento")
                return verdict, heard
            if verdict == "stop":
                return verdict, heard
            if verdict == "pass":
                break
            if attempt == 1:
                self.say("B", "No te he oído. Prueba otra vez." if verdict == "silence"
                         else "¡No! Te queda un intento.", "tranquilo" if verdict == "silence" else "en desacuerdo")
        self.say("B", f"La respuesta era: {question.a}.", "triste")
        return verdict, heard

    # ---- piedra, papel o tijera

    def rps(self, robot: str = "A", rounds: int = 3) -> str:
        r = self.duo.name(robot)
        return self._play("Piedra, papel o tijera", self._rps, (self.duo.other(r),), r, max(1, min(int(rounds), 5)))

    def _rps(self, robot: str, rounds: int) -> str:
        from .hand_shape import get_reader
        get_reader()  # fails here, before talking, if OpenCV or a model is missing
        other = self.duo.other(robot)
        started = time.monotonic()
        yaw = env_float(f"STACKCHAN_VOICE_LOOK_X_{robot}", 0.0)
        with self.duo.lock:
            self.duo.move(robot, yaw, self.duo.look_y, 40)  # big turns become slow glides
        self.say(robot, "¡Piedra, papel o tijera! Cuando diga ya, enséñame la mano a dos palmos de mi cámara "
                        "y no la muevas hasta que yo conteste.", "contento")
        score = {"robot": 0, "person": 0, "draw": 0}
        log: list[str] = []
        misses = 0
        while sum(score.values()) < rounds and time.monotonic() - started < GAME_LAST_START_S:
            mine = random.choice(tuple(BEATS))  # chosen before looking: no cheating
            self.say(robot, "Piedra, papel, tijera... ¡ya!", "tranquilo")
            theirs = self.see_hand(robot)
            if theirs is None:
                misses += 1
                if misses >= 3:
                    self.say(robot, "No consigo verte la mano. Lo dejamos para otro rato.", "triste")
                    log.append("mano no vista")
                    break
                self.say(robot, "No te he visto bien la mano. Ponla más cerca, con luz, y repetimos.", "confundido")
                continue
            misses = 0
            result = winner(mine, theirs)
            score[result] += 1
            log.append(f"{mine} contra {theirs}: {result}")
            self._react(robot, other, mine, theirs, result)
        return self._rps_end(robot, other, score, log)

    def see_hand(self, robot: str) -> str | None:
        """The shape of the person's hand, once two photos in a row agree."""
        from .duo_seek import photo, start_camera
        from .hand_shape import get_reader, vote
        reader = get_reader()
        shapes: list[str | None] = []
        self._ready_for_camera(robot)
        with self.duo.lock:
            if not start_camera(self.duo, robot):
                raise Stopped("la cámara no arrancó")
            try:
                deadline = time.monotonic() + HAND_MAX_S
                while len(shapes) < HAND_PHOTOS and time.monotonic() < deadline:
                    jpeg = photo(self.duo, robot)
                    if jpeg is None:
                        raise Stopped("la cámara dejó de dar fotos")
                    seen, shape = reader.shape(jpeg)
                    if seen or shapes:  # wait for the hand to appear
                        shapes.append(shape)
                    if len(shapes) >= 2 and shape and shapes[-2] == shape:
                        return shape
            finally:
                with suppress(Exception):
                    self.duo.client(robot).stop_camera_session()
                voice_log(f"juego: manos vistas por {robot}: {shapes}")
        return vote(shapes)

    def _react(self, robot: str, other: str, mine: str, theirs: str, result: str) -> None:
        if result == "draw":
            self.say(robot, f"Yo, {mine}. Y tú también. ¡Empate!", "sorprendido")
        elif result == "robot":
            self.say(robot, f"Yo, {mine}. Tú, {theirs}. ¡Gano yo!", "contento")
            self.say(other, random.choice(["¡Toma ya!", "¡Punto para los robots!", "¡Así se hace!"]), "contento")
        else:
            self.say(robot, f"Yo, {mine}. Tú, {theirs}. ¡Grrr! Has ganado tú.", "enfadado")
            self.say(other, random.choice(["¡Ja! Te han dado una paliza.", "Yo lo habría visto venir.",
                                           "Bien jugado, humano."]), "chulo")

    def _rps_end(self, robot: str, other: str, score: dict[str, int], log: list[str]) -> str:
        me, you = score["robot"], score["person"]
        if me + you + score["draw"]:
            if me > you:
                self.say(robot, f"¡Gano la partida, {me} a {you}! ¡Soy invencible!", "contento")
                self.say(other, "Y eso que no tiene manos.", "chulo")
                self.celebrate()
            elif you > me:
                self.say(robot, f"Has ganado {you} a {me}. ¡Exijo la revancha!", "enfadado")
                self.say(other, "¡Enhorabuena! No le hagas caso, tiene mal perder.", "contento")
                self.celebrate()
            else:
                self.say(robot, "¡Empate! Aquí nadie ha perdido.", "contento")
        return (f"✊✋✌️ Piedra, papel o tijera: robot {me}, persona {you}, empates {score['draw']}\n"
                + "\n".join(log))


def register_games(mcp: Any, games: Games, safe: Callable[[Callable[[], str]], str]) -> None:
    @mcp.tool()
    def stackchan_duo_play(game: str = "trivial", robot: str = "A", rounds: int = 3) -> str:
        """Juega con la persona, que está delante de los robots.
        game: "trivial" (Claudia hace preguntas frikis, Claude da pistas malas y la persona
        contesta de viva voz a Claudia) o "piedra" (piedra, papel o tijera: la persona enseña
        la mano a la cámara de robot, A = Claude o B = Claudia, y los dos reaccionan).
        rounds: preguntas o rondas, 1-5. Tarda de uno a tres minutos y devuelve el resultado.
        Por voz: «Claudia, jugamos al trivial» / «Claude, piedra, papel o tijera»."""
        key = normalize(game)
        if key.startswith("trivia"):
            return safe(lambda: games.trivial(rounds))
        if key.startswith(("piedra", "papel", "tijera")):
            return safe(lambda: games.rps(robot, rounds))
        return "❌ game: trivial o piedra"
