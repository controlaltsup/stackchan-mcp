"""The check of the weekly trivial questions made at every start."""

import json
from datetime import datetime

import pytest

from mcp_server.trivial_week import WEEKLY_COUNT, check


def item(n):
    return {"q": f"¿Pregunta {n}?", "a": f"solucion{n}x", "ok": [f"solucion{n}x"], "hint": "Ni idea."}


def write(path, items, updated=""):
    path.write_text(json.dumps({"actualizado": updated, "preguntas": items}), encoding="utf-8")


def test_adds_from_the_reserve_only_when_missing(tmp_path):
    extra, reserve = tmp_path / "extra.json", tmp_path / "reserva.json"
    write(extra, [item(1)], "2026-12-25")
    write(reserve, [item(n) for n in range(1, 21)])
    before = extra.read_text(encoding="utf-8")
    assert "al día" in check(datetime(2026, 12, 26), extra, reserve)
    assert "al día" in check(datetime(2026, 12, 28, 9), extra, reserve)  # Monday, may still arrive
    assert extra.read_text(encoding="utf-8") == before
    assert "añadidas 15" in check(datetime(2026, 12, 28, 12), extra, reserve)
    data = json.loads(extra.read_text(encoding="utf-8"))
    assert data["actualizado"] == "2026-12-28" and data["preguntas"][0] == item(1)
    assert len({q["q"] for q in data["preguntas"]}) == len(data["preguntas"]) == 1 + WEEKLY_COUNT
    assert "al día" in check(datetime(2026, 12, 29), extra, reserve)     # only once a week
    assert "añadidas 4" in check(datetime(2027, 1, 5), extra, reserve)
    assert "vacía" in check(datetime(2027, 1, 12), extra, reserve)


def test_missing_file_is_created_and_a_broken_one_is_kept(tmp_path):
    extra, reserve = tmp_path / "extra.json", tmp_path / "reserva.json"
    write(reserve, [item(1)])
    assert "añadidas 1" in check(datetime(2026, 12, 29), extra, reserve)
    extra.write_text("{roto", encoding="utf-8")
    with pytest.raises(ValueError):
        check(datetime(2026, 12, 29), extra, reserve)
    assert extra.read_text(encoding="utf-8") == "{roto"
