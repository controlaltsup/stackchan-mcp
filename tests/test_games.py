import contextlib
import json
import threading
from types import SimpleNamespace

import pytest

from mcp_server import games as g
from mcp_server.trivial_questions import QUESTIONS
from mcp_server.voice_commands import is_hallucination, parse_order

g_extra = g.EXTRA_FILE
g_reserve = g_extra.with_name("trivial_reserva.json")


def question(word):
    return next(q for q in QUESTIONS if word in q.ok)


@pytest.fixture(autouse=True)
def quick(monkeypatch, tmp_path):
    monkeypatch.setattr(g.time, "sleep", lambda s: None)
    monkeypatch.setattr(g, "voice_log", lambda m: None)
    monkeypatch.setattr(g, "EXTRA_FILE", tmp_path / "none.json")
    monkeypatch.setattr(g, "ASKED_FILE", tmp_path / "asked.json")
    monkeypatch.setattr(g.remember_asked, "__defaults__", (tmp_path / "asked.json",))
    monkeypatch.setattr(g.pick_questions, "__defaults__", (tmp_path / "asked.json",))


class FakeDuo:
    def __init__(self):
        self.lock = threading.Lock()
        self.look_y = 25
        self.colour = {"A": (0, 255, 255), "B": (255, 0, 255)}
        self.config = SimpleNamespace(http_probe_timeout=1)
        self.mics_off = []
        self.mic_on = True
        self.recovered = False

    def client(self, robot):
        return SimpleNamespace(
            stop_camera_session=lambda: None, audio_status=lambda timeout: {},
            playback_status=lambda timeout: {"mic_running": self.mic_on, "playing": False})

    def recover_paused_mics(self):
        self.recovered = True

    def name(self, robot):
        return robot

    def other(self, robot):
        return "B" if robot == "A" else "A"

    def move(self, *a):
        pass

    led = face = move

    @contextlib.contextmanager
    def mics_paused(self, robots):
        self.mics_off.append(robots)
        yield
        self.mics_off.pop()


def make(monkeypatch, heard=(), hands=(), mine="piedra"):
    said = []
    duo = FakeDuo()
    games = g.Games(duo, lambda robot, text, mood, wait: said.append((robot, text, mood)) or "ok",
                    lambda **k: "ok", lambda **k: "ok")
    answers, shapes = iter(heard), iter(hands)

    def hear(robot, prompt):
        assert robot == "B"
        assert not any("B" in m for m in duo.mics_off)  # Claudia must be listening
        return next(answers)

    monkeypatch.setattr(games, "hear", hear)

    def see_hand(robot):
        assert not any(robot in m for m in duo.mics_off)  # speaker closed, mic back (23-dic restart)
        return next(shapes)

    monkeypatch.setattr(games, "see_hand", see_hand)
    monkeypatch.setattr(g.random, "choice", lambda seq: mine if "piedra" in seq else seq[0])
    from mcp_server import hand_shape
    monkeypatch.setattr(hand_shape, "get_reader", lambda: None)
    return games, said


def test_questions_do_not_give_the_answer_away():
    assert len({q.q for q in QUESTIONS}) == len(QUESTIONS) >= 45
    for q in QUESTIONS:
        assert g.is_right(f"La respuesta es {q.a}", q), q
        assert not g.is_right(q.q, q), q
        assert not g.is_right(q.hint, q), q
        for other in ("no lo sé", "la respuesta es una patata", "paso", "ni idea"):
            assert not g.is_right(other, q), (other, q)


def test_answers_as_whisper_writes_them():
    assert g.is_right("¡Es Grifindor!", question("gryffindor"))
    assert g.is_right("La respuesta es 42.", question("42"))
    assert not g.is_right("La respuesta es 420.", question("42"))
    assert g.is_right("la criptonita", question("kriptonita"))
    assert g.judge("no lo sé", question("42")) == "pass"
    assert g.judge("basta, no quiero jugar", question("42")) == "stop"
    assert g.judge("", question("42")) == "silence"
    assert g.judge("para Navidad", question("42")) == "wrong"


