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
            "precipitation_probability": [rain] * 48, "wind_gusts_10m": [gusts] * 48,
            "is_day": [int(9 <= h % 24 < 18) for h in range(48)]}


class Clock(datetime):
    fixed = FRIDAY

    @classmethod
    def now(cls, tz=None):
        return cls.fixed


class FakeAuto:
    def __init__(self, answers):
        self.answers, self.said, self.asked = list(answers), [], []
        self.duo = SimpleNamespace(led=lambda *a: None, client=lambda r: SimpleNamespace(base_url="http://x"))
        self.idle = True

    def mic_idle(self, robot):
        return self.idle

    def ask_quietly(self, robot, text):
        self.asked.append(text)

    def wait_answer(self, robot):
        return self.answers.pop(0)

    def _make_ahead(self, robot, text):
        pass

    def _speak(self, robot, text, mood=""):
        self.said.append(text)


@pytest.fixture
def offer(tmp_path, monkeypatch):
    monkeypatch.setenv("STACKCHAN_WEATHER_ASK_PLACE", "Lugo: 43.01, -7.56")
    monkeypatch.setattr(mod, "ENV_FILE", tmp_path / ".env.tiempo")
    monkeypatch.setattr(mod, "datetime", Clock)
    monkeypatch.setattr(mod, "voice_log", lambda *a: None)
    monkeypatch.setattr(mod, "forecast", lambda place, now: [("Hoy, sol.", "sol_hoy"), ("Mañana, lluvia.", "lluvia_manana")])
    monkeypatch.setattr(mod.time, "sleep", lambda s: None)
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
    assert at(8, 14, 59) and not at(8, 15, 0)
    assert not at(2, 12, 0) and not at(3, 12, 0)
    assert not at(1, 12, 0) and not at(6, 12, 0)  # holidays


def test_holidays_of_2027():
    days = [datetime(2027, 1, 1) + timedelta(days=n) for n in range(365)]
    assert [(d.month, d.day) for d in days if mod.is_holiday(d.date()) and d.weekday() < 5] == [
        (1, 1), (1, 6), (2, 9), (3, 19), (3, 25), (3, 26), (5, 17), (6, 24), (10, 12), (11, 1), (12, 6), (12, 8)]


def test_describe_uses_only_what_is_left_of_today():
    data = hourly(temp=12.0)
    data["weather_code"][9], data["temperature_2m"][9] = 65, 3.0  # this morning: gone
    data["weather_code"][30] = 61
    data["temperature_2m"][30:38] = [15.0] * 8
    data["wind_gusts_10m"][31] = 70
    assert describe(data, FRIDAY) == [
        ("Hoy, cielo cubierto, unos 12 grados.", "nube_hoy"),
        ("Mañana, lluvia suave, entre 12 y 15 grados, con 13 de media. Llévate el paraguas. Y ojo, que sopla mucho viento.",
         "lluvia_manana")]
    assert describe(data, FRIDAY.replace(hour=23))[0][0].startswith("Lo que queda de hoy, ")


def test_every_code_has_its_icon():
    for code in mod.weather.SKY:
        for day in (0, 1):
            icon = mod.icon_for([(code, 10.0, 0, 0, day)])
            for when in ("hoy", "manana") if day else ("hoy",):
                clip = (mod.ICON_DIR / f"{icon}_{when}.mjpg").read_bytes()
                assert clip.count(b"\xff\xd8\xff") == 8 and clip.endswith(b"\xff\xd9")
    names = {c: mod.icon_for([(c, 10.0, 0, 0, 1)]) for c in (0, 2, 3, 45, 53, 63, 75, 81, 86, 95)}
    assert list(names.values()) == ["sol", "sol_nube", "nube", "niebla", "llovizna", "lluvia", "nieve",
                                    "chubascos", "nieve", "tormenta"]
    assert mod.icon_for([(0, 10.0, 0, 0, 0)]) == "luna" and mod.icon_for([(1, 10.0, 0, 80, 1)]) == "viento"


def test_icon_comes_before_its_text_and_waits_for_the_mic(offer, monkeypatch):
    o = offer("Sí, sí.")
    order, busy = [], [1]

    def send(url, clip, fps, loops):
        if busy:
            busy.pop()
            raise mod.video.VideoError("busy")
        order.append("icon")
        return {"duration_ms": 3000}
    monkeypatch.setattr(mod.video, "send", send)
    o.auto._speak = lambda robot, text, mood="": order.append(text)
    assert "2 de 2" in o.play("A")
    assert order == ["icon", "Hoy, sol.", "icon", "Mañana, lluvia."]


def test_yes_tells_both_days_and_only_once(offer, monkeypatch):
    def no_screen(*a):
        raise OSError("old firmware")
    monkeypatch.setattr(mod.video, "send", no_screen)  # told all the same
    o = offer("Sí, sí.")
    assert o.due()
    o.play("A")
    assert "Lugo" in o.auto.asked[0]
    assert o.auto.said == ["Hoy, sol.", "Mañana, lluvia."]
    assert not o.due() and not offer().due()  # nor the other server


def test_no_and_unclear(offer):
    o = offer("No, no.")
    o.play("A")
    assert o.auto.said == ["Vale, otro rato."] and not o.due()
    o = offer("patata frita con huevo", "otra cosa rara distinta")
    o.play("B")
    assert len(o.auto.asked) == 2 and "No te he entendido" in o.auto.said[0]


