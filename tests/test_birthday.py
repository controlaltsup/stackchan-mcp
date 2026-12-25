import threading
from datetime import datetime
from types import SimpleNamespace

import pytest

from mcp_server import birthday as bd
from mcp_server import duo as duo_mod
from mcp_server import duo_seek
from mcp_server import morning as morning_mod
from mcp_server import navidad as nav_mod
from mcp_server.birthday import parse_birthday
from mcp_server.navidad import CAROLS, SONGS, parse_tune
from mcp_server.voice_commands import Heard

# A made-up date: the real one must never be in this repository.


@pytest.fixture
def world(tmp_path, monkeypatch):
    """An autopilot with fake robots and a clock set by hand."""
    w = SimpleNamespace(now=datetime(2031, 11, 19, 9, 0), did=[], said=[], face=False, reply="🎭 ok")

    class Clock(datetime):
        @classmethod
        def now(cls, tz=None):
            return w.now
    monkeypatch.setenv("STACKCHAN_BIRTHDAY", "19 de noviembre")
    monkeypatch.delenv("STACKCHAN_AGENDA_ICS", raising=False)
    monkeypatch.delenv("STACKCHAN_WEATHER_PLACE", raising=False)
    monkeypatch.setattr(duo_mod, "seconds_idle", lambda: 999.0)
    for mod in (duo_mod, bd, morning_mod):
        monkeypatch.setattr(mod, "person_busy", lambda *a: False)
        monkeypatch.setattr(mod, "voice_log", lambda *a: None)
    monkeypatch.setattr(morning_mod, "datetime", Clock)
    monkeypatch.setattr(morning_mod, "date", SimpleNamespace(today=lambda: w.now.date()))
    monkeypatch.setattr(morning_mod, "fetch_random_headline", lambda url: None)
    monkeypatch.setattr(morning_mod.time, "localtime", lambda *a: w.now.timetuple())
    monkeypatch.setattr(duo_seek, "check_opencv", lambda: None)
    monkeypatch.setattr(duo_seek, "seek_person", lambda *a: (10.0, 30.0) if w.face else None)

    fake = SimpleNamespace(lock=threading.Lock(), look_x={"A": 0.0, "B": 0.0}, look_y=25.0, last_op="",
                           clients={"A": None, "B": None}, glides=[],
                           config=SimpleNamespace(http_probe_timeout=1.0))
    fake.client = lambda robot: SimpleNamespace(base_url="", request=lambda *a, **k: 1 / 0)
    fake.glide = lambda *a: fake.glides.append(a)

    def tool(name):
        def run(**kw):
            assert not fake.lock.locked()  # the real tools take it themselves
            w.did.append(name)
            if name == "dialogue":
                w.said.append([line["text"] for line in kw["lines"]])
                return w.reply
            return "ok"
        return run
    auto = duo_mod.Autopilot(fake, {n: tool(n) for n in ("dialogue", "dance", "lights")})
    auto.quiet = (23, 8)
    auto.instance_lock = duo_mod.AutopilotLock(str(tmp_path / "lease.json"))
    auto.robots_busy = lambda: False
    auto.morning.state_file = str(tmp_path / "m.json")
    auto.air.state_file = str(tmp_path / "a.json")
    monkeypatch.setattr(auto.morning, "_confirm_face", lambda robot: True)
    auto.birthday.state_file = str(tmp_path / "c.json")
    auto.birthday.clock = lambda: w.now
    auto.birthday.sing = lambda: w.did.append("song")

    def tick(at=None):
        if at:
            w.now = at
        auto.birthday.next_look = auto.morning.next_seek = 0.0
        w.did.clear()
        w.said.clear()
        auto._daily_tick()
        return list(w.did)
    w.auto, w.tick = auto, tick
    return w


PARTY = ["dialogue", "song", "dialogue", "dance", "dialogue", "lights"]


def test_parse():
    assert parse_birthday("1 de enero") == (1, 1)
    assert parse_birthday(" 29 de Febrero ") == (29, 2)
    for bad in ("", "31 de abril", "2/5", "hoy"):
        assert parse_birthday(bad) is None


