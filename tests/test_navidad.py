import threading
import time
import wave
from concurrent.futures import ThreadPoolExecutor
from contextlib import nullcontext
from datetime import datetime, timedelta

import pytest

from mcp_server import duo as duo_mod
from mcp_server import navidad as nav_mod
from mcp_server.audio_processing import validate_playback_wav
from mcp_server.navidad import CAROLS, MIDNIGHT, Navidad, in_season, parse_tune, time_left_text
from mcp_server.stackchan_config import VALID_FACES
from mcp_server.voice_commands import parse_order

NIGHT = datetime(2026, 12, 31)


@pytest.fixture(autouse=True)
def files(tmp_path, monkeypatch):
    monkeypatch.setattr(nav_mod, "STATE_FILE", tmp_path / "navidad.json")
    monkeypatch.setattr(nav_mod, "AUDIO_DIR", tmp_path)
    monkeypatch.setattr(nav_mod, "voice_log", lambda message: None)


class FakeDuo:
    look_x = {"A": 0.0, "B": 0.0}
    look_y = 25.0
    voice = {"A": "a", "B": "b"}
    colour = {"A": (0, 0, 0), "B": (0, 0, 0)}

    def __init__(self):
        self.lock = threading.Lock()
        self.tts_pool = ThreadPoolExecutor(3)
        self.calls = []

    def both(self, jobs):
        return {k: fn() for k, fn in jobs.items()}

    def other(self, robot):
        return "B" if robot == "A" else "A"

    def mics_paused(self, robots):
        return nullcontext()

    def __getattr__(self, name):  # client, led, led_fx, face, move, gesture...
        return lambda *a, **kw: self.calls.append((name, *a))


def make(clock):
    duo, said, told = FakeDuo(), [], []

    def say(robot, text, wav_path=None):
        assert duo.lock.locked()
        said.append((time.monotonic(), robot, text))
        duo.calls.append(("say", robot, text))
        return "🗣️ ok"

    nav = Navidad(duo, say, lambda lines: told.append(lines), None,
                  clock=clock if callable(clock) else lambda: clock)
    return nav, duo, said, told


def test_season_ends_after_reyes():
    assert in_season(datetime(2026, 12, 23, 18, 0))
    assert in_season(datetime(2027, 1, 6, 23, 59, 59))
    assert not in_season(datetime(2027, 1, 7))
    assert not in_season(datetime(2027, 12, 24))
    nav, _, _, _ = make(datetime(2027, 1, 7, 9, 0))
    assert not nav.active() and "terminó" in nav.status() and nav.due() is None


def test_colours_always_own_ones(monkeypatch):
    # Person's rule (24-dic): Claudio blue and Claudia pink, also at Christmas.
    normal = {"A": (1, 2, 3), "B": (4, 5, 6)}
    monkeypatch.setattr(nav_mod, "in_season", lambda now=None: True)
    assert nav_mod.duo_colours(normal) == normal
    nav_mod.save_state(enabled=False)
    assert nav_mod.duo_colours(normal) == normal
    nav_mod.save_state(enabled=True)
    monkeypatch.setattr(nav_mod, "in_season", lambda now=None: False)
    assert nav_mod.duo_colours(normal) == normal


def test_quiet_hours_exception_only_on_new_years_eve():
    for now, is_open in ((NIGHT + timedelta(hours=22, minutes=59), False), (NIGHT + timedelta(hours=23), True),
                         (MIDNIGHT + timedelta(minutes=29), True), (MIDNIGHT + timedelta(minutes=30), False),
                         (datetime(2026, 12, 24, 23, 30), False), (datetime(2027, 1, 5, 23, 30), False)):
        assert make(now)[0].night_open() is is_open, now


def test_each_event_plays_once_and_in_order():
    at = {"now": NIGHT + timedelta(hours=19, minutes=59)}
    nav, _, _, told = make(lambda: at["now"])
    nav.midnight = lambda zero: "medianoche"
    nav.sing = lambda name: name
    played = []
    while at["now"] < MIDNIGHT + timedelta(minutes=40):
        key = nav.due()
        if key:
            nav.play_event(key)
            played.append(key)
        at["now"] += timedelta(seconds=10)
    assert played == ["aviso2000", "aviso2100", "aviso2200", "aviso2300", "aviso2330", "aviso2345", "aviso2355",
                      "medianoche", "villancico"]
    assert told[0][0]["text"] == "¡Atención! Faltan 4 horas para el año nuevo."
    assert told[3][0]["text"] == "¡Atención! Falta una hora para el año nuevo."


