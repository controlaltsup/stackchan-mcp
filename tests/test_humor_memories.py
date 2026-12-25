import json
import os
import random
import time
from datetime import datetime, timedelta

import pytest
from test_voice_commands import make_autopilot, order

from mcp_server import duo as duo_mod
from mcp_server import humor as humor_mod
from mcp_server import memories as mem
from mcp_server.humor import Humor
from mcp_server.memories import MemoryStore

NAMES = {"A": "Claudio", "B": "Claudia"}
DAY = 86400


@pytest.fixture(autouse=True)
def own_files(tmp_path, monkeypatch):
    monkeypatch.setenv("STACKCHAN_MEMORY_FILE", str(tmp_path / "mem" / "recuerdos.json"))
    monkeypatch.setattr(humor_mod, "HUMOR_FILE", tmp_path / "animo.json")


def at(hour, minute=0, days=0):
    d = datetime.now().replace(hour=hour, minute=minute, second=0, microsecond=0)
    return (d + timedelta(days=days)).timestamp()


# ---- memories --------------------------------------------------------------

def test_memory_orders_are_understood():
    assert order("Claudio, recuerda que me gusta el café.") == ("A", "recuerda", "me gusta el café")
    assert order("Oye Claudia, acuérdate de que mañana hay baile") == ("B", "recuerda", "mañana hay baile")
    assert order("Claudio, apunta: mi luz favorita es la azul") == ("A", "recuerda", "mi luz favorita es la azul")
    assert order("Claudio, no olvides que tengo médico") == ("A", "recuerda", "tengo médico")
    assert order("Claudio, recuerda esto: me encanta Galicia") == ("A", "recuerda", "me encanta Galicia")
    assert order("Claudia, mañana tengo médico") == ("B", "recuerda", "mañana tengo médico")
    assert order("Claudio, recuérdame comprar pan") == ("A", "recuerdame", "comprar pan")
    assert order("Claudio, ¿qué recuerdas de mí?") == ("A", "recuerdos", "")
    assert order("Claudio, ¿te acuerdas de lo que te conté?") == ("A", "recuerdos", "")
    assert order("Claudio, olvida eso") == ("A", "olvida", "last")
    assert order("Claudio, olvídalo") == ("A", "olvida", "last")
    assert order("Claudio, olvida todo") == ("A", "olvida", "all")
    assert order("Claudio, olvida que me gusta el café") == ("A", "olvida", "me gusta el cafe")
    assert order("me gusta mucho el café", need_name=False) == (None, "recuerda", "me gusta mucho el café")


def test_what_is_not_for_the_robots_is_never_kept():
    assert order("recuerda que mañana tengo médico") is None  # no name: a private conversation
    assert order("mañana tengo médico a las diez") is None
    assert order("Claudio, ¿mañana tengo médico?")[1] is None  # a question
    assert order("Claudio, te cuento un chiste")[1] == "chiste"
    assert order("Claudio, baila") == ("A", "baila", "")
    assert order("Claudio, estoy aburrido, cuéntame un chiste") == ("A", "chiste", "")


def test_how_are_you():
    assert order("Claudio, ¿cómo estás?") == ("A", "animo", "")
    assert order("Hola Claudia, ¿qué tal estás?") == ("B", "animo", "")
    assert order("Claudio, hola") == ("A", "saludo", "")
    assert order("¿cómo estás?") is None


def test_store_add_repeat_forget(tmp_path):
    store = MemoryStore()
    assert store.all() == []
    store.add("Me gusta el café.")
    store.add("tengo dos gatos")
    store.add("me gusta el CAFÉ")  # again: no duplicate, now the newest
    assert [i["texto"] for i in store.all()] == ["tengo dos gatos", "me gusta el CAFÉ"]
    assert store.forget("me gusta el té") == []
    assert store.forget("los gatos")[0]["texto"] == "tengo dos gatos"
    assert store.forget("last")[0]["texto"] == "me gusta el CAFÉ"
    assert store.forget("last") == []
    assert not [f for f in os.listdir(store.path.parent) if f.endswith((".lock", ".tmp"))]


def test_default_file_is_outside_the_repository(monkeypatch):
    monkeypatch.delenv("STACKCHAN_MEMORY_FILE")
    repo = os.path.dirname(os.path.dirname(os.path.abspath(mem.__file__)))
    assert not str(mem.memory_file()).startswith(repo + os.sep)