def test_date_from_its_own_file(tmp_path, monkeypatch):
    monkeypatch.setenv("STACKCHAN_BIRTHDAY", "")
    file = tmp_path / ".env.cumple"
    monkeypatch.setattr(bd, "ENV_FILE", file)
    assert bd.read_birthday() is None
    file.write_text('STACKCHAN_BIRTHDAY="3 de marzo"\n')
    assert bd.read_birthday() == (3, 3)


def test_nothing_on_other_days(world):
    world.face = True
    for day in (datetime(2031, 11, 18, 15), datetime(2031, 11, 20, 21), datetime(2031, 12, 19, 21)):
        assert world.tick(day) == []


def test_party_goes_just_before_good_morning_and_once(world):
    assert world.tick() == []  # nobody there
    world.face = True
    assert world.tick() == [*PARTY, "dialogue"]
    assert any("cumpleaños" in t for t in world.said[0]) and "Buenos días" in world.said[-1][0]
    assert world.tick() == [] == world.tick(datetime(2031, 11, 19, 21))
    assert world.tick(datetime(2032, 11, 19, 15)) == PARTY  # and next year again


def test_pc_switched_on_in_the_afternoon(world):
    world.face = True
    assert world.tick(datetime(2031, 11, 19, 17)) == PARTY
    assert world.auto.duo.glides


def test_not_seen_then_seen(world):
    assert world.tick(datetime(2031, 11, 19, 19, 50)) == []
    assert world.tick(datetime(2031, 11, 19, 20, 5)) == ["dialogue", "song"]
    assert world.tick(datetime(2031, 11, 19, 20, 15)) == []
    world.face = True
    assert world.tick(datetime(2031, 11, 19, 21)) == PARTY


def test_without_camera(world, monkeypatch):
    def missing():
        raise RuntimeError("Falta OpenCV")
    monkeypatch.setattr(duo_seek, "check_opencv", missing)
    assert world.tick(datetime(2031, 11, 19, 15)) == []
    assert world.tick(datetime(2031, 11, 19, 20, 5)) == ["dialogue", "song"]
    world.auto.birthday.notice("B")
    assert world.tick() == PARTY


def test_quiet_hours(world):
    world.face = True
    for hour, minute in ((7, 59), (22, 56), (23, 30), (0, 5)):
        assert world.tick(datetime(2031, 11, 19, hour, minute)) == []


def test_spoken_order_brings_the_party(world, monkeypatch):
    world.now = datetime(2031, 11, 19, 16)
    world.auto.voice.poll = lambda: Heard("B", "voice", "Claudia, hola")
    monkeypatch.setattr(world.auto, "run_order", lambda order, mic: "saludo")
    assert world.auto._voice_tick()
    assert world.tick() == PARTY


def test_failure_is_tried_again_but_not_forever(world):
    world.face, world.reply = True, "❌ Error: sin red"
    at = datetime(2031, 11, 19, 16)
    assert [world.tick(at) for _ in range(4)] == [["dialogue"]] * 3 + [[]]


def test_cut_short_comes_back(world):
    world.face, world.reply = True, "🎭 Diálogo terminado:\n(diálogo del modo automático cortado: ...)"
    assert world.tick(datetime(2031, 11, 19, 16)) == ["dialogue"]
    world.reply = "🎭 ok"
    assert world.tick() == PARTY


def test_a_failed_song_does_not_stop_the_party(world):
    world.face = True
    world.auto.birthday.sing = lambda: 1 / 0
    assert world.tick(datetime(2031, 11, 19, 16)) == [p for p in PARTY if p != "song"]


def test_scene_time_limit_starts_again(world):
    lock = world.auto.instance_lock
    assert lock.try_acquire("escena: x")
    data = lock._read()
    lock._write({**data, "scene_since": data["scene_since"] - 200})
    world.auto._new_scene()
    assert lock.in_scene() and lock._read()["scene_since"] >= data["scene_since"]


def test_song_is_not_a_carol():
    assert "cumple" in SONGS and "cumple" not in CAROLS
    for words, tune in SONGS["cumple"].phrases:
        assert words and parse_tune(tune, SONGS["cumple"].transpose)
    assert nav_mod.Navidad._order("cumple") in {"AB", "BA"}
