"""The check of the weekly jokes made at every start."""

import json
from datetime import datetime

from mcp_server.joke_week import JokeCheck, WeekJokes, expected_week, up_to_date


def write(path, week):
    path.write_text(json.dumps({"semana": week, "dialogos": [[["A", "Hola", ""], ["B", "Hola", ""]]]}), encoding="utf-8")


def test_expected_week():
    assert expected_week(datetime(2026, 12, 24, 14)) == "2026-12-21"
    assert expected_week(datetime(2026, 12, 28, 9)) == "2026-12-21"   # Monday, not written yet
    assert expected_week(datetime(2026, 12, 28, 12)) == "2026-12-28"
    assert expected_week(datetime(2027, 1, 3, 23)) == "2026-12-28"


def test_missing_or_broken_file_is_not_up_to_date(tmp_path):
    path = tmp_path / "semana.json"
    now = datetime(2026, 12, 24)
    assert not up_to_date(now, path)
    path.write_text("{", encoding="utf-8")
    assert not up_to_date(now, path)
    write(path, "2026-12-21")
    assert up_to_date(now, path)


def test_says_it_once_a_week_and_retries_if_not_heard(tmp_path):
    path, said, logs = tmp_path / "semana.json", [], []
    answers = ["😴 dormidos", "📣 dicho", "📣 dicho"]
    clock = [datetime(2026, 12, 29, 10)]
    active = [False]
    write(path, "2026-12-21")
    check = JokeCheck(lambda text: said.append(text) or answers[len(said) - 1], lambda: active[0], logs.append,
                      path, tmp_path / "estado.json", lambda: clock[0])
    assert not check.check() and not said   # another server is the active one
    active[0] = True
    check.check()                           # asleep: not heard
    check.check()                           # heard
    check.check()
    assert len(said) == 2 and len(logs) == 1
    write(path, "2026-12-28")
    assert check.check() and "al día" in logs[-1]
    clock[0] = datetime(2027, 1, 5, 10)
    check.check()
    assert len(said) == 3                   # a new week, a new notice


def test_notes_the_told_ones_and_warns_if_none(tmp_path):
    path, logs = tmp_path / "semana.json", []
    write(path, "2026-12-28")
    scene = [("A", "Hola", ""), ("B", "Hola", "")]
    clock = [datetime(2027, 1, 2, 10)]
    week = WeekJokes(lambda: [scene], logs.append, path, tmp_path / "contadas.json", lambda: clock[0])
    check = JokeCheck(lambda text: "", lambda: True, logs.append, path, tmp_path / "e.json", lambda: clock[0], week)
    assert "Contadas 0 de 1." in check.describe() and "⚠️" not in check.describe()
    clock[0] = datetime(2027, 1, 2, 13)
    assert "⚠️" in check.describe()
    week.played(scene, "🎭 Diálogo terminado:\nA: Hola  [❌ sin conexión]")
    week.played(scene, "🎭 Diálogo terminado:\nA: Hola\n(diálogo del modo automático cortado: la persona pidió algo)")
    assert week.pending() == [scene]
    week.played(scene, "🎭 Diálogo terminado:\nA: Hola\nB: Hola")
    assert not week.pending() and "contada (1 de 1)" in logs[-1]
    assert "Contadas 1 de 1, la última el 2027-01-02 13:00." in check.describe() and "⚠️" not in check.describe()
    week.played([("A", "Otra", ""), ("B", "Sí", "")], "🎭")
    assert logs[-1] == "broma fija contada: «Otra»"
    write(path, "2027-01-04")  # a new week starts from zero
    assert week.pending() == [scene]