def test_missed_countdown_still_greets_and_defer():
    nav, _, _, _ = make(MIDNIGHT + timedelta(seconds=20))
    assert nav.due() == "felicitar"
    nav.defer()
    assert nav.due() is None
    nav.retry_at = 0
    nav_mod.save_state(enabled=False)
    assert nav.due() is None


def test_time_left():
    assert time_left_text(datetime(2026, 12, 23, 18)) == "Faltan 8 días para Nochevieja."
    assert time_left_text(datetime(2026, 12, 30, 23, 59)) == "Falta un día para Nochevieja."
    assert time_left_text(datetime(2026, 12, 31, 23, 30)) == "Faltan 30 minutos para el año nuevo."
    assert time_left_text(datetime(2026, 12, 31, 23, 59, 30)) == "Falta un minuto para el año nuevo."
    assert time_left_text(datetime(2027, 1, 1, 0, 5)) == "Faltan 5 días para el día de Reyes."
    assert time_left_text(datetime(2027, 1, 6, 12)) == "¡Hoy es el día de Reyes!"


@pytest.mark.parametrize("name", list(CAROLS))
def test_carol_clips_are_playable(name):
    carol = CAROLS[name]
    for text, tune in carol.phrases:
        assert text.count("|") == tune.count("|"), text
        parts = [parse_tune(part, carol.transpose) for part in tune.split("|")]
        notes = [note for part in parts for note in part]
        assert all(f == 0 or 280 < f < 1500 for f, _ in notes), text
        assert 2 < sum(b for _, b in notes) * 60 / carol.bpm < 15, text
    path, seconds = nav_mod.phrase_wav(parts, carol.bpm, [[0.5] * 24000] * len(parts))
    validate_playback_wav(path)
    with wave.open(str(path)) as w:
        assert w.getnframes() / w.getframerate() >= seconds


def test_sing_takes_turns_without_gaps_and_only_the_listener_moves():
    nav, duo, said, _ = make(datetime(2026, 12, 24, 12))
    slow_say = nav.say

    def say(*args):  # the robot takes 0.9 s to download each clip
        result = slow_say(*args)
        time.sleep(0.9)
        return result

    nav.say = say
    assert nav.sing("cascabel") == "villancico Cascabel de robots"
    assert [s[1] for s in said] == list("BABABAB")
    assert "«Cascabel de robots»" in said[1][2]
    beat = 60 / CAROLS["cascabel"].bpm
    for before, after in zip(said[2:], said[3:]):
        assert after[0] - before[0] == pytest.approx(8 * beat + nav_mod.PHRASE_GAP_S, abs=0.15)
    singing = None
    for call in duo.calls[:-6]:
        if call[0] == "say":
            singing = call[1]
        elif call[0] == "move":
            assert call[1] != singing
    assert not duo.lock.locked()


def test_every_carol_has_its_own_scene():
    nav, _, _, _ = make(datetime(2026, 12, 24, 12))
    assert list(nav_mod.SCENES) == list(nav_mod.SONGS)
    assert len({(s.steps, s.before, s.after) for s in nav_mod.SCENES.values()}) == len(nav_mod.SONGS)
    for name, scene in nav_mod.SCENES.items():
        turns = [part[0] for part in nav._parts(name)]
        assert all(a != b for a, b in zip(turns, turns[1:])), name  # always the other one next
        assert set(scene.faces) <= set(VALID_FACES)
        for group in scene.steps:
            assert all(abs(dx) <= 20 and abs(dy) <= 15 for dx, dy in group), name


def test_drum_sounds_under_the_tune():
    notes = [[(0.0, 4.0)]]
    path, _ = nav_mod.phrase_wav(notes, 60, [[]])
    assert max(map(abs, nav_mod.read_wav(path))) == 0
    path, _ = nav_mod.phrase_wav(notes, 60, [[]], "L:1 H:1 r:2")
    samples = nav_mod.read_wav(path)

    def loud(second):
        start = int((nav_mod.LEAD_S + second) * nav_mod.PCM_SAMPLE_RATE)
        return max(map(abs, samples[start:start + 2400]))
    assert loud(0) > 0.1 and loud(1) > 0.1 and loud(2) < 0.02 and loud(3) < 0.02


