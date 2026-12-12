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
    assert duo.Duo.name("Claude") == "A"
    assert duo.Duo.name(" claudia ") == "B"
    assert duo.Duo.name("a") == "A"
    assert duo.robot_label("A") == "Claude (A)"
    assert duo.robot_label("B") == "Claudia (B)"