def test_broken_file_is_kept_aside():
    store = MemoryStore()
    store.path.parent.mkdir(parents=True)
    store.path.write_text("{roto", encoding="utf-8")
    assert store.all() == []
    store.add("me gusta el café")
    assert len(store.all()) == 1
    assert [f for f in os.listdir(store.path.parent) if ".roto-" in f]


def test_pick_waits_repeats_daily_and_drops_old_news():
    store = MemoryStore()
    now = time.time()
    store.add("me gusta el café", now=now)
    assert store.pick(now + 60) is None  # just told
    item = store.pick(now + 3600)
    assert item["texto"] == "me gusta el café"
    store.mark_told(item["id"], now + 3600)
    assert store.pick(now + 7200) is None
    assert store.pick(now + 100 * DAY) is not None
    store.forget("all")
    store.add("mañana tengo médico", now=now)
    assert store.pick(now + 3600) and store.pick(now + 3 * DAY) is None
    store.forget("all")
    store.add("ha muerto mi abuela", now=now)
    assert store.pick(now + 3600) is None  # delicate: never on their own


def test_when_words():
    now = datetime(2026, 12, 23, 12).timestamp()  # Wednesday
    assert mem.when_words(now - 3600, now) == "hoy"
    assert mem.when_words(now - DAY, now) == "ayer"
    assert mem.when_words(now - 2 * DAY, now) == "el lunes"
    assert mem.when_words(now - 8 * DAY, now) == "la semana pasada"
    assert mem.when_words(now - 300 * DAY, now) == "hace tiempo"


def test_every_chat_and_remark_is_complete():
    item = {"id": 1, "texto": "me gusta {el} café", "cuando": time.time()}
    for seed in range(60):
        random.seed(seed)
        lines = mem.memory_dialogue(item, NAMES)
        assert any("me gusta {el} café" in t.lower() for _, t, _ in lines)
        assert all(m in duo_mod.MOODS for _, _, m in lines)
    h = Humor(NAMES)
    for texts in [t for group in humor_mod.REMARKS.values() for t in group]:
        for i, text in enumerate(texts):
            for r in "AB":
                assert "{" not in h._fill(text, r)
    for mood in humor_mod.REMARKS:
        assert mood in humor_mod.HOW_ARE_YOU and humor_mod.SPEAK_MOOD[mood] in duo_mod.MOODS
        assert humor_mod.REST_FACE[mood] in {"", *duo_mod.VALID_FACES}


# ---- mood ------------------------------------------------------------------

def make_humor(idle=0.0, quiet=(23, 8)):
    return Humor(NAMES, quiet, idle=lambda: idle)


def test_caresses_make_it_cuddly_and_the_other_jealous():
    h = make_humor()
    now = at(18)
    h.observe("A", {"touch_pet_count": 5})  # first reading: only the baseline
    assert h.petted() is None
    h.observe("A", {"touch_pet_count": 7})
    assert h.petted() == "A"
    h.answered("A")
    assert h.petted() is None
    h.observe("A", {"touch_pet_count": 0})  # robot restarted
    h.observe("A", {"touch_pet_count": 1})
    assert h.petted() is None  # thanked a moment ago
    h.path.unlink()
    h.pet("A", 2, now=now)
    assert (h.mood("A", now), h.mood("B", now)) == ("mimoso", "celoso")
    assert h.mood("A", now + 4 * 3600 - 1) != "mimoso"


def test_mood_by_hour_and_time_alone():
    assert make_humor().mood("A", at(11)) == "animado"
    assert make_humor().mood("A", at(18)) == "tranquilo"
    assert make_humor().mood("A", at(15, 30)) == "dormido"
    assert make_humor().mood("A", at(22, 30)) == "dormido"
    assert make_humor(80 * 60).mood("A", at(18)) == "aburrido"
    assert make_humor(80 * 60).mood("B", at(18)) == "tranquilo"  # she lasts longer
    assert make_humor(5 * 3600).mood("B", at(18)) == "solo"
    assert make_humor(12 * 3600).mood("A", at(9, 5)) == "tranquilo"  # the night does not count
    h = make_humor(5 * 3600)
    h.company(at(17, 50))
    assert h.mood("A", at(18)) == "tranquilo"


