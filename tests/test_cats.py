import contextlib
import threading
import time
from types import SimpleNamespace

import requests

from mcp_server import cats
from mcp_server.cats import Cat, CatWatch, Sighting, looks_same

NAMES = {"A": "Claudio", "B": "Claudia"}


class FakeResponse:
    def __init__(self, data):
        self.status_code = 200
        self._data = data

    def json(self):
        return self._data


class FakeClient:
    base_url = "http://robot"

    def __init__(self):
        self.status = {"mic_state": "idle"}
        self.sd = {}
        self.calls = []

    def playback_status(self, timeout=None):
        if isinstance(self.status, Exception):
            raise self.status
        return self.status

    def request(self, method, url, timeout=None):
        return FakeResponse(self.sd.get(url.removeprefix(self.base_url), {}))

    def start_camera_session(self, ms):
        self.calls.append("start")
        return {"success": True}

    def stop_camera_session(self):
        self.calls.append("stop")

    def snapshot_once(self, *, preview=True, camera_session=False):
        self.calls.append("photo" if preview else "peek")
        return b"jpeg", 4


class FakeDuo:
    def __init__(self):
        self.lock = threading.Lock()
        self.config = SimpleNamespace(http_probe_timeout=3.0)
        self.clients = {"A": FakeClient(), "B": FakeClient()}
        self.look_x = {"A": 0.0, "B": 0.0}
        self.look_y = 25.0
        self.pos = {"A": (0.0, 25.0), "B": (0.0, 25.0)}
        self.glides = []

    def client(self, robot):
        return self.clients[robot]

    def other(self, robot):
        return "B" if robot == "A" else "A"

    def position(self, robot):
        return self.pos[robot] or (0.0, 25.0)

    def glide(self, robot, x, y, dps):
        self.glides.append((robot, x, y))
        self.pos[robot] = (x, y)


class FakeDetector:
    def __init__(self, scores):
        self.scores = list(scores)

    def detect(self, jpeg):
        return Cat(self.scores.pop(0) if self.scores else 0.0, (0.6, 0.4, 0.3, 0.3))


def watch(tmp_path, monkeypatch, scores):
    monkeypatch.setattr(cats.time, "sleep", lambda s: None)
    duo = FakeDuo()
    said = []

    def dialogue(lines, look_at_each_other):
        assert not duo.lock.locked()  # the real one takes duo.lock itself
        said.extend(lines)
        return "ok"

    detector = FakeDetector(scores)
    return CatWatch(duo, dialogue, NAMES, detector=lambda: detector, folder=tmp_path / "gatos"), duo, said


def test_cat_is_photographed_and_greeted(tmp_path, monkeypatch):
    w, duo, said = watch(tmp_path, monkeypatch, [0.8, 0.9])
    seen = w.glance()
    assert seen is not None and seen.robot == "A" and seen.cat.score == 0.9
    assert duo.clients["A"].calls[-1] == "stop"  # the camera is off before they talk
    assert not duo.lock.locked()
    w.celebrate(seen)
    assert len(w.photos()) == 1
    assert said[0]["robot"] == "A" and "{" not in "".join(line["text"] for line in said)
    assert duo.glides[0][1] < 0  # cat on the right of the photo: turn that way (yaw down)
    assert duo.glides[-1] == ("A", 0.0, 25.0)
    assert w.next_look > time.monotonic() + 60  # cooldown


def test_one_doubtful_photo_is_not_a_cat(tmp_path, monkeypatch):
    w, duo, _ = watch(tmp_path, monkeypatch, [0.8, 0.1])
    assert w.glance() is None
    assert duo.clients["A"].calls[-1] == "stop"
    assert w.photos() == []


def test_robots_take_turns_and_busy_ones_are_left_alone(tmp_path, monkeypatch):
    w, duo, _ = watch(tmp_path, monkeypatch, [])
    a, b = duo.clients["A"], duo.clients["B"]
    a.sd["/sd/status"] = {"playing": True}  # the camera would stop the music
    assert w.glance() is None and w.glance() is None
    assert a.calls == [] and b.calls[0] == "start"
    for status in ({"mic_state": "recording"}, {"playing": True}, {"sleep_mode": True}, {"booth_mode": True}):
        a.sd, a.status = {}, status
        w.next_robot = "A"
        assert w.glance() is None
        assert a.calls == []