def test_flexible_answers():
    hal = question("hal")
    for text in ("19.000", "Hal 9.000", "Al 9000.", "HAL nueve mil", "a 9 000", "Jal nueve mil"):
        assert g.is_right(text, hal), text
    for text in ("900", "2001", "9.001", "19.500"):
        assert not g.is_right(text, hal), text
    assert g.is_right("Es Esprin Fil", question("springfield"))
    assert g.is_right("grifin dor", question("gryffindor"))
    assert g.is_right("Es... ...kriptonita.", question("kriptonita"))
    assert g.is_right("La respuesta es Gólum", question("gollum"))
    assert not g.is_right("cuarenta y tres", question("42"))
    assert not g.is_right("ochenta y siete", question("88"))


def test_no_answer_counts_for_another_question():
    extra = g.load_extra(g_extra)
    reserve = [q for q in g.load_extra(g_reserve) if q not in extra]
    every = [*QUESTIONS, *extra, *reserve]
    assert len({q.q for q in every}) == len(every)
    for q in every:
        assert not g.question_problem(q), q
        for other in every:
            if set(q.ok) & set(other.ok) or q is other:
                continue
            assert not g.is_right(f"la respuesta es {other.a}", q), (other.a, q.a)


def test_weekly_questions(tmp_path, monkeypatch):
    good = {"q": "¿Capital de Marte?", "a": "Olimpo", "ok": ["olimpo"], "hint": "Hay mucho polvo."}
    bad = [{**good, "q": "¿Olimpo?"}, {**good, "q": "otra", "hint": "Olimpo"}, {"q": "x"}, 7, good]
    path = tmp_path / "extra.json"
    path.write_text(json.dumps({"preguntas": [good, *bad]}), encoding="utf-8")
    assert [q.q for q in g.load_extra(path)] == ["¿Capital de Marte?"]
    path.write_text("roto", encoding="utf-8")
    assert g.load_extra(path) == []


def test_weekly_files_are_all_usable():
    for path in (g_extra, g_reserve):
        if path.exists():
            items = json.loads(path.read_text(encoding="utf-8"))["preguntas"]
            assert len(g.load_extra(path)) == len(items)


def test_green_light_waits_for_the_mic(monkeypatch):
    duo = FakeDuo()
    events, states = [], iter([False, False, True])

    def playback_status(timeout):
        on = next(states, True)
        events.append(on)
        return {"mic_running": on, "mic_state": "idle"}

    ready = iter([False, True])
    client = SimpleNamespace(audio_status=lambda timeout: {"ready": next(ready)}, get_audio=lambda: b"x",
                             playback_status=playback_status)
    monkeypatch.setattr(duo, "client", lambda r: client)
    monkeypatch.setattr(duo, "led", lambda r, c: events.append(c))
    games = g.Games(duo, lambda **k: "ok", lambda **k: "ok", lambda **k: "ok")
    monkeypatch.setattr(games, "_transcribe", lambda r, d, p: "Gollum")
    assert games.hear("B", "") == "Gollum"
    assert events[:4] == [False, False, True, (0, 255, 0)]


@pytest.mark.parametrize(("replies", "asked"), [([False, True, True], 3), ([None], 1)])
def test_asks_the_robot_to_record_at_once(monkeypatch, replies, asked):
    """Not ready, then recording (gives up after a silence, asked again); old firmware: only once."""
    duo, calls, polls = FakeDuo(), [], []

    def audio_status(timeout):
        polls.append(1)
        return {"ready": len(polls) > 12}

    def listen_now(timeout):
        calls.append(1)
        return replies[len(calls) - 1] if len(calls) <= len(replies) else True

    def playback_status(timeout):
        recording = len(calls) >= asked and replies[-1]
        return {"mic_running": True, "mic_state": "recording" if recording else "idle"}

    client = SimpleNamespace(audio_status=audio_status, get_audio=lambda: b"x",
                             playback_status=playback_status, listen_now=listen_now)
    monkeypatch.setattr(duo, "client", lambda r: client)
    monkeypatch.setattr(g.time, "sleep", lambda s: None)
    games = g.Games(duo, lambda **k: "ok", lambda **k: "ok", lambda **k: "ok")
    monkeypatch.setattr(games, "_transcribe", lambda r, d, p: "dos")
    assert games.hear("B", "") == "dos" and len(calls) == asked


def test_silence_does_not_use_up_an_attempt(monkeypatch):
    monkeypatch.setattr(g, "pick_questions", lambda n: [question("hal")])
    games, _ = make(monkeypatch, heard=["", "un gato", "19.000"])
    assert "1 de 1" in games.trivial(1)