def test_broken_mood_file_is_harmless():
    h = make_humor()
    for bad in ("{", "[]", '{"A": 3, "company": "x"}', '{"A": {"love": null, "t": 1}}'):
        h.path.write_text(bad, encoding="utf-8")
        assert h.mood("A", at(18)) == "tranquilo"
    h.pet("A")
    assert json.loads(h.path.read_text(encoding="utf-8"))["A"]["love"] == humor_mod.LOVE_PER_PET


# ---- inside the autopilot ----------------------------------------------------

def test_memory_orders_run(tmp_path, monkeypatch):
    auto, calls = make_autopilot(tmp_path, monkeypatch)
    O = duo_mod.Order  # noqa: E741
    done = auto.run_order(O("A", "recuerda", "me gusta el café", "x"), "A")
    assert calls[-1][1]["text"] == "Me acordaré: me gusta el café." and "café" not in done
    auto.run_order(O("B", "recuerdos", "", "x"), "B")
    assert calls[-1][1]["text"] == "Hoy me dijiste: me gusta el café."
    auto.run_order(O("A", "olvida", "all", "x"), "A")
    assert len(auto.memories.all()) == 1  # not by voice
    auto.run_order(O("A", "olvida", "last", "x"), "A")
    assert auto.memories.all() == []
    auto.run_order(O("A", "animo", "", "x"), "A")
    assert calls[-1][0] == "say"


def test_memory_and_remark_scenes(tmp_path, monkeypatch):
    auto, calls = make_autopilot(tmp_path, monkeypatch)
    monkeypatch.setattr(duo_mod.time, "sleep", lambda s: None)
    item = auto.memories.add("me gusta el café", now=time.time() - 7200)
    auto.last_memory = auto.humor.last_remark = -1e9

    def force(kind):
        monkeypatch.setattr(duo_mod.random, "choices", lambda kinds, weights: [kind] if kind in kinds else ["look"])

    force("recuerdo")
    assert auto.play_random() == "charla sobre un recuerdo"
    assert any("me gusta el café" in line["text"].lower() for line in calls[-1][1]["lines"])
    assert auto.memories.all()[0]["dicho"] > 0 and item["dicho"] == 0
    assert auto.play_random().startswith("mirada")  # not twice in a row
    force("humor")
    assert auto.play_random() == "comentario sobre su humor"
    assert auto.play_random().startswith("mirada")


def test_touching_the_head_to_talk_is_not_a_caress(tmp_path, monkeypatch):
    """25-dic: Claudia said "me hacía falta" instead of the time."""
    auto, calls = make_autopilot(tmp_path, monkeypatch)
    monkeypatch.setattr(duo_mod, "person_busy", lambda *a, **k: False)
    robot = auto.duo.clients["B"]
    count = {"n": 3}
    robot.audio_status = lambda timeout=None: {"ready": False, "touch_pet_count": count["n"]}
    robot.playback_status = lambda timeout=None: {"mic_state": robot.mic, "mic_recording_source": "touch", "playing": False}

    def tick():
        auto.voice.last_poll = 0.0
        return auto._voice_tick()

    assert tick() is False
    count["n"] = 4
    robot.mic = "recording"
    assert tick() is False
    robot.mic = "idle"
    assert tick() is False and not calls and "B" not in auto.humor.pending


def test_a_caress_gets_thanks_but_never_over_music(tmp_path, monkeypatch):
    auto, calls = make_autopilot(tmp_path, monkeypatch)
    monkeypatch.setattr(duo_mod, "person_busy", lambda *a, **k: False)
    robot = auto.duo.clients["A"]
    count = {"n": 3}
    robot.audio_status = lambda timeout=None: {"ready": False, "touch_pet_count": count["n"]}

    def tick():
        auto.voice.last_poll = 0.0
        return auto._voice_tick()

    assert tick() is False
    count["n"] = 4
    robot.mic = "recording"
    assert tick() is False and not calls  # maybe an order: wait
    robot.mic = "idle"
    assert tick() is False and not calls  # a question may still come
    auto.humor.pending["A"] -= duo_mod.CARESS_SETTLE_S
    assert tick() is True
    assert calls[-1][0] == "dialogue" and calls[-1][1]["lines"][0]["robot"] == "A"
    n = len(calls)
    auto.humor.last_thanks.clear()
    count["n"] = 5
    robot.playback_status = lambda timeout=None: {"mic_state": "idle", "playing": True}
    assert tick() is False and len(calls) == n
