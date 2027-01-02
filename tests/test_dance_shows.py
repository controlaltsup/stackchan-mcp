"""The written choreographies (dance_shows.py) and when dances may beep."""
import math
import threading
from datetime import datetime

import pytest

from mcp_server import duo as duo_mod
from mcp_server.dance_shows import SHOW_TEXTS, SHOWS, beeps_allowed
from mcp_server.dances import CENTRE, DancePlayer
from mcp_server.duo import CHOREOGRAPHIES, Y_MAX, Y_MIN, parse_led_spec
from mcp_server.stackchan_config import VALID_FACES


@pytest.mark.parametrize("name", SHOWS)
def test_scenes_are_smooth_joined_and_in_range(name):
    assert 15 <= sum(s.seconds for s in SHOWS[name]) <= 40
    for scene in SHOWS[name]:
        points = [scene.targets(i * 0.01) for i in range(int(scene.seconds * 100) + 2)]
        for robot in ("A", "B"):
            path = [p[robot] for p in points]
            assert math.dist(path[0], CENTRE) < 1e-6 and math.dist(path[-1], CENTRE) < 1e-6
            assert max(math.dist(a, b) for a, b in zip(path, path[1:])) / 0.01 <= 37  # never brusque
            assert all(Y_MIN <= y <= Y_MAX for _, y in path)


@pytest.mark.parametrize("name", SHOWS)
def test_every_show_has_lights_and_beeps_that_do_not_overlap(name):
    cues = [(scene, cue) for scene in SHOWS[name] for cue in scene.cues]
    for robot in ("A", "B"):
        mine = [cue for _, cue in cues if cue.robot == robot]
        assert any(c.notes for c in mine) and any(c.light for c in mine)
    for scene, cue in cues:
        assert cue.at < scene.seconds
        assert not cue.light or any(parse_led_spec(cue.light))
        assert not cue.face or cue.face in VALID_FACES
        assert sum(s for _, s in cue.notes) <= 2  # short WAVs: the robot downloads them while it dances
    for scene in SHOWS[name]:
        for robot in ("A", "B"):
            ends = 0.0
            for cue in sorted((c for c in scene.cues if c.robot == robot and c.notes), key=lambda c: c.at):
                assert cue.at >= ends
                ends = cue.at + sum(s for _, s in cue.notes)


def test_all_cues_are_played_in_order():
    class FakeDuo:
        pos = {"A": CENTRE, "B": CENTRE}

        def both(self, jobs):
            return {r: fn() or {"success": True} for r, fn in jobs.items()}

        def glide(self, robot, x, y):
            pass

        def _move(self, robot, x, y, speed):
            self.pos[robot] = (x, y)

    clock = [0.0]
    done = []
    scene = SHOWS["cohete"][0]
    with pytest.MonkeyPatch.context() as mp:
        mp.setattr("mcp_server.dances.time.monotonic", lambda: clock[0])
        DancePlayer(FakeDuo(), None, wait=lambda s: clock.__setitem__(0, clock[0] + max(s, 0.001))).show([scene], done.append)
    assert sorted(done, key=id) == sorted(scene.cues, key=id)
    assert [c.at for c in done] == sorted(c.at for c in done)


@pytest.mark.parametrize("took", [0.02, 0.17, 0.24, 0.6])
def test_slow_robots_keep_the_rhythm_but_never_turn_fast(took):
    """Each command takes `took` seconds, as with the real robots (about 0.15-0.25)."""
    clock, sent = [0.0], {"A": [], "B": []}

    class SlowDuo:
        pos = {"A": CENTRE, "B": CENTRE}

        def both(self, jobs):
            out = {r: fn() or {"success": True} for r, fn in jobs.items()}
            clock[0] += took
            return out

        def glide(self, robot, x, y):
            pass

        def _move(self, robot, x, y, speed):
            self.pos[robot] = (x, y)
            sent[robot].append((clock[0], x, y))

    with pytest.MonkeyPatch.context() as mp:
        mp.setattr("mcp_server.dances.time.monotonic", lambda: clock[0])
        DancePlayer(SlowDuo(), None, wait=lambda s: clock.__setitem__(0, clock[0] + s)).show(SHOWS["cohete"], lambda cue: None)
    seconds = SHOWS["cohete"][0].seconds
    assert clock[0] <= seconds * 1.05 + 1 or took > 0.5
    for path in sent.values():
        for (t0, *a), (t1, *b) in zip(path, path[1:]):
            assert math.dist(a, b) <= min(30 * (t1 - t0), 7.5) + 1e-6


@pytest.mark.parametrize("when, allowed", [
    (datetime(2027, 1, 4, 7, 59), False),   # Monday, still night
    (datetime(2027, 1, 4, 8, 0), False),    # working
    (datetime(2027, 1, 4, 17, 29), False),
    (datetime(2027, 1, 4, 17, 30), True),
    (datetime(2027, 1, 4, 22, 59), True),
    (datetime(2027, 1, 4, 23, 0), False),
    (datetime(2027, 1, 8, 15, 0), True),    # Friday afternoon
    (datetime(2027, 1, 6, 11, 0), True),    # holiday
    (datetime(2027, 1, 9, 11, 0), True),    # Saturday
    (datetime(2027, 1, 9, 3, 0), False),
])
def test_when_dances_may_beep(when, allowed):
    assert beeps_allowed(when) is allowed


def test_a_dance_keeps_quiet_then_but_other_sounds_do_not(monkeypatch):
    sent = []
    duo = object.__new__(duo_mod.Duo)
    duo.config = type("C", (), {"transport": "direct", "audio_serve_port": 1, "mac_ip": "x"})()
    duo.lock = threading.Lock()
    duo.tone_file = lambda notes, gain: "x.wav"
    duo.client = lambda robot: type("Robot", (), {"play": lambda self, url: sent.append(url) or {"success": True}})()
    monkeypatch.setattr(duo_mod, "start_audio_server", lambda port: None)
    monkeypatch.setattr(duo_mod, "beeps_allowed", lambda: False)
    duo.dancing = True
    assert duo.play_fx("A", [(880, 0.1)])["success"] and not sent
    duo.dancing = False
    duo.play_fx("A", [(880, 0.1)])
    monkeypatch.setattr(duo_mod, "beeps_allowed", lambda: True)
    duo.dancing = True
    duo.play_fx("A", [(880, 0.1)])
    assert len(sent) == 2


def test_the_shows_are_choreographies():
    assert set(SHOWS) == set(SHOW_TEXTS) <= set(CHOREOGRAPHIES)
