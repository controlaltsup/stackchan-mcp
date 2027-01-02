"""Checks for the absurd dialogues and the order in which they are told."""

import json
from types import SimpleNamespace

from mcp_server import duo
from mcp_server.absurd_dialogues import ABSURD_DIALOGUES
from mcp_server.joke_week import WeekJokes


def test_format_and_no_repeats():
    old = {text for scene in duo.AUTO_DIALOGUES for _, text, _ in scene}
    firsts = set()
    for scene in ABSURD_DIALOGUES:
        assert 2 <= len(scene) <= 5
        for robot, text, mood in scene:
            assert robot in ("A", "B") and mood in duo.MOODS
            assert 0 < len(text) <= 90
        assert all(a[0] != b[0] for a, b in zip(scene, scene[1:]))  # they take turns
        assert scene[0][1] not in old | firsts
        firsts.add(scene[0][1])


WEEK = [[("A", f"Nueva {n} de esta semana.", ""), ("B", "Hola.", "")] for n in range(3)]


def use_week(monkeypatch, tmp_path, week):
    """week is a list the test can change, as if the file were replaced."""
    path = tmp_path / "semana.json"

    def write(name):
        path.write_text(json.dumps({"semana": name, "dialogos": week}), encoding="utf-8")
    write("2026-12-28")
    logs = []
    jokes = WeekJokes(lambda: list(week), logs.append, path, tmp_path / "contadas.json")
    monkeypatch.setattr(duo, "week_jokes", jokes)
    monkeypatch.setattr(duo, "_dialogue_bag", [])
    monkeypatch.setattr(duo, "_last_scene", [])
    monkeypatch.setattr(duo, "_week_turn", True)
    return jokes, logs, write


def tell():
    scene = duo.next_dialogue()
    duo.week_jokes.played(scene, "🎭 Diálogo terminado:")
    return scene


def test_autopilot_alternates_week_and_fixed(monkeypatch, tmp_path):
    use_week(monkeypatch, tmp_path, list(WEEK))
    told = [tell() for _ in range(6)]
    assert sorted(told[::2]) == sorted(WEEK)
    assert all(scene in ABSURD_DIALOGUES for scene in told[1::2])
    fixed = ABSURD_DIALOGUES + duo.AUTO_DIALOGUES
    rest = told[1::2] + [tell() for _ in range(len(fixed) - 3)]
    assert all(scene in rest for scene in fixed)  # none repeated, none missing


def test_new_week_is_told_without_a_restart(monkeypatch, tmp_path):
    week = list(WEEK)
    _, _, write = use_week(monkeypatch, tmp_path, week)
    for _ in range(8):
        tell()
    new = [("B", "Recién llegada.", ""), ("A", "Hola.", "")]
    week[:] = [new]
    write("2027-01-04")
    assert new in [tell(), tell()]


def test_joke_on_request_is_a_new_one_first(monkeypatch, tmp_path):
    use_week(monkeypatch, tmp_path, list(WEEK))
    fake = SimpleNamespace(joke_bag=[], tools={"dialogue": lambda **kw: "🎭 Diálogo terminado:"})
    told = []
    for _ in range(3 + len(ABSURD_DIALOGUES)):
        told.append(duo.Autopilot.next_joke(fake))
        duo.Autopilot._play_lines(fake, told[-1], "B")  # roles may be swapped
    assert sorted(told[:3]) == sorted(WEEK)
    assert all(scene in told[3:] for scene in ABSURD_DIALOGUES)
