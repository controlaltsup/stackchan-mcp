"""Faster answers (1-ene): phrases kept spoken, guesses, edge-tts inside, the NVIDIA card."""
import ast
import sys
import time
import wave
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from types import SimpleNamespace

import pytest

from mcp_server import audio_processing as ap
from mcp_server import duo as duo_mod
from mcp_server.ready_phrases import PHRASES, ReadyPhrases
from mcp_server.whisper_gpu import WhisperGpu

SRC = Path(duo_mod.__file__).parent


def write_wav(path):
    with wave.open(str(path), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(24000)
        w.writeframes(b"\1\1" * 2400)
    return path


def literals(node):
    if isinstance(node, ast.Constant) and isinstance(node.value, str):
        return [node.value]
    if isinstance(node, ast.IfExp):
        return literals(node.body) + literals(node.orelse)
    if isinstance(node, ast.Call) and getattr(node.func, "attr", "") == "choice":
        return [x for e in getattr(node.args[0], "elts", []) for x in literals(e)]
    return []


@pytest.mark.parametrize("name", ["duo.py", "weather_offer.py"])
def test_every_fixed_answer_is_in_the_list(name):
    tree = ast.parse((SRC / name).read_text(encoding="utf-8"))
    said = [t for n in ast.walk(tree) if isinstance(n, ast.Call) and getattr(n.func, "attr", "") == "_speak"
            for t in literals(n.args[1])]
    assert said and not [t for t in said if t not in PHRASES]


def test_phrases_are_kept_but_never_the_persons_words(tmp_path):
    made = []

    def make(text, voice):
        made.append(text)
        return write_wav(tmp_path / f"tts_{len(made)}.wav")
    r = ReadyPhrases(tmp_path, make)
    first = r.get("¿Sí? Dime.", "v")
    assert r.get("¿Sí? Dime.", "v") == first == r.find("¿Sí? Dime.", "v") and made == ["¿Sí? Dime."]
    assert r.get("¿Sí? Dime.", "otra") != first
    r.get("Me acordaré: secreto.", "v")
    assert r.find("Me acordaré: secreto.", "v") is None
    assert len(list(tmp_path.glob("fija_*"))) == 2


def test_prepare_all_makes_the_missing_ones_and_drops_old_ones(tmp_path):
    (tmp_path / "fija_vieja_vol80.wav").write_bytes(b"x")
    n = []

    def make(text, voice):
        n.append(text)
        return write_wav(tmp_path / f"tts_{len(n)}.wav")
    r = ReadyPhrases(tmp_path, make, ("uno", "dos"))
    todo, log = [], []
    r.prepare_all(["a", "b"], todo.append, log.append)
    while todo:
        todo.pop(0)()
    assert len(n) == 4 and not (tmp_path / "fija_vieja_vol80.wav").exists()
    write_wav(r.path("uno", "a").with_name(r.path("uno", "a").stem + "_vol80.wav"))
    r.prepare_all(["a", "b"], todo.append, log.append)
    assert not todo and "ya estaban" in log[-1] and len(list(tmp_path.glob("fija_*"))) == 5


def test_prepare_all_gives_up_without_internet(tmp_path):
    def make(text, voice):
        raise OSError("no net")
    todo, log = [], []
    ReadyPhrases(tmp_path, make).prepare_all(["a"], todo.append, log.append)
    for _ in range(3):
        todo.pop(0)()
    assert not todo and "sin conexión" in log[-1]


class Env:
    def __init__(self, temp):
        self.temp, self.reads = temp, 0

    def read_env(self):
        self.reads += 1
        return {"success": True, "temperature": self.temp, "humidity": 55.0}


@pytest.fixture
def auto():
    a = duo_mod.Autopilot.__new__(duo_mod.Autopilot)
    robots = {"A": Env(21.34), "B": Env(20.0)}
    a.duo = SimpleNamespace(guess_pool=ThreadPoolExecutor(2), client=robots.__getitem__,
                            other=lambda r: "B" if r == "A" else "A")
    a.ahead, a.spoken, a.temperatures = [], [], {}
    a.tools = {"say_ahead": lambda r, t, guess=False: a.ahead.append((r, t, guess))}
    a._speak = lambda r, t, mood="": a.spoken.append((r, t))
    a.robots = robots
    return a


def settle(a):
    a.duo.guess_pool.shutdown(wait=True)
    a.duo.guess_pool = ThreadPoolExecutor(2)


def test_guess_touch_only_that_robot_and_the_order_says_the_same(auto):
    auto._guess_answers("A", "touch", 7.0, True)
    settle(auto)
    assert {r for r, _, _ in auto.ahead} == {"A"} and all(g for _, _, g in auto.ahead)
    text = "Aquí hace 21,3 grados, con un 55 por ciento de humedad."
    assert ("A", text, True) in auto.ahead and any(t.startswith(("Son", "Es")) for _, t, _ in auto.ahead)
    auto.robots["A"].temp = 25.0  # changed since: the prepared line is used
    auto.run_order(duo_mod.Order("A", "temperatura", "x"), "A")
    assert auto.spoken == [("A", text)] and auto.robots["A"].reads == 1
    auto.temperatures["A"] = (time.monotonic() - 999, text)
    auto.run_order(duo_mod.Order("A", "temperatura", "x"), "A")
    assert "25,0" in auto.spoken[-1][1]


def test_guess_voice_both_but_not_noise_or_long_talk(auto):
    auto._guess_answers("A", "voice", 3.0, False)
    auto._guess_answers("A", "voice", 7.5, True)
    settle(auto)
    assert auto.ahead == []
    auto._guess_answers("A", "voice", 3.0, True)
    settle(auto)
    assert {r for r, _, _ in auto.ahead} == {"A", "B"}


class Mcp:
    def tool(self, *a, **k):
        return lambda f: f


def test_say_ahead_keeps_guesses_and_deletes_the_unused(monkeypatch, tmp_path):
    made, seen = [], {}

    def prepare(text, voice):
        made.append(text)
        return write_wav(tmp_path / f"tts_{len(made)}.wav")

    class Auto(duo_mod.Autopilot):
        def __init__(self, duo, tools):
            super().__init__(duo, tools)
            seen.update(tools=tools, duo=duo)

        def start(self):
            pass
    monkeypatch.setattr(duo_mod, "Autopilot", Auto)
    monkeypatch.setattr(duo_mod, "AUDIO_DIR", tmp_path)
    from test_mcp_server import make_config
    client = SimpleNamespace(config=make_config())
    duo_mod.register_duo_tools(Mcp(), client, make_config(), None, lambda *a, **k: "ok", prepare)
    ahead = seen["tools"]["say_ahead"]
    ahead("A", "Son las dos.", guess=True)
    ahead("A", "Son las dos.", guess=True)
    ahead("A", "Son las tres.", guess=True)
    ahead("A", "Son las dos.")  # asked for
    seen["duo"].guess_pool.shutdown(wait=True)
    assert sorted(made) == ["Son las dos.", "Son las tres."]
    real = time.monotonic
    monkeypatch.setattr(duo_mod.time, "monotonic", lambda: real() + 130)
    ahead("B", "¿Sí? Dime.")
    left = {p.name for p in tmp_path.glob("tts_*.wav")}
    gone = f"tts_{made.index('Son las tres.') + 1}"
    assert not [n for n in left if n.startswith(gone)] and left


def edge(monkeypatch, tmp_path, save):
    ran = []

    def run(cmd, **kw):
        ran.append(cmd)
        if "edge_tts" in cmd:
            Path(cmd[-1]).write_bytes(b"mp3")
        else:
            write_wav(cmd[-1])
    monkeypatch.setattr(ap.subprocess, "run", run)
    monkeypatch.setattr(ap, "require_executable", lambda n: n)
    (tmp_path / "out").mkdir(exist_ok=True)
    monkeypatch.setattr(ap, "TEMP_AUDIO_DIR", tmp_path)
    monkeypatch.setattr(ap, "AUDIO_DIR", tmp_path / "out")
    monkeypatch.setattr(ap, "_edge_tts", SimpleNamespace(
        Communicate=lambda text, voice: SimpleNamespace(save=save)))
    return ran


def test_edge_inside_and_its_fallbacks(monkeypatch, tmp_path):
    async def good(path):
        Path(path).write_bytes(b"mp3")

    async def bad(path):
        raise RuntimeError("secreto")

    async def slow(path):
        await ap.asyncio.sleep(5)
    conf = SimpleNamespace(edge_tts_bin="edge-tts")
    ran = edge(monkeypatch, tmp_path, good)
    assert ap.tts_edge("hola", "es-ES-ElviraNeural", conf).exists() and len(ran) == 1
    ran = edge(monkeypatch, tmp_path, bad)
    assert ap.tts_edge("hola", "es-ES-ElviraNeural", conf).exists() and len(ran) == 2
    edge(monkeypatch, tmp_path, slow)
    monkeypatch.setattr(ap, "EDGE_TIMEOUT_S", 0.05)
    with pytest.raises(ap.subprocess.TimeoutExpired) as err:
        ap.tts_edge("secreto", "es-ES-ElviraNeural", conf)
    assert "secreto" not in str(err.value)


WORKER = """
import json, sys, time
mode = sys.argv[1]
if mode == "bad": print(json.dumps({"error": "sin tarjeta"}), flush=True); sys.exit()
print(json.dumps({"ready": True}), flush=True)
for line in sys.stdin:
    if mode == "dies": sys.exit(3)
    if mode == "hangs": time.sleep(60)
    a = json.loads(line)
    print(json.dumps({"text": "¿" + a["prompt"], "duration": 1.0, "language": "es"}), flush=True)
"""


def gpu(mode, log):
    g = WhisperGpu(log.append, [sys.executable, "-c", WORKER, mode])
    assert g.start()
    end = time.monotonic() + 10
    while g.answers.empty() and time.monotonic() < end:
        time.sleep(0.02)
    return g


def test_card_answers_or_leaves_it_to_the_processor(monkeypatch):
    assert WhisperGpu(command=["x"]).transcribe("a", "es", "ñ") is None  # not started
    log = []
    g = gpu("good", log)
    assert g.transcribe("a.wav", "es", "ñ")["text"] == "¿ñ" and "lista" in log[0]
    g.process.stdin.close()
    assert g.process.wait(5) == 0  # ends with the server
    for mode in ("bad", "dies", "hangs"):
        monkeypatch.setattr("mcp_server.whisper_gpu.ANSWER_S", 0.3)
        log = []
        g = gpu(mode, log)
        assert g.transcribe("a.wav", "es", "ñ") is None
        assert "uso el procesador" in log[-1] and g.process is None and not g.start()


def test_transcribe_uses_the_card_first(monkeypatch, tmp_path):
    monkeypatch.setattr(ap, "whisper_gpu", SimpleNamespace(transcribe=lambda *a: {"text": "x"}))
    monkeypatch.setattr(ap, "_get_whisper_model", lambda: pytest.fail("processor used"))
    assert ap.transcribe_whisper(tmp_path / "a.wav", "es") == {"text": "x"}


def test_real_worker_reports_an_error_without_a_card():
    log = []
    g = WhisperGpu(log.append, [sys.executable, "-u", str(SRC / "whisper_gpu_worker.py")])
    g.start()
    first = g.answers.get(timeout=60)
    assert "error" in first


def test_worker_comparison_helpers(monkeypatch, tmp_path):
    monkeypatch.syspath_prepend(str(SRC))
    from mcp_server import whisper_gpu_worker as w
    r = ReadyPhrases(tmp_path, None)
    write_wav(r.path(PHRASES[1], "es-ES-ElviraNeural"))
    monkeypatch.setenv("STACKCHAN_AUDIO_DIR", str(tmp_path))
    (text, audio), = w.known_phrases()
    assert text == PHRASES[1] and len(audio) == 1600
    assert w.hits("¿Qué hora es?", "que hora es") == pytest.approx(2 / 3) and w.hits("hola", "Hola.") == 1
