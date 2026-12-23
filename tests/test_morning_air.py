import time
from datetime import date, datetime
from types import SimpleNamespace

import pytest

from mcp_server import agenda, weather
from mcp_server import morning as morning_mod
from mcp_server.air_watch import HISTORY_MIN, WARMUP_S, AirWatch, compensate
from mcp_server.morning import Morning, agenda_text


def ics(*events):
    body = "\r\n".join("BEGIN:VEVENT\r\n" + e.strip().replace("\n", "\r\n") + "\r\nEND:VEVENT" for e in events)
    return f"BEGIN:VCALENDAR\r\nVERSION:2.0\r\n{body}\r\nEND:VCALENDAR\r\n"


def titles(text, day):
    return [e.title for e in agenda.events_on(text, day)]


@pytest.fixture
def madrid(monkeypatch):
    if not hasattr(time, "tzset"):
        pytest.skip("needs tzset")
    monkeypatch.setenv("TZ", "Europe/Madrid")
    time.tzset()
    yield
    monkeypatch.undo()
    time.tzset()


def test_agenda_single_and_time_zones(madrid):
    text = ics("UID:1\nDTSTART:20261223T083000Z\nDTEND:20261223T093000Z\nSUMMARY:Dentista\\, revisión",
               "UID:2\nDTSTART;TZID=America/New_York:20261223T190000\nSUMMARY:De madrugada",
               "UID:3\nDTSTART;TZID=\"Romance Standard Time\":20261223T170000\nSUMMARY:Llamada\n  con Ana",
               "UID:4\nDTSTART:20261223T100000\nSTATUS:CANCELLED\nSUMMARY:Anulada")
    today = agenda.events_on(text, date(2026, 12, 23))
    assert [(e.title, e.start.hour, e.start.minute) for e in today] == [
        ("Dentista, revisión", 9, 30), ("Llamada con Ana", 17, 0)]
    assert titles(text, date(2026, 12, 24)) == ["De madrugada"]


def test_agenda_all_day_spans():
    text = ics("UID:1\nDTSTART;VALUE=DATE:20261222\nDTEND;VALUE=DATE:20261225\nSUMMARY:Viaje")
    assert titles(text, date(2026, 12, 21)) == []
    assert titles(text, date(2026, 12, 22)) == titles(text, date(2026, 12, 24)) == ["Viaje"]
    assert titles(text, date(2026, 12, 25)) == []


@pytest.mark.parametrize("start,rule,yes,no", [
    ("20261201T090000", "FREQ=DAILY;INTERVAL=2", "2026-12-23", "2026-12-24"),
    ("20261201T090000", "FREQ=DAILY;COUNT=3", "2026-12-03", "2026-12-04"),
    ("20261202T090000", "FREQ=WEEKLY;BYDAY=MO,WE;UNTIL=20261223T235959Z", "2026-12-23", "2026-12-28"),
    ("20261202T090000", "FREQ=WEEKLY;INTERVAL=2", "2026-12-16", "2026-12-23"),
    ("20260930T090000", "FREQ=MONTHLY;BYDAY=-1WE", "2026-12-30", "2026-12-23"),
    ("20260928T090000", "FREQ=MONTHLY;BYDAY=MO,TU,WE,TH,FR;BYSETPOS=-1", "2026-12-31", "2026-12-30"),
    ("20260131T090000", "FREQ=MONTHLY", "2026-12-31", "2026-11-30"),
    ("20001223T090000", "FREQ=YEARLY", "2026-12-23", "2026-11-23"),
])
def test_agenda_repeating(start, rule, yes, no):
    text = ics(f"UID:1\nDTSTART:{start}\nRRULE:{rule}\nSUMMARY:X")
    assert titles(text, date.fromisoformat(yes)) == ["X"]
    assert titles(text, date.fromisoformat(no)) == []


def test_agenda_exceptions_and_moved():
    text = ics("UID:1\nDTSTART:20261201T090000\nRRULE:FREQ=DAILY\nEXDATE:20261224T090000\nSUMMARY:Reunión",
               "UID:1\nRECURRENCE-ID:20261223T090000\nDTSTART:20261223T120000\nSUMMARY:Reunión movida")
    assert titles(text, date(2026, 12, 23)) == ["Reunión movida"]
    assert titles(text, date(2026, 12, 24)) == []
    assert titles(text, date(2026, 12, 25)) == ["Reunión"]


def test_agenda_errors_never_show_the_address(monkeypatch):
    def fail(url, **kw):
        raise agenda.requests.ConnectionError(f"cannot reach {url}")
    monkeypatch.setattr(agenda.requests, "get", fail)
    with pytest.raises(RuntimeError) as err:
        agenda.fetch_today("https://example.com/secreto.ics")
    assert "secreto" not in str(err.value)