def test_offline_robot_waits(tmp_path, monkeypatch):
    w, duo, _ = watch(tmp_path, monkeypatch, [])
    duo.clients["A"].status = requests.ConnectionError("off")
    assert w.glance() is None
    assert w.offline_until["A"] > time.monotonic() + 60
    assert not w.patrol_due()
    assert not duo.lock.locked()


def test_missing_opencv_is_reported_and_not_retried_at_once(tmp_path, monkeypatch):
    w, duo, _ = watch(tmp_path, monkeypatch, [])

    def broken():
        raise RuntimeError("Falta OpenCV")

    w.make_detector = broken
    assert w.glance() is None
    assert "Falta OpenCV" in w.describe()
    assert w.next_look > time.monotonic() + 300
    assert not duo.lock.locked()


def test_glance_never_waits_for_the_robots(tmp_path, monkeypatch):
    w, duo, _ = watch(tmp_path, monkeypatch, [0.9, 0.9])
    with duo.lock:
        assert w.glance() is None
    assert duo.clients["A"].calls == []


def test_switch_is_kept_and_shared(tmp_path, monkeypatch):
    w, _, _ = watch(tmp_path, monkeypatch, [])
    assert w.enabled()
    w.set_enabled(False)
    other, _, _ = watch(tmp_path, monkeypatch, [])
    assert not other.enabled() and not other.due()


def test_sleeping_cat_is_greeted_once(tmp_path, monkeypatch):
    np = __import__("pytest").importorskip("numpy")
    w, _, _ = watch(tmp_path, monkeypatch, [])
    patch = np.random.default_rng(1).integers(0, 255, (24, 24)).astype("uint8")
    box, elsewhere = (0.5, 0.5, 0.3, 0.3), (0.1, 0.5, 0.3, 0.3)

    def sighting(where, picture=patch, robot="A"):
        return Sighting(robot, Cat(0.9, where, picture), b"", 0.0, 25.0)

    assert not w.already_met(sighting(box))
    assert w.already_met(sighting(elsewhere))  # the head moved, not the cat
    assert not w.already_met(sighting(box, 255 - patch))  # new pose
    assert not w.already_met(sighting(box, robot="B"))
    assert not looks_same(Cat(1, box), Cat(1, box, patch))


def test_patrol_finds_cat_and_returns_home(tmp_path, monkeypatch):
    w, duo, said = watch(tmp_path, monkeypatch, [0.1, 0.8, 0.8, 0.2])
    text = w.patrol_scene("B")
    assert "vio un gato" in text and said[0]["robot"] == "B"
    assert all(10 <= y <= 80 and abs(x) <= 70 for _, x, y in duo.glides)
    assert duo.glides[-1] == ("B", 0.0, 25.0)
    w2, duo2, said2 = watch(tmp_path, monkeypatch, [])
    assert "ningún gato" in w2.patrol_scene("A")
    assert not said2 and duo2.glides[-1] == ("A", 0.0, 25.0)


def test_photos_stay_out_of_the_repository(monkeypatch):
    monkeypatch.delenv("STACKCHAN_CAT_DIR", raising=False)
    assert not cats.photo_dir().is_relative_to(cats.ROOT)


def test_greetings_do_not_repeat(tmp_path, monkeypatch):
    w, _, _ = watch(tmp_path, monkeypatch, [])
    firsts = {w.greeting("A")[0]["text"] for _ in cats.GREETINGS}
    assert len(firsts) == len(cats.GREETINGS)


def test_autopilot_greets_a_cat_between_scenes(tmp_path, monkeypatch):
    from mcp_server import duo as duo_mod
    w, _, said = watch(tmp_path, monkeypatch, [0.9, 0.9])
    auto = duo_mod.Autopilot.__new__(duo_mod.Autopilot)
    auto.cats, auto.voice, auto.quiet, auto.paused_until, auto.last = w, None, None, 0.0, ""
    auto.instance_lock = SimpleNamespace(try_acquire=lambda phase: True)
    auto.rest_faces = lambda: None
    monkeypatch.setattr(duo_mod, "seconds_idle", lambda: 999.0)
    monkeypatch.setattr(duo_mod, "person_busy", lambda: False)
    monkeypatch.setattr(duo_mod, "autopilot_context", contextlib.nullcontext)
    assert not auto._cat_tick()  # not time yet
    w.next_look = 0.0
    assert auto._cat_tick()
    assert said and "vio un gato" in auto.last
    assert not auto._cat_tick()
