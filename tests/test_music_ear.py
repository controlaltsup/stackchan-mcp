import io
import math
import random
import struct
import threading
import wave
from types import SimpleNamespace

import pytest

from mcp_server import duo as duo_mod
from mcp_server import music_ear, voice_commands
from mcp_server.music_ear import MusicDetector, MusicEar

NAMES = {"A": "Claudio", "B": "Claudia"}


def wav(samples):
    buf = io.BytesIO()
    with wave.open(buf, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(16000)
        w.writeframes(struct.pack(f"<{len(samples)}h", *(int(max(-1, min(1, s)) * 32767) for s in samples)))
    return buf.getvalue()


def melody(seconds):
    """Plucked chords, quiet as a robot's mic hears them."""
    notes, out = (262, 330, 392, 523, 440, 349, 392, 330), []
    for i in range(int(seconds * 16000)):
        n, t = divmod(i, 4000)
        f = notes[n % len(notes)]
        out.append(0.015 * math.exp(-t / 3000) * sum(math.sin(2 * math.pi * f * k * i / 16000) / k
                                                     for k in (1, 1.5, 2, 3, 4)))
    return out


def test_the_model_tells_music_from_noise_and_silence():
    pytest.importorskip("onnxruntime")
    detector = MusicDetector()
    rng = random.Random(1)  # noqa: S311
    assert detector.score(wav(melody(8))) > 0.45
    assert detector.score(wav([rng.gauss(0, 0.01) for _ in range(128000)])) < 0.2
    assert detector.score(wav([0.0] * 128000)) == 0.0
    assert detector.score(wav(melody(2))) is None  # too short to tell


class FakeRobot:
    base_url = "http://robot"

    def __init__(self):
        self.ready, self.playing, self.sd = False, False, False
        self.ambient = 204  # what GET /audio/ambient answers; None = unreachable

    def audio_status(self, timeout=None):
        return {"ready": self.ready, "source": "voice"}

    def playback_status(self, timeout=None):
        return {"mic_state": "recording" if not self.ready else "idle", "playing": self.playing}

    def request(self, method, url, timeout=None):
        if url.endswith("/audio/ambient"):
            if self.ambient is None:
                raise OSError("off")
            self.asked = getattr(self, "asked", 0) + 1
            return SimpleNamespace(status_code=self.ambient, content=wav([0.0] * 1600))
        return SimpleNamespace(status_code=200, json=lambda: {"playing": self.sd})

    def get_audio(self):
        self.ready = False
        return wav([0.0] * 1600)


class Setup:
    def __init__(self, tmp_path, monkeypatch):
        self.now, self.score, self.said, self.dances, self.inbox = 1000.0, 0.9, "la la la", [], []
        monkeypatch.setenv("STACKCHAN_DUO_AUTO_QUIET", "")
        clock = SimpleNamespace(monotonic=lambda: self.now, time=lambda: self.now,
                                strftime=lambda f: "12:00", localtime=__import__("time").localtime)
        for mod in (duo_mod, music_ear, voice_commands):
            monkeypatch.setattr(mod, "time", clock)
        monkeypatch.setattr(duo_mod, "person_busy", lambda *a, **k: False)
        monkeypatch.setattr(duo_mod, "append_event", self.inbox.append)
        monkeypatch.setattr(duo_mod, "voice_log", lambda *a: None)
        monkeypatch.setattr(voice_commands, "voice_log", lambda *a: None)
        monkeypatch.setattr(music_ear, "voice_log", lambda *a: None)
        self.robots = {"A": FakeRobot(), "B": FakeRobot()}
        duo = SimpleNamespace(config=SimpleNamespace(http_probe_timeout=3.0), clients=self.robots, last_op="",
                              lock=threading.Lock(), client=self.robots.__getitem__, face=lambda r, f: None,
                              send_own_colour=lambda r: None, forget_own_colour=lambda r: None)
        self.result = "💃 Baile terminado"
        self.auto = duo_mod.Autopilot(duo, {"dance": self.dance})
        self.auto.instance_lock = SimpleNamespace(try_acquire=lambda phase="": True)
        self.auto.humor = SimpleNamespace(rest_face=lambda r: "", petted=lambda: None, talked=lambda r: None, company=lambda: None,
                                          observe=lambda r, status: None)
        self.ear = MusicEar(duo, NAMES, lambda: SimpleNamespace(score=lambda data: self.score),
                            tmp_path / "musica.json")
        self.auto.hear_music(self.ear)
        self.auto.voice.transcribe = lambda path: self.said
        self.auto.voice.audio_dir = tmp_path

    def dance(self, **kw):
        self.now += 35
        self.dances.append(kw)
        return self.result

    def hear(self, robot="B"):
        """One fresh recording of `robot` goes through the autopilot. True = something was done."""
        self.auto.voice.need_reset = False
        self.now += 9
        self.robots[robot].ready = False
        self.auto._voice_tick()
        self.now += 1
        self.robots[robot].ready = True
        return self.auto._voice_tick()


    def tick(self, seconds):
        """Time goes by with nothing recorded. True = they did something."""
        done = False
        for _ in range(int(seconds)):
            self.now += 1
            done = self.auto._voice_tick() or done
        return done


@pytest.fixture
def s(tmp_path, monkeypatch):
    return Setup(tmp_path, monkeypatch)


def test_clear_music_makes_them_dance_without_beeps(s):
    assert s.hear() is True
    assert s.dances[0]["sound"] is False and s.dances[0]["style"] in duo_mod.RANDOM_DANCES
    assert s.inbox == []


def test_talking_does_not(s):
    s.score = 0.1
    assert s.hear() is False and s.dances == [] and len(s.inbox) == 1


def test_doubtful_music_needs_two_recordings(s):
    s.score = 0.4
    assert s.hear() is False
    assert s.hear("A") is True
    s.ear.last_music, s.ear.danced = 0.0, 0
    assert s.hear() is False
    s.now += 200  # too long after the first one
    assert s.hear() is False


def test_three_dances_then_a_rest(s):
    assert [s.hear() for _ in range(5)] == [True, True, True, False, False]
    s.now += 600
    assert s.hear() is True


def test_stopping_a_dance_gives_a_rest(s):
    s.result = "⏹ Baile parado desde /status"
    assert s.hear() is True
    assert s.hear() is False and len(s.dances) == 1


def test_a_dance_that_breaks_off_is_tried_again_soon(s):
    s.result = "❌ Error: el robot B no responde"
    assert s.hear() is True
    assert s.hear() is False
    s.now += 60
    assert s.hear() is True


def test_an_order_wins_over_the_music(s, monkeypatch):
    s.said, orders = "Claudio, silencio", []
    monkeypatch.setattr(s.auto, "run_order", lambda order, mic: orders.append(order.command) or "ok")
    assert s.hear() is True
    assert orders == ["silencio"] and s.dances == []


@pytest.mark.parametrize("what", ["silencio", "radio", "sd", "off", "noche"])
def test_when_they_must_not_dance(s, what, monkeypatch):
    if what == "silencio":
        s.auto.paused_until = s.now + 1000
    elif what == "radio":
        s.robots["A"].playing = True
    elif what == "sd":
        s.robots["A"].sd = True
    elif what == "off":
        s.ear.set_enabled(False)
    else:
        monkeypatch.setattr(s.auto, "in_quiet_hours", lambda: True)
    assert s.hear() is False and s.dances == []


def test_without_the_model_orders_still_work(tmp_path, monkeypatch):
    def broken():
        raise RuntimeError("sin modelo")
    s = Setup(tmp_path, monkeypatch)
    ear = MusicEar(s.auto.duo, NAMES, broken, tmp_path / "musica.json")
    s.auto.hear_music(ear)
    assert s.hear() is False and s.dances == [] and "sin modelo" in ear.describe()


def test_quiet_music_is_found_by_asking(s):
    assert s.tick(20) is False and s.robots["A"].asked > 0  # a quiet room
    s.robots["B"].ambient = 200
    assert s.tick(12) is True and s.dances and s.inbox == []


def test_quiet_talk_is_asked_less_often(s):
    s.score = 0.0
    for robot in s.robots.values():
        robot.ambient = 200
    assert s.tick(60) is False
    assert s.robots["A"].asked + s.robots["B"].asked <= 5


def test_the_robots_own_voices_are_not_asked_for(s):
    s.robots["A"].ambient = s.robots["B"].ambient = 200
    s.auto.voice.pause()  # a scene has just ended
    assert s.tick(6) is False
    assert s.tick(3) is True


def test_old_firmware_and_unreachable_robots_are_left_alone(s):
    s.robots["A"].ambient, s.robots["B"].ambient = 404, None
    assert s.tick(100) is False and s.robots["A"].asked == 1


def test_radio_on_a_robot_does_not_make_them_ask_all_the_time(s):
    s.robots["A"].playing, s.robots["B"].ambient = True, 200
    assert s.tick(60) is False and s.robots["B"].asked <= 2


def off(timeout=None):
    raise OSError("off")


def test_the_other_robot_dances_if_one_is_off(s, monkeypatch):
    s.robots["B"].ambient = 200
    monkeypatch.setattr(s.robots["A"], "playback_status", off)
    assert s.tick(120) is True


def test_no_robot_answering_does_not_slow_down_the_orders(s, monkeypatch):
    s.robots["B"].ambient = 200
    for robot in ("A", "B"):
        monkeypatch.setattr(s.robots[robot], "playback_status", off)
    assert s.tick(120) is False and s.robots["B"].asked <= 3


def test_another_server_holds_the_robots(s):
    s.auto.instance_lock = SimpleNamespace(try_acquire=lambda phase="": False)
    s.robots["A"].ambient = s.robots["B"].ambient = 200
    assert s.tick(120) is False and s.robots["A"].asked + s.robots["B"].asked <= 3
