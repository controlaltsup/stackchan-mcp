"""Stuffy air warning with the ENV Pro (BME688) gas sensor (person asked 23-dic).

The sensor gives a raw resistance: it falls when there are more gases in the
air (people breathing, cooking, cleaning products). It is not a CO2 meter and
has no absolute scale, so each reading is compared with the cleanest air of
the last 3 days in the same room. Humidity also lowers the resistance, so it
is compensated first.

Read from /status.json: cached values, it does not wake the robot up.

  STACKCHAN_AIR="1"            0 = no warnings
  STACKCHAN_AIR_WARN_PCT="50"  warn below this % of the clean-air reference
  STACKCHAN_AIR_EVERY_MIN="180" minutes between two warnings
"""

from __future__ import annotations

import json
import logging
import math
import os
import random
import statistics
import tempfile
import time
from collections import deque
from collections.abc import Callable
from typing import Any

from .stackchan_config import env_float
from .voice_commands import voice_log

logger = logging.getLogger("stackchan.air")

STATE_FILE = os.path.join(tempfile.gettempdir(), "stackchan_aire.json")
SAMPLE_S = 60.0
OFFLINE_RETRY_S = 300.0
STALE_S = 300.0            # older cached values are not used
WARMUP_S = 40 * 60.0       # the heater needs to settle after the robot is switched on
RECENT_S = 600.0           # "now" = median of the last 10 minutes
RECENT_MIN = 6             # ... with at least this many readings
BLOCK_S = 600.0            # the history keeps one median every 10 minutes
HISTORY_S = 3 * 24 * 3600.0
HISTORY_MIN = 36           # 6 h of readings before the first warning
CLEAR_MARGIN = 20.0        # "better now" this many points above the warning level
CLEAR_WITHIN_S = 2 * 3600.0

WARNINGS = (
    ("Uf... qué aire más cargado hay aquí. Me estoy mareando.", "Sí, sí. ¿Puedes abrir un poco la ventana?"),
    ("Mis circuitos necesitan aire fresco. Esto está muy cargado.", "Ventila un ratito, por favor. Con cinco minutos vale."),
    ("Ay, qué agobio. Aquí huele a cerrado.", "Pero si tú no tienes nariz. Aunque tiene razón: toca ventilar."),
)
CLEARS = ("¡Aaah! Ya se respira mejor. Puedes cerrar la ventana.",
          "¡Qué gusto de aire! Gracias por ventilar.")


def compensate(ohms: float, temperature: float, humidity: float) -> float:
    """Gas resistance without the effect of the water vapour in the air."""
    saturation = 6.112 * math.exp(17.62 * temperature / (243.12 + temperature))  # hPa
    grams = 216.7 * (humidity / 100.0 * saturation) / (273.15 + temperature)     # g/m3
    return ohms * math.exp(0.03 * grams)


def reference(history: list[list[float]]) -> float | None:
    """Clean air: 90th percentile of the history (not the top, which may be a glitch)."""
    if len(history) < HISTORY_MIN:
        return None
    values = sorted(v for _, v in history)
    return values[int(0.9 * (len(values) - 1))]


