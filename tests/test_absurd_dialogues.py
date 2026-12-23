"""Checks for the absurd dialogues and the order in which they are told."""

import random
from types import SimpleNamespace

from mcp_server import duo
from mcp_server.absurd_dialogues import ABSURD_DIALOGUES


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


def test_autopilot_tells_week_and_absurd_first(monkeypatch):
    week = [[("A", "Hola de esta semana.", ""), ("B", "Hola.", "")]]
    monkeypatch.setattr(duo, "load_weekly_dialogues", lambda: list(week))
    monkeypatch.setattr(duo, "_dialogue_bag", [])
    monkeypatch.setattr(duo, "_last_scene", [])
    random.seed(1)
    total = len(week) + len(ABSURD_DIALOGUES) + len(duo.AUTO_DIALOGUES)
    told = [duo.next_dialogue() for _ in range(total)]
    new = week + ABSURD_DIALOGUES
    assert all(scene in new for scene in told[:len(new)])
    assert all(scene in told for scene in new + duo.AUTO_DIALOGUES)


def test_joke_order_tells_absurd_first():
    fake = SimpleNamespace(joke_bag=[])
    told = [duo.Autopilot.next_joke(fake) for _ in range(len(ABSURD_DIALOGUES))]
    assert all(scene in told for scene in ABSURD_DIALOGUES)
