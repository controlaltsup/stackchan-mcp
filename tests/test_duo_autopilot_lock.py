import json
import os
import time

from mcp_server import duo
from mcp_server.duo import AutopilotLock


def test_first_server_takes_lease_and_second_waits(tmp_path):
    path = str(tmp_path / "lease.json")
    a = AutopilotLock(path)
    b = AutopilotLock(path)
    b.pid = a.pid + 1  # pretend to be another process
    assert a.try_acquire()
    original = duo._pid_alive
    duo._pid_alive = lambda pid: True
    try:
        assert not b.try_acquire()
        assert not b.held()
        assert b.holder()["pid"] == a.pid
    finally:
        duo._pid_alive = original


def test_stale_holder_loses_lease_and_steps_back(tmp_path):
    path = str(tmp_path / "lease.json")
    a = AutopilotLock(path, lease_s=60)
    b = AutopilotLock(path, lease_s=60)
    b.pid = a.pid + 1
    assert a.try_acquire("escena")
    with open(path, encoding="utf-8") as f:
        data = json.load(f)
    data["beat"] = time.time() - 120  # holder hung in a scene
    with open(path, "w", encoding="utf-8") as f:
        json.dump(data, f)
    original = duo._pid_alive
    duo._pid_alive = lambda pid: True
    try:
        assert b.try_acquire()
        assert not a.try_acquire()  # the hung one notices and waits
    finally:
        duo._pid_alive = original


def test_dead_holder_is_replaced_and_release_removes_own_lease(tmp_path):
    path = str(tmp_path / "lease.json")
    a = AutopilotLock(path)
    b = AutopilotLock(path)
    b.pid = a.pid + 1
    assert a.try_acquire()
    original = duo._pid_alive
    duo._pid_alive = lambda pid: False
    try:
        assert b.try_acquire()
    finally:
        duo._pid_alive = original
    a.release()  # not the holder any more: must not delete b's lease
    assert os.path.exists(path)
    b.release()
    assert not os.path.exists(path)


def test_pid_alive_for_this_process():
    assert duo._pid_alive(os.getpid())
    assert not duo._pid_alive(0)


def test_robot_names_are_accepted_and_shown():
    assert duo.Duo.name("David") == "A"
    assert duo.Duo.name("Claude") == duo.Duo.name("Claudio") == "A"  # its names until 25-dic
    assert duo.Duo.name(" claudia ") == "B"
    assert duo.Duo.name("a") == "A"
    assert duo.robot_label("A") == "David (A)"
    assert duo.robot_label("B") == "Leti (B)"


def test_frozen_holder_without_heartbeat_is_replaced(tmp_path):
    path = str(tmp_path / "lease.json")
    a = AutopilotLock(path)
    b = AutopilotLock(path)
    b.pid = a.pid + 1
    assert a.try_acquire("escena desde 19:29:26")
    with open(path, encoding="utf-8") as f:
        data = json.load(f)
    data["beat"] = time.time() - duo.AUTOPILOT_HEARTBEAT_STALE_S - 5  # whole process frozen
    with open(path, "w", encoding="utf-8") as f:
        json.dump(data, f)
    original = duo._pid_alive
    duo._pid_alive = lambda pid: True
    try:
        assert b.try_acquire()
        assert not a.heartbeat()  # it wakes up later and steps back
        assert not a.held()
    finally:
        duo._pid_alive = original


def test_long_scene_with_heartbeat_keeps_turn_until_lease(tmp_path):
    path = str(tmp_path / "lease.json")
    a = AutopilotLock(path, lease_s=600)
    b = AutopilotLock(path, lease_s=600)
    b.pid = a.pid + 1
    assert a.try_acquire("escena")
    assert a.heartbeat()
    original = duo._pid_alive
    duo._pid_alive = lambda pid: True
    try:
        assert not b.try_acquire()  # alive and beating: keeps the turn
        with open(path, encoding="utf-8") as f:
            data = json.load(f)
        data["scene_since"] = time.time() - 700  # stuck in one scene, still beating
        with open(path, "w", encoding="utf-8") as f:
            json.dump(data, f)
        assert b.try_acquire()
    finally:
        duo._pid_alive = original


def test_a_robot_gets_its_name_as_soon_as_it_answers(monkeypatch):
    # 25-dic: David said "Hola, soy Stack-chan" at start: the PC had not sent the name again.
    monkeypatch.setenv("STACKCHAN_VOICE_COMMANDS", "1")
    sent = []

    class Robot:
        def __init__(self, robot):
            self.robot = robot

        def set_led_own(self, r, g, b, name=""):
            sent.append((self.robot, name))
            return {"success": True, "own": "#0000ff"}

    d = duo.Duo.__new__(duo.Duo)
    d._own_sent = {}
    d.clients = {"A": Robot("A"), "B": Robot("B")}
    auto = duo.Autopilot.__new__(duo.Autopilot)
    auto.duo = d
    auto._offline_seen = {}
    auto.humor = type("H", (), {"observe": lambda self, robot, status: None})()
    auto.voice = type("V", (), {"offline_until": {"A": 0.0, "B": 0.0}})()
    for _ in range(3):  # asked every second, sent once
        auto._robot_seen("A", {})
        auto._robot_seen("B", {})
    assert sent == [("A", "David"), ("B", "Leti")]
    auto.voice.offline_until["A"] = 123.0  # it was switched off and is back
    auto._robot_seen("A", {})
    auto._robot_seen("A", {})
    assert sent[2:] == [("A", "David")]
