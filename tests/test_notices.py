from types import SimpleNamespace

import pytest

from mcp_server.notices import MAX_CHARS, REPEAT_S, SAME_ROBOT_S, Notices, compose


class FakeClient:
    def __init__(self):
        self.states = [{}]
        self.info = {}      # older firmware
        self.screen = []

    def phone_info(self):
        return self.info

    def phone_notice(self, body):
        self.screen.append(body)
        return {"success": True, "shown": True}

    def playback_status(self, timeout=None):
        state = self.states.pop(0) if len(self.states) > 1 else self.states[0]
        if isinstance(state, Exception):
            raise state
        return state


@pytest.fixture
def rig(tmp_path):
    clients = {"A": FakeClient(), "B": FakeClient()}
    duo = SimpleNamespace(client=clients.__getitem__, config=SimpleNamespace(http_probe_timeout=1))
    r = SimpleNamespace(clients=clients, spoken=[], now=1000.0, quiet=False, fail=set(), slept=0)

    def say(robot, text, mood=""):
        if robot in r.fail:
            return f"{robot}: ❌ error"
        r.spoken.append((robot, text))
        return f"{robot}: ok"

    def sleep(seconds):
        r.slept += seconds

    r.make = lambda: Notices(duo, say, lambda: r.quiet, {"A": "David", "B": "Leti"},
                             path=str(tmp_path / "avisos.json"), clock=lambda: r.now, sleep=sleep)
    r.notices = r.make()
    return r


def test_notices_close_together_stay_on_one_robot(rig):
    # 24-dic: two threads, one second apart, sounded like one notice on both robots
    rig.notices.notify("Listo para probar la wifi")
    rig.now += 1
    rig.make().notify("Los robots tienen buena wifi")  # the other server shares the turn
    assert [r for r, _ in rig.spoken] == ["A", "A"]
    rig.now += SAME_ROBOT_S + 1
    rig.notices.notify("Otra cosa")
    assert [r for r, _ in rig.spoken] == ["A", "A", "B"]


def test_failed_try_is_not_repeated_on_the_other_robot(rig):
    rig.fail = {"A"}
    assert "no lo repitas" in rig.notices.notify("Hecho")
    assert rig.spoken == []
    rig.fail = set()
    assert "ya se dio" in rig.notices.notify("Hecho")


def test_same_text_with_another_project_name_is_a_duplicate(rig):
    rig.notices.notify("Ya está listo", "Stack-chan")
    assert "ya se dio" in rig.notices.notify("ya está listo.", "stackchan")
    assert len(rig.spoken) == 1


def test_waits_while_the_other_server_is_speaking(rig):
    import json
    with open(rig.notices.path, "w") as f:
        json.dump({"ultimo": "B", "dichos": {}, "hablando": rig.now}, f)
    assert "siguen sonando" in rig.notices.notify("Hecho")
    rig.now += 31  # a server that died does not hold the turn for ever
    assert "📣" in rig.notices.notify("Hecho")


def test_duplicate_is_dropped_until_it_expires(rig):
    rig.notices.notify("Hecho")
    assert "ya se dio" in rig.notices.notify("Hecho")
    rig.now += REPEAT_S + 1
    rig.notices.notify("Hecho")
    assert len(rig.spoken) == 2


def test_quiet_hours_and_empty_text(rig):
    assert "❌" in rig.notices.notify("  ")
    rig.quiet = True
    assert "silencio" in rig.notices.notify("Hecho")
    assert rig.spoken == []


def test_waits_for_the_other_robot_to_stop_talking(rig):
    rig.clients["B"].states = [{"playing": True}, {"audio_queue_depth": 1}, {}]
    rig.notices.notify("Hecho")
    assert rig.slept == 2 and len(rig.spoken) == 1


def test_gives_up_while_music_plays_and_may_retry(rig):
    rig.clients["A"].states = [{"playing": True}]
    assert "siguen sonando" in rig.notices.notify("Hecho")
    rig.clients["A"].states = [{}]
    assert "📣" in rig.notices.notify("Hecho")


def test_uses_the_robot_that_answers(rig):
    rig.clients["A"].states = [OSError()]
    rig.notices.notify("Uno")
    assert [r for r, _ in rig.spoken] == ["B"]


def test_asleep_robots_are_left_alone(rig):
    for c in rig.clients.values():
        c.states = [{"sleep_mode": True}]
    assert "dormidos" in rig.notices.notify("Hecho")
    assert rig.spoken == []


def test_compose():
    assert compose("Ya está el acta", "MARE") == "Aviso de MARE. Ya está el acta."
    assert compose("¡Listo!") == "Aviso. ¡Listo!"
    assert len(compose("palabra " * 100)) < MAX_CHARS + 20


def new_firmware(rig, a="all", b="all"):
    rig.clients["A"].info = {"enabled": True, "speak": a}
    rig.clients["B"].info = {"enabled": True, "speak": b}


def test_on_both_screens_and_one_voice(rig):
    new_firmware(rig)
    rig.notices.notify("Ya está el acta", "MARE", "tarea")
    assert rig.clients["A"].screen == rig.clients["B"].screen == ["Claude\ntarea terminada (MARE). Ya está el acta"]
    assert rig.spoken == [("A", "Claude ha terminado una tarea de MARE. Ya está el acta.")]


def test_only_the_kind_is_said_if_so_chosen(rig):
    new_firmware(rig, "app", "app")
    rig.notices.notify("Ya está el acta", "", "paso")
    assert rig.spoken == [("A", "Claude ha terminado un paso.")]


def test_the_robot_that_may_speak_does(rig):
    new_firmware(rig, "no", "app")
    rig.notices.notify("Ya", kind="hilo")
    assert rig.spoken == [("B", "Claude ha terminado un hilo.")]


def test_no_voice_chosen(rig):
    new_firmware(rig, "no", "no")
    assert "sin voz" in rig.notices.notify("Ya", kind="hilo")
    assert rig.spoken == [] and len(rig.clients["A"].screen) == 1


def test_at_night_only_the_screen_and_once(rig):
    new_firmware(rig)
    rig.quiet = True
    assert "pantalla" in rig.notices.notify("Ya", kind="tarea")
    assert "ya se dio" in rig.notices.notify("Ya", kind="tarea")
    assert rig.spoken == [] and len(rig.clients["B"].screen) == 1


def test_asleep_only_the_screen(rig):
    new_firmware(rig)
    for c in rig.clients.values():
        c.states = [{"sleep_mode": True}]
    assert "sin voz" in rig.notices.notify("Ya", kind="tarea")
    assert rig.spoken == [] and len(rig.clients["B"].screen) == 1


def test_notices_switched_off(rig):
    for c in rig.clients.values():
        c.info = {"enabled": False, "speak": "all"}
    assert "apagados" in rig.notices.notify("Ya", kind="tarea")
    assert rig.spoken == [] and rig.clients["A"].screen == []


def test_older_firmware_speaks_as_before(rig):
    rig.notices.notify("Ya está", "MARE", "tarea")
    assert rig.spoken == [("A", "Aviso de MARE. Ya está.")] and rig.clients["A"].screen == []


def test_no_answer_is_not_older_firmware(rig):
    def fail():
        raise OSError()
    for c in rig.clients.values():
        c.phone_info = fail
    rig.notices.notify("Ya está", "MARE", "tarea")
    assert rig.spoken == [("A", "Claude ha terminado una tarea de MARE.")]


def test_wrong_kind(rig):
    assert "kind" in rig.notices.notify("Ya", kind="cosa")
