import threading
from datetime import datetime, timedelta
from types import SimpleNamespace

import pytest

from mcp_server import duo as duo_mod
from mcp_server import weather_offer as mod
from mcp_server.weather_offer import WeatherOffer, describe, in_work_hours, parse_place

FRIDAY = datetime(2027, 1, 1, 15, 30)


def hourly(day=FRIDAY, code=3, temp=10.0, rain=10, gusts=20):
    start = day.replace(hour=0, minute=0)
    times = [(start + timedelta(hours=h)).strftime("%Y-%m-%dT%H:00") for h in range(48)]
    return {"time": times, "weather_code": [code] * 48, "temperature_2m": [temp] * 48,
            "precipitation_probability": [rain] * 48, "wind_gusts_10m": [gusts] * 48}


class Clock(datetime):
    fixed = FRIDAY

    @classmethod
    def now(cls, tz=None):
        return cls.fixed


class FakeAuto:
    def __init__(self, answers):
        self.answers, self.said, self.asked = list(answers), [], []
        self.duo = SimpleNamespace(led=lambda *a: None)
        self.idle = True

    def mic_idle(self, robot):
        return self.idle

    def ask_quietly(self, robot, text):
        self.asked.append(text)

    def wait_answer(self, robot):
        return self.answers.pop(0)

    def _speak(self, robot, text, mood=""):
        self.said.append(text)


@pytest.fixture
def offer(tmp_path, monkeypatch):
    monkeypatch.setenv("STACKCHAN_WEATHER_ASK_PLACE", "Lugo: 43.01, -7.56")
    monkeypatch.setattr(mod, "ENV_FILE", tmp_path / ".env.tiempo")
    monkeypatch.setattr(mod, "datetime", Clock)
    monkeypatch.setattr(mod, "voice_log", lambda *a: None)
    monkeypatch.setattr(mod, "forecast", lambda place, now: ["Hoy, sol.", "Mañana, lluvia."])
    return lambda *answers: WeatherOffer(FakeAuto(answers), duo_mod.parse_titular_answer, str(tmp_path / "s.json"))


def test_place():
    assert parse_place("Lugo: 43.0, -7.6") == ("Lugo", "43.0, -7.6")
    assert parse_place("Lugo, España") == ("Lugo", "Lugo, España")
    assert parse_place("43.0,-7.6") == ("", "43.0,-7.6")
    assert parse_place("") == ("", "")


def test_place_from_its_own_file(offer, tmp_path, monkeypatch):
    monkeypatch.delenv("STACKCHAN_WEATHER_ASK_PLACE")
    (tmp_path / ".env.tiempo").write_text('STACKCHAN_WEATHER_ASK_PLACE="Logroño: 1.5, 2"\n', encoding="utf-8")
    o = offer()
    assert (o.name, o.place) == ("Logroño", "1.5, 2")


def test_work_hours():
    at = lambda d, h, m: in_work_hours(datetime(2027, 1, d, h, m))  # noqa: E731
    assert at(4, 8, 0) and at(4, 17, 29) and not at(4, 17, 30) and not at(4, 7, 59)
    assert at(1, 14, 59) and not at(1, 15, 0)
    assert not at(2, 12, 0) and not at(3, 12, 0)


def test_describe_uses_only_what_is_left_of_today():
    data = hourly(temp=12.0)
    data["weather_code"][9], data["temperature_2m"][9] = 65, 3.0  # this morning: gone
    data["weather_code"][30], data["temperature_2m"][30] = 61, 15.0
    data["wind_gusts_10m"][31] = 70
    assert describe(data, FRIDAY) == [
        "Hoy, cielo cubierto, unos 12 grados.",
        "Mañana, lluvia suave, entre 12 y 15 grados. Llévate el paraguas. Y ojo, que sopla mucho viento."]
    assert describe(data, FRIDAY.replace(hour=23))[0].startswith("Lo que queda de hoy, ")


def test_yes_tells_both_days_and_only_once(offer):
    o = offer("Sí, sí.")
    assert o.due()
    o.play("A")
    assert "Lugo" in o.auto.asked[0]
    assert o.auto.said == ["Hoy, sol.", "Mañana, lluvia."]
    assert not o.due() and not offer().due()  # nor the other server


def test_no_and_unclear(offer):
    o = offer("No, no.")
    o.play("A")
    assert o.auto.said == ["Vale, nada de tiempo."] and not o.due()
    o = offer("patata frita con huevo", "otra cosa rara distinta")
    o.play("B")
    assert len(o.auto.asked) == 2 and "No te he entendido" in o.auto.said[0]


def test_nobody_answers_one_more_try(offer, monkeypatch):
    o = offer("", "")
    o.play("A")
    assert not o.auto.said and not offer().due()
    monkeypatch.setattr(mod, "RETRY_S", 0.0)  # an hour later
    o = offer("")
    assert o.due()
    o.play("A")
    assert not offer().due()


def test_not_due(offer, monkeypatch):
    for when in (datetime(2027, 1, 4, 12, 0), datetime(2027, 1, 2, 9, 59), datetime(2027, 1, 2, 22, 0)):
        monkeypatch.setattr(Clock, "fixed", when)
        assert not offer().due()
    monkeypatch.setattr(Clock, "fixed", datetime(2027, 1, 2, 10, 0))
    assert offer().due()
    monkeypatch.delenv("STACKCHAN_WEATHER_ASK_PLACE")
    monkeypatch.delenv("STACKCHAN_WEATHER_PLACE", raising=False)
    assert not offer().due()


def test_no_forecast_or_busy_mic_does_not_ask(offer, monkeypatch):
    o = offer()
    o.auto.idle = False
    o.play("A")
    assert not o.auto.asked and not o.due() and offer().due()
    monkeypatch.setattr(mod, "forecast", lambda *a: 1 / 0)
    o = offer()
    o.play("A")
    assert not o.auto.asked and not o.due() and offer().due()


def test_autopilot_plays_it(tmp_path, monkeypatch):
    monkeypatch.setattr(duo_mod, "seconds_idle", lambda: 999.0)
    fake = SimpleNamespace(config=SimpleNamespace(http_probe_timeout=1), clients={"A": None, "B": None}, lock=threading.Lock())
    monkeypatch.setenv("STACKCHAN_VOICE_COMMANDS", "0")
    auto = duo_mod.Autopilot(fake, {})
    auto.quiet = None
    auto.instance_lock = duo_mod.AutopilotLock(str(tmp_path / "lease.json"))
    auto.robots_busy = lambda *a, **k: False
    auto.air.sample = lambda: None
    played = []
    for other in (auto.birthday, auto.air, auto.morning):
        monkeypatch.setattr(other, "due", lambda: False)
    monkeypatch.setattr(auto.weather, "due", lambda: True)
    monkeypatch.setattr(auto.weather, "play", lambda: played.append(1) or "tiempo")
    assert auto._daily_tick() and played and auto.last.endswith("tiempo")