def test_agenda_text():
    at = lambda h, m=0: datetime(2026, 12, 23, h, m)  # noqa: E731
    events = [agenda.Event("Cumple de Ana", None), agenda.Event("Gimnasio", at(8), at(9)),
              agenda.Event("Dentista", at(17, 15), at(18))]
    assert agenda_text(events, at(10)) == (
        "En la agenda tienes dos cosas: todo el día, Cumple de Ana; "
        "a las cinco y cuarto de la tarde, Dentista.")
    assert "libre" in agenda_text([], at(10))


def test_weather_sentence():
    daily = {"weather_code": [61], "temperature_2m_max": [6.6], "temperature_2m_min": [-1.6],
             "precipitation_probability_max": [80], "wind_gusts_10m_max": [20]}
    assert weather.describe(daily) == ("Hoy tendremos lluvia suave, con 7 grados de máxima y menos 2 de mínima. "
                                       "Llévate el paraguas.")
    assert weather.locate("43.01, -7.55") == (43.01, -7.55)


class FakeDuo:
    def __init__(self, status=None):
        self.config = SimpleNamespace(http_probe_timeout=3.0)
        self.status = status
        self.clients = {"A": self, "B": None}
        self.base_url = "http://robot"

    def client(self, robot):
        return self

    def request(self, *a, **kw):
        return SimpleNamespace(json=lambda: self.status)


def make_morning(tmp_path, monkeypatch, result="🎭 Diálogo terminado:\nA: hola"):
    monkeypatch.delenv("STACKCHAN_WEATHER_PLACE", raising=False)
    monkeypatch.setenv("STACKCHAN_AGENDA_ICS", "https://example.com/a.ics")
    monkeypatch.setattr(morning_mod.agenda, "fetch_today", lambda urls: [])
    monkeypatch.setattr(morning_mod, "fetch_random_headline", lambda url: "Titular")
    monkeypatch.setattr(morning_mod.time, "localtime", lambda *a: SimpleNamespace(tm_hour=9))
    said = []

    def dialogue(lines, look_at_each_other=True):
        said.append(lines)
        return result
    m = Morning(FakeDuo(), {"dialogue": dialogue}, str(tmp_path / "m.json"))
    return m, said


def test_morning_once_a_day(tmp_path, monkeypatch):
    m, said = make_morning(tmp_path, monkeypatch)
    assert m.due()
    assert m.greet("B") == "buenos días"
    assert not m.pending()
    assert [line["robot"] for line in said[0]] == ["B", "A", "A", "B"]
    assert "Titular" in said[0][2]["text"]
    monkeypatch.setattr(m, "_load", lambda: {})  # next day
    assert m.pending()


def test_morning_retries_after_a_failure_but_not_forever(tmp_path, monkeypatch):
    m, _ = make_morning(tmp_path, monkeypatch, "❌ Error: sin red")
    for _ in range(3):
        assert m.pending()
        assert "falló" in m.greet("A")
    assert not m.pending()


def make_air(tmp_path, result="🎭 ok"):
    said = []

    def dialogue(lines):
        said.append(lines)
        return result
    return AirWatch(FakeDuo(), {"dialogue": dialogue}, str(tmp_path / "a.json")), said


def feed(air, value, start, minutes):
    for i in range(minutes):
        air.add("A", value, start + i * 60)
    return start + minutes * 60


def test_air_warns_once_then_says_better(tmp_path, monkeypatch):
    air, said = make_air(tmp_path)
    clock = {"t": 1_800_000_000.0}
    monkeypatch.setattr("mcp_server.air_watch.time.time", lambda: clock["t"])
    clock["t"] = feed(air, 30_000, clock["t"], 60)
    assert not air.due()  # still learning
    clock["t"] = feed(air, 100_000, clock["t"], 10 * (HISTORY_MIN + 2))
    assert not air.due()
    clock["t"] = feed(air, 40_000, clock["t"], 3)
    assert not air.due()  # a short dip is not enough
    clock["t"] = feed(air, 40_000, clock["t"], 10)
    assert air.due()
    assert "cargado" in air.play()
    clock["t"] = feed(air, 40_000, clock["t"], 30)
    assert not air.due()  # not again so soon
    clock["t"] = feed(air, 60_000, clock["t"], 15)
    assert not air.due()  # better, but not enough
    clock["t"] = feed(air, 90_000, clock["t"], 15)
    air.not_before = 0.0
    assert air.due()
    assert "mejor" in air.play()
    clock["t"] = feed(air, 90_000, clock["t"], 15)
    assert not air.due()
    assert len(said) == 2


