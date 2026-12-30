import asyncio
import json
import os
import subprocess
import sys
import time
from pathlib import Path

import pytest

from mcp_server import claude_hooks, claude_state


@pytest.fixture(autouse=True)
def folder(tmp_path, monkeypatch):
    monkeypatch.setattr(claude_state, "STATE_DIR", tmp_path / "s")
    monkeypatch.setattr(claude_state, "_running", 0)
    return tmp_path


def put(name, **data):
    claude_state.write_state(name, data)


def working():
    return claude_state.read_state()["working"]


def test_nothing_yet():
    assert claude_state.read_state() == {"working": False, "robots": 0.0}


def test_a_tool_counts_until_a_while_after_it_ends(monkeypatch):
    with claude_state.tool_call():
        assert working()
    assert working()
    put(f"tool_{os.getpid()}.json", running=0, at=time.time() - 31, code=False)
    assert not working()
    put(f"tool_{os.getpid()}.json", running=1, at=time.time() - 200, code=False)
    assert working()
    put(f"tool_{os.getpid()}.json", running=1, at=time.time() - 400, code=False)
    assert not working()


def test_code_tab_says_itself_when_it_ends():
    put("code_x.json", working=True, at=time.time() - 100)
    assert working()
    put("code_x.json", working=True, at=time.time() - 300)  # interrupted
    assert not working()
    put("tool_1.json", running=0, at=time.time() - 2, code=True)
    put("code_x.json", working=False, at=time.time())
    assert not working()


def test_broken_and_old_files(folder):
    put("tool_1.json", running=1, at=time.time() - 90000)
    (folder / "s" / "tool_2.json").write_text("{nope")
    (folder / "s" / "tool_3.json").write_text("[]")
    assert not working()
    assert not (folder / "s" / "tool_1.json").exists()


class Robot:
    def __init__(self, fail=False):
        self.got, self.fail = [], fail

    def claude_state(self, body):
        self.got.append(body)
        if self.fail:
            raise OSError("off")


class Lease:
    ok = True

    def try_acquire(self, phase=""):
        return self.ok


def test_watch_tells_both_renews_and_ends(monkeypatch):
    a, b = Robot(), Robot(fail=True)
    state = {"working": False, "robots": 0.0}
    watch = claude_state.ClaudeWatch(lambda r: {"A": a, "B": b}[r], Lease(), lambda: state)
    watch.tick()
    assert a.got == []
    state.update(working=True, robots=time.time() + 1)
    watch.tick()
    watch.tick()
    assert a.got == [{"working": True, "seconds": 25, "seen": True}] and len(b.got) == 1
    watch.told_at -= 11
    watch.tick()
    assert a.got[-1] == {"working": True, "seconds": 25}
    state["working"] = False
    watch.tick()
    watch.tick()
    assert a.got[-1] == {"working": False, "done": True} and len(a.got) == 3
    assert len(b.got) == 1  # it did not answer: left alone for a minute


def test_only_one_server_tells_them():
    a = Robot()
    lease = Lease()
    lease.ok = False
    claude_state.ClaudeWatch(lambda r: a, lease, lambda: {"working": True, "robots": 0.0}).tick()
    assert a.got == []


def test_every_tool_call_is_seen():
    from mcp_server.server import WatchedMCP
    mcp = WatchedMCP("t")
    seen = []

    @mcp.tool()
    def ping() -> str:
        seen.append(working())
        return "pong"

    asyncio.run(mcp.call_tool("ping", {}))
    assert seen == [True]
    assert claude_state._running == 0


def test_hook_script(folder):
    script = Path(claude_state.__file__).with_name("claude_hook.py")
    env = {**os.environ, "TMPDIR": str(folder), "TEMP": str(folder), "TMP": str(folder)}

    def fire(text):
        out = subprocess.run([sys.executable, str(script)], input=text.encode(), env=env, capture_output=True)
        assert out.returncode == 0 and out.stdout == b"" and out.stderr == b""

    path = folder / "stackchan_claude" / "code_ab-1.json"
    fire(json.dumps({"hook_event_name": "UserPromptSubmit", "session_id": "../ab-1", "prompt": "secreto ñ"}))
    assert json.loads(path.read_text())["working"] is True and "secreto" not in path.read_text()
    fire(json.dumps({"hook_event_name": "Stop", "session_id": "ab-1"}))
    assert json.loads(path.read_text())["working"] is False
    fire("nonsense")


def test_hooks_are_added_once_and_removed_clean(folder, monkeypatch):
    path = folder / "home" / "settings.json"
    path.parent.mkdir()
    before = {"model": "x", "hooks": {"Stop": [{"hooks": [{"type": "command", "command": "beep"}]}]}}
    path.write_text(json.dumps(before), encoding="utf-8-sig")
    monkeypatch.setattr(claude_hooks, "SETTINGS", path)
    assert claude_hooks.main(["install"]) == 0
    assert claude_hooks.main(["install"]) == 0
    data = json.loads(path.read_text(encoding="utf-8"))
    assert set(data["hooks"]) == set(claude_hooks.EVENTS) and len(data["hooks"]["Stop"]) == 2
    assert data["hooks"]["Stop"][0] == before["hooks"]["Stop"][0]
    assert claude_hooks.main(["remove"]) == 0
    assert json.loads(path.read_text(encoding="utf-8")) == before


def test_hooks_leave_a_strange_file_alone(folder, monkeypatch):
    path = folder / "settings.json"
    path.write_text("{ // hola")
    monkeypatch.setattr(claude_hooks, "SETTINGS", path)
    assert claude_hooks.main(["install"]) == 1
    assert path.read_text() == "{ // hola"
