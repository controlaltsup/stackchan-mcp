import json
import time

from mcp_server import activity


def _fresh(tmp_path, monkeypatch):
    monkeypatch.setattr(activity, "ACTIVITY_FILE", str(tmp_path / "act.json"))
    monkeypatch.setattr(activity, "_last_activity", time.monotonic() - 1000)
    monkeypatch.setattr(activity, "_running", 0)


def test_other_server_busy_counts(tmp_path, monkeypatch):
    _fresh(tmp_path, monkeypatch)
    assert activity.seconds_idle() > 900
    # another stackchan server has a dialogue running
    (tmp_path / "act.json").write_text(json.dumps(
        {"last": time.time() - 50, "busy": {"99999": time.time() + 100}}))
    assert activity.seconds_idle() == 0.0
    assert activity.person_busy()


def test_other_server_recent_use_counts(tmp_path, monkeypatch):
    _fresh(tmp_path, monkeypatch)
    (tmp_path / "act.json").write_text(json.dumps({"last": time.time() - 5, "busy": {}}))
    assert 4 < activity.seconds_idle() < 7


def test_tool_in_use_marks_busy_until_end(tmp_path, monkeypatch):
    _fresh(tmp_path, monkeypatch)
    with activity.tool_in_use():
        data = json.loads((tmp_path / "act.json").read_text())
        assert data["busy"]
        assert activity.seconds_idle() == 0.0
    data = json.loads((tmp_path / "act.json").read_text())
    assert data["busy"] == {}
    assert activity.seconds_idle() < 2


def test_autopilot_calls_do_not_count(tmp_path, monkeypatch):
    _fresh(tmp_path, monkeypatch)
    with activity.autopilot_context():
        with activity.tool_in_use():
            assert not (tmp_path / "act.json").exists()
    assert activity.seconds_idle() > 900


def test_expired_busy_is_ignored(tmp_path, monkeypatch):
    _fresh(tmp_path, monkeypatch)
    (tmp_path / "act.json").write_text(json.dumps(
        {"last": time.time() - 400, "busy": {"1": time.time() - 1}}))
    assert activity.seconds_idle() > 300