def test_asks_again_every_hour_until_told(offer, monkeypatch):
    for answers in (("",), ("No, no.",), ("patata frita con huevo", "otra cosa rara distinta"), ("",)):
        o = offer(*answers)
        monkeypatch.setattr(mod, "RETRY_S", 0.0)  # an hour later
        assert o.due()
        o.play("A")
        assert "Hoy, sol." not in o.auto.said
        monkeypatch.setattr(mod, "RETRY_S", 3600.0)
        assert not offer().due()
    assert "4 veces" in offer().describe()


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


def test_once_told_not_again_until_tomorrow(offer, monkeypatch):
    monkeypatch.setattr(mod, "RETRY_S", 0.0)
    offer("Sí, sí.").play("A")
    assert not offer().due()  # not even after a restart or by the other server

    class Tomorrow(mod.date):
        @classmethod
        def today(cls):
            return super().today() + timedelta(days=1)
    monkeypatch.setattr(mod, "date", Tomorrow)
    assert offer().due()


# ---- MeteoGalicia ---------------------------------------------------------------

def galicia(monkeypatch, sky, wind=306, rain=None, day="2027-01-01"):
    """Answers like the real ones; `sky`: code by hour of the two days."""
    first = datetime.fromisoformat(day)
    hours = [{"dataPredicion": (first + timedelta(hours=h)).strftime("%Y-%m-%dT%H:00:00"),
              "icoCeo": sky(h), "icoVento": wind, "tMedia": 10 + h // 24} for h in range(48)]
    asked = []

    def get(url, params, timeout):
        asked.append((url.rsplit("/", 1)[1], params.get("idConc")))
        if "Horaria" in url:
            data = {"predHoraria": {"listaPredDiaHoraria": [
                {"dia": d, "listaPredHora": hours[d * 24:d * 24 + 24]} for d in (0, 1)]}}
        elif rain is None:
            raise mod.weather.requests.ConnectionError("down")
        else:
            data = {"predConcello": {"listaPredDiaConcello": [
                {"dataPredicion": hours[d * 24]["dataPredicion"], "pchoiva": rain} for d in (0, 1)]}}
        return SimpleNamespace(json=lambda: data, raise_for_status=lambda: None)
    monkeypatch.setattr(mod.weather.requests, "get", get)
    return asked


def test_meteogalicia_first(offer, monkeypatch, tmp_path):
    (tmp_path / ".env.tiempo").write_text("STACKCHAN_WEATHER_METEOGALICIA=27028\n", encoding="utf-8")
    asked = galicia(monkeypatch, lambda h: 211 if h == 22 else 205 if h < 24 else 108)
    o = offer("Sí, sí.")
    assert o.play("A").endswith("de MeteoGalicia") and ("jsonPredHorariaConcellos.action", "27028") in asked
    assert o.auto.said == ["Hoy, lluvia, unos 10 grados. Llévate el paraguas.",
                           "Mañana, chubascos, unos 11 grados. Llévate el paraguas."]


def test_meteogalicia_rain_chance_wind_and_missing_values(monkeypatch):
    galicia(monkeypatch, lambda h: 201 if h < 24 else -9999, wind=322, rain={"manha": 5, "tarde": -9999, "noite": 60})
    days = describe(mod.weather.meteogalicia_hourly("27028"), FRIDAY)
    assert days[0] == ("Hoy, cielo despejado, unos 10 grados. Llévate el paraguas. Y ojo, que sopla mucho viento.",
                       "viento_hoy")
    assert days[1][0].startswith("Mañana, unos 11 grados.")


def test_meteogalicia_down_uses_open_meteo(offer, monkeypatch):
    monkeypatch.setenv("STACKCHAN_WEATHER_METEOGALICIA", "27028")
    for answer in ({}, {"predHoraria": {"listaPredDiaHoraria": []}}):
        monkeypatch.setattr(mod.weather.requests, "get", lambda *a, answer=answer, **k: SimpleNamespace(
            json=lambda: answer, raise_for_status=lambda: None))
        o = offer()
        assert o.read()[0][0] == "Hoy, sol." and o.source == "Open-Meteo"


def test_every_meteogalicia_code_has_a_phrase():
    assert sorted(mod.weather.METEOGALICIA_SKY) == list(range(1, 26))
    assert set(mod.weather.METEOGALICIA_SKY.values()) <= set(mod.weather.SKY)
    assert [mod.weather.meteogalicia_wind(c) for c in (-9999, 299, 301, 308, 309, 316, 317, 324, 325, 332)] == [
        None, 0, 15, 15, 30, 30, 60, 60, 80, 80]


# ---- the spoken order -------------------------------------------------------------

def test_order_tells_only_that_day_without_asking(offer, monkeypatch):
    icons = []
    monkeypatch.setattr(WeatherOffer, "show_icon", lambda self, robot, icon: icons.append(icon) or True)
    for day, said in (("hoy", ["Hoy, sol."]), ("manana", ["Mañana, lluvia."]), ("los dos", ["Hoy, sol.", "Mañana, lluvia."])):
        o = offer()
        o.tell("B", day)
        assert o.auto.said == said and not o.auto.asked
        assert o._load()["told"]  # not offered again today
    assert icons == ["sol_hoy", "lluvia_manana", "sol_hoy", "lluvia_manana"]


def test_order_without_forecast_or_for_another_day(offer, monkeypatch):
    o = offer()
    o.tell("A", "otro")
    assert "hoy y el de mañana" in o.auto.said[0]

    def down(place, now):
        raise OSError("down")
    monkeypatch.setattr(mod, "forecast", down)
    o.tell("A", "hoy")
    assert "no consigo" in o.auto.said[1] and not o._load().get("told")