def test_clips_are_kept_only_with_their_voice(tmp_path):
    nav, _, _, _ = make(datetime(2026, 12, 24, 12))
    voice = nav_mod.write_wav([0.1] * 24000, "voz")
    text, tune = CAROLS["cascabel"].phrases[0]
    asked = []
    path, _ = nav._phrase("A", text, CAROLS["cascabel"], tune)
    assert path.name.startswith("navidad_")  # no TTS: not kept
    nav.voice_wav = lambda part, _voice: asked.append(part) or voice
    first = nav._phrase("A", text, CAROLS["cascabel"], tune)
    assert first == nav._phrase("A", text, CAROLS["cascabel"], tune) and len(asked) == 2
    assert first[0].name.startswith("villancico_")
    nav.clock = lambda: datetime(2027, 1, 7)
    nav._prepare_all()
    assert not list(tmp_path.glob("villancico_*"))


def test_midnight_keeps_to_the_clock(monkeypatch):
    monkeypatch.setattr(nav_mod, "STRIKE_S", 0.1)  # strokes in a hurry; the rest in real time
    zero, zero_mono = datetime.now() + timedelta(seconds=14), time.monotonic() + 14
    nav, _, said, _ = make(datetime.now)
    assert nav.midnight(zero) == "campanadas de Nochevieja (12 de 12)"
    count = next(s for s in said if s[2].startswith("10, 9"))
    strokes = [s for s in said if s[2].startswith("Campanada")]
    assert zero_mono - 12 < count[0] < zero_mono - 10
    assert [s[1] for s in strokes] == ["B", "A"] * 6
    assert all(-1.0 < s[0] - (zero_mono + i * 0.1) < 0.1 for i, s in enumerate(strokes))
    assert said[-1][2] == "¡Feliz 2027 a todos!"


def test_voice_orders():
    def order(text):
        o = parse_order(text)
        return None if o is None else (o.robot, o.command, o.arg)
    assert order("Claudio, canta un villancico") == ("A", "navidad", "")
    assert order("Chicos, cantad un villancico") == ("both", "navidad", "")
    assert order("Claudia, pon las luces de Navidad") == ("B", "navidad", "luces")
    assert order("Claudio, ¿cuánto falta para Nochevieja?") == ("A", "navidad", "falta")
    assert order("Claudia, feliz Navidad") == ("B", "navidad", "feliz")
    assert order("Claudia, feliz año nuevo") == ("B", "navidad", "feliz")
    assert order("¿cuánto falta?") is None
    assert order("feliz navidad") is None
    assert order("Claudio, baila") == ("A", "baila", "")
    assert order("Claudio, pon la luz roja") == ("A", "luz", "red")


def test_autopilot_hook_waits_for_free_robots_but_not_for_the_mics(monkeypatch):
    class Nav:
        key, deferred, played = "aviso2300", 0, ()

        def due(self):
            return self.key

        def defer(self):
            self.deferred += 1

        def play_event(self, key):
            self.played, self.key = (key,), None
            return key

    status = {"mic_state": "recording", "playing": True}
    client = type("C", (), {"playback_status": lambda self, timeout=None: status})()
    auto = object.__new__(duo_mod.Autopilot)
    auto.navidad = nav = Nav()
    auto.paused_until = 0.0
    auto.voice = None
    auto.duo = FakeDuo()
    auto.duo.client = lambda robot: client
    auto.duo.config = type("Cfg", (), {"http_probe_timeout": 1.0})()
    auto.instance_lock = type("L", (), {"try_acquire": lambda self, phase: True})()
    monkeypatch.setattr(duo_mod, "person_busy", lambda: False)
    assert auto._night_event() and nav.deferred == 1 and not nav.played
    status["playing"] = False
    assert auto.robots_busy()  # recording: busy for a normal scene
    assert auto._night_event() and nav.played == ("aviso2300",)
    assert not auto._night_event()