def test_questions_are_not_repeated():
    seen = []
    for _ in range(len(QUESTIONS) - 1):
        q = g.pick_questions(1)[0]
        assert q.q not in seen
        seen.append(q.q)
        g.remember_asked(q)
    assert json.loads(g.ASKED_FILE.read_text(encoding="utf-8")) == [seen[-1]] or len(seen) == len(QUESTIONS) - 1
    assert len(g.pick_questions(3)) == 3


def test_trivial_right_second_try_and_stop(monkeypatch):
    qs = [question("42"), question("erizo"), question("azul")]
    monkeypatch.setattr(g, "pick_questions", lambda n: qs)
    games, said = make(monkeypatch, heard=["cuarenta y dos", "un gato", "un erizo", "basta"])
    result = games.trivial(3)
    assert "parado" in result and result.count("acierto") == 2
    assert ("B", "He entendido: un gato. No es eso. Te queda un intento.", "en desacuerdo") in said
    games, said = make(monkeypatch, heard=["", "", "ni idea", "azul"])
    assert "1 de 3" in games.trivial(3)


def test_rps(monkeypatch):
    assert [g.winner("piedra", x) for x in ("tijera", "papel", "piedra")] == ["robot", "person", "draw"]
    games, said = make(monkeypatch, hands=["tijera", None, "papel", "papel"])
    assert "robot 1, persona 2" in games.rps("A", 3)
    assert any("Exijo la revancha" in t for _, t, _ in said)
    games, said = make(monkeypatch, hands=[None, None, None])
    assert "mano no vista" in games.rps("B", 3)


def test_only_one_game_and_errors_end_it(monkeypatch):
    games, _ = make(monkeypatch)
    with g._game_lock:
        assert games.rps("A").startswith("❌")
    games._say = lambda **k: "❌ Error: apagado"
    assert "terminado antes" in games.rps("A")
    assert not g._game_lock.locked()


def test_hand_needs_two_photos_that_agree(monkeypatch):
    from mcp_server import duo_seek, hand_shape
    games = g.Games(FakeDuo(), lambda **k: "ok", lambda **k: "ok", lambda **k: "ok")
    photos = iter([(False, None), (True, "piedra"), (True, "papel"), (True, "papel")])
    monkeypatch.setattr(duo_seek, "start_camera", lambda duo, r: True)
    monkeypatch.setattr(duo_seek, "photo", lambda duo, r: b"x")
    monkeypatch.setattr(hand_shape, "get_reader", lambda: SimpleNamespace(shape=lambda j: next(photos)))
    assert games.see_hand("A") == "papel"


def test_camera_stays_off_until_the_mic_is_back(monkeypatch):
    from mcp_server import duo_seek, hand_shape
    duo = FakeDuo()
    duo.mic_on = False
    games = g.Games(duo, lambda **k: "ok", lambda **k: "ok", lambda **k: "ok")
    clock = iter(range(0, 10000))
    monkeypatch.setattr(g.time, "monotonic", lambda: next(clock))
    monkeypatch.setattr(hand_shape, "get_reader", lambda: None)
    monkeypatch.setattr(duo_seek, "start_camera", lambda *a: pytest.fail("camera started"))
    assert "terminado antes" in games.rps("B")
    assert duo.recovered


def test_hand_models_load_and_see_no_hand_in_a_blank_photo():
    cv2 = pytest.importorskip("cv2")
    np = pytest.importorskip("numpy")
    from mcp_server.hand_shape import get_reader
    jpeg = cv2.imencode(".jpg", np.full((240, 320, 3), 90, np.uint8))[1].tobytes()
    assert get_reader().shape(jpeg) == (False, None)


def test_spoken_orders():
    def order(text):
        o = parse_order(text)
        return o and (o.robot, o.command)
    assert order("Claudia, jugamos al trivial") == ("B", "trivial")
    assert order("Claudio, piedra, papel o tijera") == ("A", "piedra")
    assert order("Chicos, jugamos a piedra papel o tijera") == ("both", "piedra")
    assert order("Piedra, papel o tijera") == (None, "piedra")
    assert order("Claudio, ¿jugamos?") == ("A", "juego")
    assert order("¿Jugamos?") is None
    assert not is_hallucination("Claudio, jugamos a piedra, papel o tijera")