class AirWatch:
    def __init__(self, duo: Any, tools: dict[str, Callable[..., str]], state_file: str = STATE_FILE):
        self.duo = duo
        self.tools = tools
        self.state_file = state_file
        self.enabled = os.environ.get("STACKCHAN_AIR", "1").strip().lower() not in {"0", "false", "no"}
        self.warn_pct = min(75.0, max(10.0, env_float("STACKCHAN_AIR_WARN_PCT", 50.0)))
        self.every_s = max(15.0, env_float("STACKCHAN_AIR_EVERY_MIN", 180.0)) * 60
        self.recent: deque[tuple[float, float]] = deque(maxlen=60)
        self.next_sample = {"A": 0.0, "B": 0.0}  # monotonic
        self.not_before = 0.0  # monotonic
        self.scene: str | None = None  # "warn" / "clear": what should be said now

    def _load(self) -> dict:
        try:
            with open(self.state_file, encoding="utf-8") as f:
                data = json.load(f)
        except (OSError, ValueError):
            data = {}
        if not isinstance(data, dict):
            data = {}
        if not isinstance(data.get("history"), list):
            data["history"] = []
        return data

    def _save(self, data: dict) -> None:
        try:
            tmp = f"{self.state_file}.{os.getpid()}.tmp"
            with open(tmp, "w", encoding="utf-8") as f:
                json.dump(data, f)
            os.replace(tmp, self.state_file)
        except OSError as exc:
            logger.warning("Air: could not save the state: %s", exc)

    # ---- readings ----------------------------------------------------------

    def _read(self, robot: str) -> tuple[str, float | None]:
        """("ok", compensated ohms), or (why there is no value, None)."""
        client = self.duo.client(robot)
        data = client.request("get", f"{client.base_url}/status.json",
                              timeout=min(3.0, self.duo.config.http_probe_timeout)).json()
        env = (data.get("sensors") or {}).get("env3") or {}
        ohms, temp, hum = env.get("gas_ohm"), env.get("temperature"), env.get("humidity")
        if not env.get("present") or ohms is None:
            return "sin sensor de gases", None
        if temp is None or hum is None or ohms <= 0:
            return "lectura incompleta", None
        if max(env.get("age_s") or 0, env.get("gas_age_s") or 0) > STALE_S:
            return "lectura antigua", None
        if ((data.get("firmware") or {}).get("uptime_s") or 0) < WARMUP_S:
            return "calentando (40 min tras encender)", None
        return "ok", compensate(float(ohms), float(temp), float(hum))

    def sample(self) -> None:
        """Called all the time by the autopilot thread; reads once a minute."""
        if not self.enabled:
            return
        for robot in ("A", "B"):
            if time.monotonic() < self.next_sample[robot] or self.duo.clients.get(robot) is None:
                continue
            self.next_sample[robot] = time.monotonic() + SAMPLE_S
            try:
                why, value = self._read(robot)
            except Exception:  # noqa: BLE001 - off or unreachable
                self.next_sample[robot] = time.monotonic() + OFFLINE_RETRY_S
                continue
            if value is not None:
                self.add(robot, value, time.time())
                return
            if why == "sin sensor de gases":
                self.next_sample[robot] = time.monotonic() + OFFLINE_RETRY_S
            else:
                data = self._load()
                data["last"] = {"t": time.time(), "robot": robot, "why": why}
                self._save(data)

    def add(self, robot: str, value: float, now: float) -> None:
        """One valid reading: update the history and decide if there is something to say."""
        self.recent.append((now, value))
        fresh = [v for t, v in self.recent if 0 <= now - t <= RECENT_S]
        if len(fresh) < RECENT_MIN:
            self.scene = None
            return
        level = statistics.median(fresh)
        data = self._load()
        history = [h for h in data["history"] if 0 <= now - h[0] < HISTORY_S]
        if not history or now - history[-1][0] >= BLOCK_S:
            history.append([round(now), round(level)])
        data["history"] = history
        clean = reference(history)
        pct = None if clean is None else min(100.0, 100.0 * level / clean)
        data["last"] = {"t": now, "robot": robot, "pct": pct}
        warned = float(data.get("warned_at") or 0)
        self.scene = None
        if pct is not None:
            if pct < self.warn_pct:
                if now - warned >= self.every_s:
                    self.scene = "warn"
            elif (pct >= self.warn_pct + CLEAR_MARGIN and data.get("waiting_clear")):
                if now - warned <= CLEAR_WITHIN_S:
                    self.scene = "clear"
                else:
                    data["waiting_clear"] = False  # too late to say it
        self._save(data)

    # ---- the scene -----------------------------------------------------------

    def due(self) -> bool:
        return self.enabled and self.scene is not None and time.monotonic() >= self.not_before

    def postpone(self, seconds: float = 60.0) -> None:
        self.not_before = time.monotonic() + seconds

    def play(self, kind: str | None = None, robot: str | None = None) -> str:
        """Say it. With `kind` it is only a test and nothing is written down."""
        test = kind is not None
        kind = kind or self.scene
        data = self._load()
        last = data.get("last") or {}
        first = robot or last.get("robot") or "A"
        second = "B" if first == "A" else "A"
        if kind == "clear":
            lines = [{"robot": first, "text": random.choice(CLEARS), "mood": "contento"}]
        else:
            one, two = random.choice(WARNINGS)
            lines = [{"robot": first, "text": one, "mood": "mareado"},
                     {"robot": second, "text": two, "mood": "pensativo"}]
        self.postpone()
        result = self.tools["dialogue"](lines=lines)
        ok = not (result.startswith("❌") or "[❌" in result)
        if ok and not test:
            self.scene = None
            if kind == "warn":
                data["warned_at"] = time.time()
            data["waiting_clear"] = kind == "warn"
            self._save(data)
            pct = last.get("pct")
            voice_log(f"aire: {kind} ({pct:.0f} % del aire limpio)" if pct is not None else f"aire: {kind}")
        name = "aviso de aire cargado" if kind == "warn" else "el aire ya está mejor"
        return name if ok else f"{name} (falló: {result.splitlines()[0][:80]})"

    def describe(self) -> str:
        if not self.enabled:
            return "🌬️ Aviso de aire: apagado."
        data = self._load()
        last = data.get("last") or {}
        if not last or time.time() - float(last.get("t") or 0) > 900:
            return "🌬️ Aire: sin lecturas recientes (robot apagado, sin ENV Pro o modo automático parado)."
        if last.get("why"):
            return f"🌬️ Aire: {last['why']}."
        if last.get("pct") is None:
            hours = len(data["history"]) * BLOCK_S / 3600
            return f"🌬️ Aire: aprendiendo cómo es tu aire limpio ({hours:.1f} de {HISTORY_MIN * BLOCK_S / 3600:.0f} h)."
        return (f"🌬️ Aire: al {last['pct']:.0f} % del aire más limpio de los últimos 3 días "
                f"(avisan por debajo del {self.warn_pct:.0f} %).")
