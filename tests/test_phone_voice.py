from types import SimpleNamespace

import pytest

from mcp_server import phone_voice
from mcp_server.phone_voice import PhoneVoice, phrase


class Robot:
    def __init__(self):
        self.audio = {}
        self.speak, self.notice, self.status, self.music, self.fail = "app", None, {}, False, None

    def phone_info(self):
        if self.fail:
            raise self.fail
        if self.speak is None:
            return {}  # older firmware
        out = {"enabled": True, "speak": self.speak, "music": self.music}
        return {**out, "notice": self.notice} if self.notice and self.speak != "no" else out

    def playback_status(self, timeout=None):
        return self.status

    def audio_status(self, timeout=None):
        return self.audio


@pytest.fixture
def rig(monkeypatch):
    r = SimpleNamespace(A=Robot(), B=Robot(), now=1000.0, spoken=[], busy=False, scene=False, quiet=False)
    monkeypatch.setattr(phone_voice, "person_busy", lambda s: r.busy)

    def sleep(s):
        r.now += s
    r.voice = PhoneVoice(lambda x: getattr(r, x), lambda robot, text: r.spoken.append((robot, text)),
                         None, lambda: r.scene, lambda: r.quiet, clock=lambda: r.now, sleep=sleep)
    r.ids = 100

    def arrive(app, sender="", robots="AB", age=0):
        r.ids += 1
        for x in robots:
            getattr(r, x).notice = {"id": r.ids, "age_ms": age, "app": app, "from": sender}
    r.arrive = arrive
    return r


@pytest.mark.parametrize("app,sender,short,full", [
    ("WhatsApp", "Ana (3 mensajes)", "Tienes un WhatsApp.", "Tienes un WhatsApp de Ana."),
    ("telegram: Ana", "", "Tienes un Telegram.", "Tienes un Telegram de Ana."),
    ("Llamada", "Mamá", "Te están llamando.", "Te está llamando Mamá."),
    ("Llamada perdida", "", "Tienes una llamada perdida.", "Tienes una llamada perdida."),
    ("Banco", "Cargo de 5 €", "Tienes un aviso del banco.", "Aviso del banco. Cargo de 5 €."),
    ("Correo", "Ana", "Tienes un correo.", "Tienes un correo de Ana."),
    ("Calendario", "Dentista", "Tienes un aviso de Calendario.", "Aviso de Calendario. Dentista."),
])
def test_phrases(app, sender, short, full):
    assert phrase(app, sender) == short
    assert phrase(app, sender, read=True) == full


def test_only_one_robot_speaks_and_they_take_turns(rig):
    rig.arrive("WhatsApp")
    rig.voice.tick()
    rig.voice.tick()
    assert rig.spoken == [("A", "Tienes un WhatsApp.")]
    rig.now += 120
    rig.arrive("Correo")
    rig.voice.tick()
    assert rig.spoken[1:] == [("B", "Tienes un correo.")]


def test_the_second_copy_arrives_later_and_is_not_said(rig):
    rig.A.speak, rig.B.speak = "all", "app"
    rig.arrive("WhatsApp", "Ana", robots="A")
    rig.voice.tick()
    rig.B.notice = {"id": 7, "age_ms": 0, "app": "WhatsApp"}
    rig.now += 1.5
    rig.voice.tick()
    assert rig.spoken == [("A", "Tienes un WhatsApp de Ana.")]


def test_a_silent_robot_leaves_it_to_the_other(rig):
    rig.A.speak = "no"
    rig.arrive("WhatsApp")
    rig.voice.tick()
    assert [r for r, _ in rig.spoken] == ["B"]
    rig.B.speak = "no"
    rig.arrive("Correo")
    rig.voice.tick()
    assert len(rig.spoken) == 1


def test_a_chat_with_many_messages_is_said_once_a_minute(rig):
    for _ in range(3):
        rig.arrive("WhatsApp")
        rig.voice.tick()
        rig.now += 10
    assert len(rig.spoken) == 1
    rig.now += 60
    rig.arrive("WhatsApp")
    rig.voice.tick()
    assert len(rig.spoken) == 2


def test_waits_for_a_scene_and_drops_an_old_call(rig):
    rig.scene = True
    rig.arrive("Llamada", "Mamá")
    rig.voice.tick()
    assert rig.spoken == [] and rig.now < 1060


def test_waits_for_the_other_voice(rig):
    states = [{"playing": True}, {"playing": True}]
    rig.B.playback_status = lambda timeout=None: states.pop() if states else {}
    rig.arrive("WhatsApp")
    rig.voice.tick()
    assert len(rig.spoken) == 1 and rig.now == 1002


def test_a_microphone_always_recording_does_not_stop_it(rig):
    rig.A.status = {"mic_state": "recording"}
    rig.arrive("WhatsApp")
    rig.voice.tick()
    assert len(rig.spoken) == 1 and rig.now < 1010


def test_an_order_waiting_to_be_collected_goes_first(rig):
    rig.A.audio = {"ready": True}
    asked = []

    def in_scene():  # the autopilot collects it and answers
        asked.append(1)
        if len(asked) == 3:
            rig.A.audio = {}
        return False
    rig.voice.in_scene = in_scene
    rig.arrive("WhatsApp")
    rig.voice.tick()
    assert len(rig.spoken) == 1 and rig.now == 1002


def test_put_to_sleep_while_waiting(rig):
    rig.arrive("WhatsApp", robots="A")
    calls = []

    def in_scene():
        calls.append(1)
        rig.A.notice = None  # what the robot answers from then on
        return len(calls) < 3
    rig.voice.in_scene = in_scene
    rig.voice.tick()
    assert rig.spoken == []


def test_not_over_music_nor_at_night(rig):
    rig.B.music = True
    rig.arrive("WhatsApp")
    rig.voice.tick()
    rig.B.music, rig.quiet = False, True
    rig.arrive("Correo")
    rig.voice.tick()
    assert rig.spoken == []


def test_older_firmware_and_a_robot_that_is_off(rig):
    rig.A.speak = None
    rig.B.fail = OSError()
    rig.voice.tick()
    rig.voice.tick()
    assert rig.spoken == [] and rig.voice.offline_until["B"] > rig.now
