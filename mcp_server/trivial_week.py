"""Did this week's new trivial questions arrive? (person asked 25-dic)

Claude adds questions to trivial_extra.json every Monday morning. Every time the
server starts, and then every hour, this checks that it was done. If not, it
adds the next ones itself from trivial_reserva.json, questions that Claude wrote
beforehand, because this program cannot make them up.
"""

from __future__ import annotations

import json
import os
import threading
from collections.abc import Callable
from datetime import datetime
from pathlib import Path
from typing import Any

from .games import EXTRA_FILE, load_extra
from .joke_week import expected_week

RESERVE_FILE = EXTRA_FILE.with_name("trivial_reserva.json")
WEEKLY_COUNT = 15
FIRST_CHECK_S = 60.0
RECHECK_S = 3600.0


def _read(path: Path) -> dict[str, Any]:
    """The file as it is; {} if it does not exist. A broken one raises."""
    if not path.exists():
        return {}
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or not isinstance(data.get("preguntas", []), list):
        raise ValueError(f"{path.name} no tiene el formato esperado")
    return data


def check(now: datetime, extra: Path = EXTRA_FILE, reserve: Path = RESERVE_FILE) -> str:
    """Add questions from the reserve if this week's are missing; what happened."""
    data = _read(extra)  # if it is broken, better to say so than to overwrite it
    updated = str(data.get("actualizado") or "")
    if updated >= expected_week(now):
        return f"trivial: preguntas de la semana al día ({updated})"
    items = data.get("preguntas", [])
    have = {item.get("q") for item in items if isinstance(item, dict)}
    usable = {question.q for question in load_extra(reserve)}
    new = [item for item in _read(reserve).get("preguntas", [])
           if isinstance(item, dict) and item.get("q") in usable - have][:WEEKLY_COUNT]
    if not new:
        return "trivial: faltan las preguntas de la semana y la reserva está vacía; pídeselas a Claude"
    data = {**data, "actualizado": now.strftime("%Y-%m-%d"), "preguntas": [*items, *new]}
    # Both servers may do this at once: they write the same, each in one go.
    tmp = extra.with_name(f"{extra.name}.{os.getpid()}.tmp")
    tmp.write_text(json.dumps(data, ensure_ascii=False, indent=1), encoding="utf-8")
    os.replace(tmp, extra)
    return f"trivial: faltaban las preguntas de la semana; añadidas {len(new)} de la reserva"


def start(log: Callable[[str], None]) -> None:
    def loop() -> None:
        pause, last = threading.Event(), ""
        pause.wait(FIRST_CHECK_S)
        while True:  # goes on for ever: the PC may stay on into the next week
            try:
                text = check(datetime.now())
            except Exception as exc:
                text = f"trivial: no se pudieron comprobar las preguntas de la semana ({exc})"
            if text != last:
                log(text)
                last = text
            pause.wait(RECHECK_S)
    threading.Thread(target=loop, name="trivial-week", daemon=True).start()