def test_air_failed_warning_is_tried_again(tmp_path):
    air, _ = make_air(tmp_path, "❌ Error")
    air.scene = "warn"
    assert "falló" in air.play()
    air.not_before = 0.0
    assert air.due()


def test_air_reading_checks(tmp_path):
    env = {"present": True, "temperature": 21, "humidity": 50, "age_s": 5, "gas_ohm": 50_000, "gas_age_s": 5}
    status = {"firmware": {"uptime_s": WARMUP_S + 1}, "sensors": {"env3": env}}
    air, _ = make_air(tmp_path)
    air.duo.status = status
    assert air._read("A") == ("ok", compensate(50_000, 21, 50))
    status["firmware"]["uptime_s"] = 60
    assert air._read("A")[1] is None
    status["firmware"]["uptime_s"] = WARMUP_S + 1
    env["gas_age_s"] = 4000
    assert air._read("A")[1] is None
    # Same air with more humidity: lower resistance, same compensated value.
    assert compensate(40_000, 21, 70) > 40_000 > 0


# ---- inside the autopilot ----------------------------------------------------

def make_autopilot(tmp_path, monkeypatch, said):
    from mcp_server import duo as duo_mod
    monkeypatch.setattr(duo_mod, "seconds_idle", lambda: 999.0)
    monkeypatch.setattr(duo_mod, "person_busy", lambda *a: False)
    monkeypatch.setattr(duo_mod, "voice_log", lambda *a: None)
    fake = FakeDuo({"sensors": {}})
    fake.lock = __import__("threading").Lock()
    fake.look_x, fake.look_y = {"A": 0.0, "B": 0.0}, 25.0
    fake.glides = []
    fake.glide = lambda *a: fake.glides.append(a)

    def dialogue(lines, look_at_each_other=True):
        said.append(lines)
        return "🎭 ok"
    auto = duo_mod.Autopilot(fake, {"dialogue": dialogue})
    auto.quiet = None
    auto.instance_lock = duo_mod.AutopilotLock(str(tmp_path / "lease.json"))
    auto.robots_busy = lambda: False
    auto.morning.state_file = str(tmp_path / "m.json")
    auto.air.state_file = str(tmp_path / "a.json")
    auto.morning.hours = (0, 24)
    monkeypatch.setattr(morning_mod, "fetch_random_headline", lambda url: None)
    monkeypatch.setattr(morning_mod, "voice_log", lambda *a: None)
    monkeypatch.delenv("STACKCHAN_AGENDA_ICS", raising=False)
    monkeypatch.delenv("STACKCHAN_WEATHER_PLACE", raising=False)
    return auto, fake


@pytest.mark.parametrize("face", [False, True])
def test_autopilot_greets_only_if_it_sees_you(tmp_path, monkeypatch, face):
    from mcp_server import duo_seek
    said = []
    auto, fake = make_autopilot(tmp_path, monkeypatch, said)
    monkeypatch.setattr(duo_seek, "check_opencv", lambda: None)
    monkeypatch.setattr(duo_seek, "seek_person", lambda *a: (10.0, 30.0))
    monkeypatch.setattr(auto.morning, "_confirm_face", lambda robot: face)
    assert auto._daily_tick()
    assert len(said) == (1 if face else 0)
    assert auto.morning.pending() is not face
    assert fake.glides  # the head goes back slowly
    assert not auto._daily_tick()  # not again right away


def test_autopilot_quiet_hours_and_robot_off(tmp_path, monkeypatch):
    said = []
    auto, _ = make_autopilot(tmp_path, monkeypatch, said)
    auto.quiet = (0, 24)
    assert not auto._daily_tick()
    auto.quiet = None

    def off():
        raise OSError("off")
    auto.robots_busy = off
    assert not auto._daily_tick()
    assert not said and auto.morning.pending()


def test_buenos_dias_by_voice_without_a_name(tmp_path, monkeypatch):
    from mcp_server.voice_commands import Heard
    said = []
    auto, _ = make_autopilot(tmp_path, monkeypatch, said)
    auto.voice.poll = lambda: Heard("B", "voice", "¡Buenos días!")
    monkeypatch.setattr(morning_mod.time, "localtime", lambda *a: SimpleNamespace(tm_hour=9))
    monkeypatch.setattr("mcp_server.duo.time.strftime", lambda *a: "09:00")
    assert auto._voice_tick()
    assert said and said[0][0]["robot"] == "B"
