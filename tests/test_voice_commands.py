import io
import time
import wave

from mcp_server import duo as duo_mod
from mcp_server.voice_commands import (Heard, VoiceListener, louder, parse_order, stands_out, time_in_words,
                                       wav_levels)


def order(text, need_name=True):
    o = parse_order(text, need_name=need_name)
    return None if o is None else (o.robot, o.command, o.arg)


def test_names_and_commands():
    assert order("David, baila") == ("A", "baila", "")
    assert order("Oye Leti, cuéntame un chiste.") == ("B", "chiste", "")
    assert order("Chicos, haced una foto") == ("both", "foto", "")
    assert order("Clod, ¿qué hora es?") == ("A", "hora", "")
    assert order("Leti, pon la luz roja") == ("B", "luz", "red")
    assert order("David, apaga las luces") == ("A", "luz", "off")
    assert order("Leti, azul") == ("B", "luz", "blue")
    assert order("David, ¿qué temperatura hace?") == ("A", "temperatura", "")
    assert order("Chicos, silencio") == ("both", "silencio", "")
    assert order("Chicos, despertad") == ("both", "despertar", "")
    assert order("Leti, miraos") == ("B", "miraos", "")
    assert order("David, mírame") == ("A", "mirame", "")
    assert order("David, cuéntame una noticia") == ("A", "noticia", "")
    assert order("Chicos, hablad entre vosotros") == ("both", "charla", "")
    assert order("¡Leti!") == ("B", None, "")
    assert order("¡Ay! ¡Club! ¡Payla!") == ("A", "baila", "")
    assert order("Leti, vaila") == ("B", "baila", "")
    assert order("¡Bordes! ¡Close! ¡Baila!") == ("A", "baila", "")
    assert order("David, sube el volumen") == ("A", "volumen", "up")
    assert order("Leti, habla más bajo") == ("B", "volumen", "down")
    assert order("Chicos, más alto") == ("both", "volumen", "up")
    assert order("baja el volumen") == (None, "volumen", "down")
    assert order("no se te oye") == (None, "volumen", "up")
    assert order("David, cuéntame un chiste") == ("A", "chiste", "")


def test_no_name_is_ignored_unless_touch():
    assert order("¡Baila!") == (None, "baila", "")  # mic cut the name off
    assert order("cuéntame un chiste") == (None, "chiste", "")
    assert order("hola") is None
    assert order("ayer en la tele bailaba muchísimo la gente") is None
    assert order("ayer vi a David en la tele y bailaba mucho") is None  # name too late
    assert order("baila", need_name=False) == (None, "baila", "")
    assert order("") is None


def test_time_in_words():
    assert time_in_words(17, 15) == "Son las cinco y cuarto de la tarde."
    assert time_in_words(13, 0) == "Es la una en punto de la tarde."
    assert time_in_words(9, 45) == "Son las diez menos cuarto de la mañana."
    assert time_in_words(12, 30) == "Son las doce y media del mediodía."
    assert time_in_words(22, 50) == "Son las once menos 10 de la noche."


def wav(seconds=1.5):
    buf = io.BytesIO()
    with wave.open(buf, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(16000)
        w.writeframes(b"\0\0" * int(16000 * seconds))
    return buf.getvalue()


class FakeRobot:
    def __init__(self):
        self.ready = False
        self.source = "voice"
        self.mic = "idle"
        self.recording = "none"
        self.calls = []

    def audio_status(self, timeout=None):
        return {"ready": self.ready, "source": self.source}

    def playback_status(self, timeout=None):
        return {"mic_state": self.mic, "playing": False, "mic_recording_source": self.recording}

    def get_audio(self):
        self.ready = False
        return wav()


def listener(robots, text="David, baila"):
    heard = []

    def transcribe(path):
        heard.append(path)
        return text

    vl = VoiceListener(lambda r: robots.get(r), transcribe, audio_dir=__import__("pathlib").Path("/tmp"), poll_s=0.5)
    return vl, heard


def poll_now(vl):
    vl.last_poll = 0.0
    return vl.poll()


def test_fresh_recording_is_heard():
    a, b = FakeRobot(), FakeRobot()
    vl, heard = listener({"A": a, "B": b})
    assert poll_now(vl) is None  # first check: both empty
    a.ready = True
    got = poll_now(vl)
    assert got is not None and got.robot == "A" and got.text == "David, baila"
    o = vl.order_for(got)
    assert (o.robot, o.command) == ("A", "baila")


def test_old_recording_after_a_scene_is_dropped():
    a, b = FakeRobot(), FakeRobot()
    vl, heard = listener({"A": a, "B": b})
    a.ready = True  # recorded during the scene
    vl.pause()
    assert poll_now(vl) is None
    assert not heard and not a.ready  # read and thrown away, not transcribed


def test_recording_in_progress_when_robots_stop_talking_is_dropped():
    a, b = FakeRobot(), FakeRobot()
    vl, heard = listener({"A": a, "B": b})
    b.mic = "recording"  # B is recording A's last line
    vl.pause()
    assert poll_now(vl) is None
    b.mic, b.ready = "idle", True
    assert poll_now(vl) is None
    assert not heard
    b.ready = True  # the next one is fine again
    assert poll_now(vl) is not None


def test_touch_recording_made_while_the_other_robot_talked_is_kept():
    a, b = FakeRobot(), FakeRobot()
    vl, heard = listener({"A": a, "B": b}, text="¿qué hora es?")
    poll_now(vl)
    b.ready, b.source = True, "touch"  # asked to B while A was answering
    vl.pause()
    got = poll_now(vl)
    assert got is not None and got.robot == "B" and vl.order_for(got).command == "hora"
    # Still recording when A finished: also kept.
    b.mic = "recording"
    vl.pause()
    assert poll_now(vl) is None
    b.mic, b.ready = "idle", True
    assert poll_now(vl) is not None
    # Too old: not a question any more.
    vl.last_seen_empty["B"] = time.monotonic() - 60
    b.ready = True
    vl.pause()
    assert poll_now(vl) is None


def test_levels_for_the_log():
    assert "voz 0.0000" in wav_levels(wav()) and wav_levels(b"nada") == ""


def test_the_touched_robot_answers_whatever_name_was_heard():
    vl, _ = listener({"A": FakeRobot(), "B": FakeRobot()})
    asked = lambda source, text: vl.order_for(Heard(robot="B", source=source, text=text)).robot
    assert asked("touch", "David, qué hora es.") == "B"
    assert asked("touch", "Chicos, bailad") == "both"
    assert asked("voice", "David, qué hora es.") == "A"  # no touch: the name decides


def test_the_robot_is_asked_to_record_a_short_answer(tmp_path, monkeypatch):
    """25-dic: "sí, sí" was too short to start the mic by itself."""
    auto, _ = make_autopilot(tmp_path, monkeypatch)
    monkeypatch.setattr(duo_mod.time, "sleep", lambda s: None)
    monkeypatch.setattr(duo_mod, "capture_ready_recording", lambda *a, **k: {"text": "Sí, sí."})
    robot = auto.duo.clients["A"]
    replies = [False, True]  # the mic is still being switched on the first time

    def listen_now(timeout=None):
        ok = replies.pop(0)
        robot.ready = ok
        return ok

    robot.listen_now = listen_now
    assert auto.wait_answer("A") == "Sí, sí." and not replies
    # A noise first, then the answer; and one that ends right at the limit.
    texts = ["", "Sí, sí."]
    monkeypatch.setattr(duo_mod, "capture_ready_recording", lambda *a, **k: {"text": texts.pop(0)})
    robot.ready = True
    assert auto.wait_answer("A") == "Sí, sí."
    texts[:] = ["No, no."]
    monkeypatch.setattr(duo_mod, "TITULAR_ANSWER_START_S", -1)
    assert auto.wait_answer("A") == "No, no."
    # Older firmware: asked once, then as before.
    calls = []
    robot.ready = False
    robot.listen_now = lambda timeout=None: calls.append(1)
    monkeypatch.setattr(duo_mod, "TITULAR_ANSWER_START_S", 0.05)
    assert auto.wait_answer("A") == "" and calls == [1]


def test_a_late_yes_or_no_to_the_headlines(tmp_path, monkeypatch):
    auto, _ = make_autopilot(tmp_path, monkeypatch)
    said = []
    monkeypatch.setattr(auto, "_speak", lambda robot, text, mood="": said.append(text))
    monkeypatch.setattr(auto, "tell_top_headlines", lambda speaker, more=False: f"más {speaker} {more}")
    late = lambda text: auto.run_order(parse_order(text), "A")
    assert late("David, no, no.") == "no entendida"  # nothing was asked
    auto.headline_unanswered = time.monotonic()
    assert late("David, no, no.") == "titulares: no quiere más"
    auto.headline_unanswered = time.monotonic()
    assert late("David, sí, sí.") == "más A True"
    assert late("David, sí, sí.") == "no entendida"  # already answered


def test_a_doubtful_no_is_asked_again(tmp_path, monkeypatch):
    """25-dic: "No, no, no, no" was not what the person had said."""
    auto, _ = make_autopilot(tmp_path, monkeypatch)
    path = tmp_path / "r.wav"
    path.write_bytes(wav())
    second = {"text": "Sí, sí."}
    monkeypatch.setattr(duo_mod.audio_processing, "transcribe_audio", lambda *a, **k: second)
    hiss = {"on": False}
    monkeypatch.setattr(duo_mod, "has_s_sound", lambda data: hiss["on"])
    sure = lambda text: auto.sure_answer("B", text, str(path))
    assert not sure("No, no, no, no.")  # the other hint says the opposite
    second["text"] = "No, no."
    assert sure("No, no.") and sure("Dame más titulares")
    assert not sure("Sí, sí.")
    hiss["on"] = True
    assert not sure("No, no.") and sure("Sí, sí.")
    assert duo_mod.parse_titular_answer("¿?") is None


def test_quiet_recordings_are_made_louder():
    def tone(level):
        buf = io.BytesIO()
        with wave.open(buf, "wb") as w:
            w.setnchannels(1)
            w.setsampwidth(2)
            w.setframerate(16000)
            w.writeframes(b"".join((level if i % 40 < 20 else -level).to_bytes(2, "little", signed=True)
                                   for i in range(16000)))
        return buf.getvalue()

    assert "voz 0.0800" in wav_levels(louder(tone(330)))
    assert louder(tone(6000)) == tone(6000)
    assert louder(wav()) == wav() and louder(b"nada") == b"nada"


def test_the_voice_of_an_answer_is_made_before_the_mic_goes_off(tmp_path, monkeypatch):
    auto, calls = make_autopilot(tmp_path, monkeypatch)
    steps = []
    auto.tools["say_ahead"] = lambda robot, text: steps.append(("ahead", robot, text))
    auto.duo.mics_paused = lambda robots: steps.append("mic") or __import__("contextlib").nullcontext()
    auto._speak("B", "Son las seis.")
    assert steps == [("ahead", "B", "Son las seis."), "mic"]
    assert calls[-1][0] == "say" and calls[-1][1]["text"] == "Son las seis."


def test_touch_needs_no_name_and_name_only_waits_for_followup():
    a, b = FakeRobot(), FakeRobot()
    vl, _ = listener({"A": a, "B": b}, text="baila")
    poll_now(vl)
    b.ready, b.source = True, "touch"
    got = poll_now(vl)
    o = vl.order_for(got)
    assert (o.robot, o.command) == ("B", "baila")
    b.source = "voice"
    b.ready = True
    got = poll_now(vl)
    got.text = "pues el otro dia estuve viendo como baila la gente"
    assert vl.order_for(got) is None  # no name, no touch, long phrase
    vl.call_back("B")
    b.ready = True
    got = poll_now(vl)
    o = vl.order_for(got)
    assert (o.robot, o.command) == ("B", "baila")


def test_offline_robot_is_skipped():
    class Off(FakeRobot):
        def audio_status(self, timeout=None):
            raise OSError("down")

    a = FakeRobot()
    vl, _ = listener({"A": a, "B": Off()})
    assert poll_now(vl) is None
    assert vl.offline_until["B"] > time.monotonic()


class FakeDuo:
    def send_own_colour(self, robot):
        pass

    forget_own_colour = send_own_colour

    def __init__(self):
        self.config = type("C", (), {"http_probe_timeout": 3.0})()
        self.clients = {"A": FakeRobot(), "B": FakeRobot()}
        self.lock = __import__("threading").Lock()
        self.last_op = ""
        self.leds = []
        self.moves = []

    def other(self, r):
        return "B" if r == "A" else "A"

    def mics_paused(self, robots):  # real one switches the mics off (19-dic)
        return __import__("contextlib").nullcontext()

    def client(self, r):
        return self.clients[r]

    def face(self, r, f):
        pass

    def led(self, r, rgb):
        self.leds.append((r, rgb))

    def move(self, r, x, y, speed=60):
        self.moves.append((r, x, y))


def make_autopilot(tmp_path, monkeypatch):
    calls = []
    tools = {name: (lambda name=name, **kw: calls.append((name, kw)) or "ok")
             for name in ("dialogue", "dance", "chain", "look", "gesture", "pose", "say", "find", "sound")}
    tools["photo"] = lambda **kw: calls.append(("photo", kw)) or "❌ La cámara no devolvió imagen"
    monkeypatch.setenv("STACKCHAN_DUO_AUTO_QUIET", "")
    auto = duo_mod.Autopilot(FakeDuo(), tools)
    auto.instance_lock = duo_mod.AutopilotLock(str(tmp_path / "lease.json"))
    return auto, calls


def test_orders_run_the_right_tools(tmp_path, monkeypatch):
    auto, calls = make_autopilot(tmp_path, monkeypatch)
    O = duo_mod.Order  # noqa: E741
    auto.run_order(O("A", "baila", "", "claude baila"), "A")
    assert calls[-1][0] == "dance" and calls[-1][1]["style"] in {**duo_mod.CHOREOGRAPHIES, **duo_mod.RANDOM_DANCES}
    auto.run_order(O("B", "chiste", "", "claudia chiste"), "B")
    lines = calls[-1][1]["lines"]
    assert calls[-1][0] == "dialogue" and lines[0]["robot"] == "B"
    auto.run_order(O("both", "luz", "red", "chicos luz roja"), "A")
    assert auto.duo.leds[-2:] == [("A", (255, 0, 0)), ("B", (255, 0, 0))]
    auto.run_order(O("A", "silencio", "", "claude silencio"), "A")
    assert auto.paused_until > time.monotonic()
    auto.run_order(O("A", "despertar", "", "claude despertad"), "A")
    assert auto.paused_until == 0.0
    auto.run_order(O("B", None, "", "claudia"), "B")
    assert calls[-1][1]["text"] == "¿Sí? Dime." and auto.voice.followup["B"] > time.monotonic()
    auto.run_order(O("A", "foto", "", "claude foto"), "A")
    assert calls[-1][0] == "say" and "cámara" in calls[-1][1]["text"]
    auto.run_order(O("A", "mirame", "", "claude mirame"), "A")
    assert auto.duo.moves[-1] == ("A", 0.0, 40)
    auto.run_order(O("A", "hora", "", "claude que hora es"), "A")
    assert calls[-1][1]["text"].startswith(("Son las", "Es la"))


def test_voice_tick_runs_an_order_from_a_fresh_recording(tmp_path, monkeypatch):
    auto, calls = make_autopilot(tmp_path, monkeypatch)
    monkeypatch.setattr(duo_mod, "person_busy", lambda *a, **k: False)
    auto.voice.transcribe = lambda path: "Leti, baila"
    auto.voice.audio_dir = tmp_path
    auto.voice.poll_s = 0.5
    assert auto._voice_tick() is False  # first check: nothing ready
    auto.duo.clients["B"].ready = True
    auto.voice.last_poll = 0.0
    assert auto._voice_tick() is True
    assert calls[-1][0] == "dance"
    assert "baila" in auto.last_order


def test_volume_order_and_wav_scaling(tmp_path, monkeypatch):
    monkeypatch.setattr(duo_mod, "VOLUME_FILE", tmp_path / "vol.json")
    auto, calls = make_autopilot(tmp_path, monkeypatch)
    O = duo_mod.Order  # noqa: E741
    assert duo_mod.get_volume("A") == 100
    auto.run_order(O("A", "volumen", "up", "claude sube"), "A")
    assert duo_mod.get_volume("A") == 120 and duo_mod.get_volume("B") == 100
    auto.run_order(O("both", "volumen", "down", "chicos baja"), "B")
    assert (duo_mod.get_volume("A"), duo_mod.get_volume("B")) == (100, 80)
    duo_mod.set_volume("B", 999)
    assert duo_mod.get_volume("B") == 200
    src = tmp_path / "x.wav"
    with wave.open(str(src), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(16000)
        # 100 ms quiet (+-1000), then a loud peak (30000) at the very end.
        quiet = [1000, -1000] * 800
        w.writeframes(b"".join(int(v).to_bytes(2, "little", signed=True) for v in quiet + [30000]))
    out = duo_mod.scale_wav(src, 1.5)
    with wave.open(str(out)) as w:
        data = w.readframes(w.getnframes())
    vals = [int.from_bytes(data[i:i + 2], "little", signed=True) for i in range(0, len(data), 2)]
    assert vals[:800] == [1500, -1500] * 400  # quiet part: full gain
    # Soft limiter (19-dic crackle fix): the peak is turned down to the
    # ceiling instead of being clipped flat at 32767.
    assert max(abs(v) for v in vals) <= duo_mod.LIMIT_CEILING
    assert vals[-1] > 20000
    assert duo_mod.scale_wav(src, 1.0) == src


def test_misheard_orders_19dic():
    # Heard on the robots on 19-dic
    assert order("¡Maila!") == (None, "baila", "")
    assert order("Hablas entre vosotros.") == (None, "charla", "")
    assert order("Chicos, habla centra vosotros.") == ("both", "charla", "")
    assert order("David, baila") == ("A", "baila", "")
    assert order("Leti, cuentame un chistes") == ("B", "chiste", "")
    assert order("David, mailad") == ("A", "baila", "")
    # still not orders
    assert order("ayer en la tele bailaba muchísimo la gente") is None
    assert order("¡Maila!", need_name=False) == (None, "baila", "")


def test_whisper_made_up_phrases_are_ignored():
    assert order("Subtítulos por la comunidad de Amara.org", need_name=False) is None
    assert order("Subtítulos realizados por la comunidad de Amara.org", need_name=False) is None
    assert order("¡Suscríbete!", need_name=False) is None
    assert order("www.mooji.org", need_name=False) is None
    assert order("David, Leti, chicos: baila, bailad, hablad entre vosotros", need_name=False) is None


def test_titular_answer_23dic():
    p = duo_mod.parse_titular_answer
    assert p("Sí, sí.") == "yes" and p("No, no.") == "no"
    assert p("Sí, sí, cuéntamelo") == "yes" and p("sí") == "yes"
    # heard on 23-dic: the end of the robot's own question, not an answer
    assert p("para que la gente no entiturala ahí.") is None
    # heard on 24-dic: the person asked for it in their own words
    assert p("Cuéntame un titular de ahí. Se está atacando. Cuéntame un titular de ahí.") == "yes"
    assert p("No estamos un titular de hoy. Sí.") == "yes"
    assert p("No, ahora no me apetece nada") == "no"
    assert p("dame un titular") == "yes"
    assert p("Sí, sí, sí.") == "yes"
    assert p("") is None


def test_top_headlines_order_24dic(tmp_path, monkeypatch):
    auto, calls = make_autopilot(tmp_path, monkeypatch)
    said = []
    monkeypatch.setattr(auto, "_speak", lambda robot, text, mood="": said.append((robot, text)))
    monkeypatch.setattr(duo_mod, "fetch_all_headlines", lambda url: [f"Noticia {i}" for i in range(1, 13)])
    monkeypatch.setattr(duo_mod, "remember_told", lambda title: None)
    monkeypatch.setattr(duo_mod, "fetch_random_headline", lambda url: "Una sola")
    asked = []
    monkeypatch.setattr(auto, "ask_quietly", lambda robot, text: asked.append(text))
    answers = ["Sí, sí.", "No, no."]
    monkeypatch.setattr(auto, "wait_answer", lambda robot: answers.pop(0))
    o = parse_order("David, cuéntame los titulares del día")
    assert o.command == "noticia"
    assert auto.run_order(o, "A") == "titulares del día (10)"
    texts = [t for _, t in said]
    assert texts[0] == "Estos son los cinco titulares principales de hoy."
    assert texts[1:6] == [f"{w}: Noticia {i}." for i, w in enumerate(["Uno", "Dos", "Tres", "Cuatro", "Cinco"], 1)]
    assert asked[0] == "¿Quieres cinco titulares más? Dime: sí, sí. O: no, no."
    assert texts[6] == "Ahí van cinco más." and texts[7] == "Uno: Noticia 6."
    assert asked[1] == "¿Quieres dos titulares más? Dime: sí, sí. O: no, no."
    assert texts[-1] == "Vale. Si luego quieres más, dime: David, dame cinco titulares más."
    said.clear()
    auto.run_order(parse_order("David, dame un titular"), "A")
    assert said == [("A", "Ahí va: Una sola.")]
    assert parse_order("David, los cinco principales").command == "noticia"


def test_top_headlines_end_of_page(tmp_path, monkeypatch):
    auto, calls = make_autopilot(tmp_path, monkeypatch)
    said = []
    monkeypatch.setattr(auto, "_speak", lambda robot, text, mood="": said.append(text))
    monkeypatch.setattr(duo_mod, "fetch_all_headlines", lambda url: ["N1", "N2", "N3", "N4", "N5", "N6"])
    monkeypatch.setattr(duo_mod, "remember_told", lambda title: None)
    monkeypatch.setattr(auto, "ask_quietly", lambda robot, text: None)
    monkeypatch.setattr(auto, "wait_answer", lambda robot: "dame más titulares")
    assert auto.run_order(parse_order("David, las noticias de hoy"), "A") == "titulares del día (6)"
    assert said[-3:] == ["Ahí va la última.", "Uno: N6.", "Y esos son todos los de la portada."]


def test_more_headlines_as_answer_and_as_order_24dic(tmp_path, monkeypatch):
    auto, calls = make_autopilot(tmp_path, monkeypatch)
    said = []
    monkeypatch.setattr(auto, "_speak", lambda robot, text, mood="": said.append(text))
    monkeypatch.setattr(duo_mod, "fetch_all_headlines", lambda url: [f"N{i}" for i in range(1, 13)])
    monkeypatch.setattr(duo_mod, "remember_told", lambda title: None)
    monkeypatch.setattr(auto, "ask_quietly", lambda robot, text: None)
    answers = ["Dame cinco titulares más.", ""]  # yes, then nothing heard
    monkeypatch.setattr(auto, "wait_answer", lambda robot: answers.pop(0))
    assert auto.run_order(parse_order("David, cuéntame los titulares del día"), "A") == "titulares del día (10)"
    assert said[-1] == "No te he oído. Si quieres más, dime: David, dame cinco titulares más."
    said.clear()
    answers[:] = ["no, no"]
    o = parse_order("David, dame cinco titulares más")
    assert o.command == "noticia"
    assert auto.run_order(o, "A") == "titulares del día (11-12)"
    assert said[:2] == ["Ahí van dos más.", "Uno: N11."]
    assert said[-1] == "Y esos son todos los de la portada."


def test_david_leti_and_what_whisper_makes_of_them():
    for said in ("David", "Davit", "Dávid", "Davi", "Dabid", "Deivid", "Oye, David", "Da vid", "Avid"):
        assert order(f"{said}, ¿qué hora es?") == ("A", "hora", ""), said
        assert order(f"{said}, baila") == ("A", "baila", ""), said
    for said in ("Leti", "Letti", "Lety", "Letty", "Leticia", "Yeti", "Beti", "Oye, Leti", "Le ti", "Eti"):
        assert order(f"{said}, ¿qué hora es?") == ("B", "hora", ""), said
        assert order(f"{said}, baila") == ("B", "baila", ""), said
    assert order("¡David!") == ("A", None, "")
    assert order("¡Leti!") == ("B", None, "")
    # Ordinary words that look alike are not the name.
    assert order("la libreta y la carta de ayer") is None
    assert order("ayer hablé con Leti de lo que baila la gente") is None


def test_the_old_names_still_work():
    # Until 25-dic: Claudio and Claudia, which differ in one vowel.
    for said in ("Claudio, baila", "Oye Claudio, baila", "Claude, baila", "Oye, Claude, baila",
                 "Cláudio, baila", "Glaudio, baila", "Audio, baila"):
        assert order(said) == ("A", "baila", ""), said
    for said in ("Claudia, baila", "Oye Claudia, baila", "Claudía, baila", "Glaudia, baila"):
        assert order(said) == ("B", "baila", ""), said
    # The last vowel was lost: whoever heard it answers, whatever the order.
    assert order("Claudi, pon la luz roja por favor") == (None, "luz", "red")
    assert order("Claudi, recuerda que me gusta el té") == (None, "recuerda", "me gusta el té")
    assert order("¡Claudi!") == (None, None, "")
    for mic in ("A", "B"):
        got = VoiceListener(lambda r: None, lambda p: "", None).order_for(Heard(robot=mic, source="voice", text="Claudi, ¿cómo estás?"))
        assert (got.robot, got.command) == (mic, "animo")
    # "audio" is a normal word: only the very first one can be the name.
    assert order("se oye el audio de la tele muy alto hoy") is None


def test_a_slow_silent_job_does_not_make_an_order_old(monkeypatch):
    # 26-dic: the cat look (photos) kept the listener away and the order was dropped.
    from mcp_server import voice_commands
    for idle, gap, kept in ((600.0, 8.0, True), (2.0, 8.0, False), (600.0, 45.0, False)):
        monkeypatch.setattr(voice_commands, "seconds_idle", lambda idle=idle: idle)
        a = FakeRobot()
        vl, _ = listener({"A": a, "B": FakeRobot()})
        assert poll_now(vl) is None
        vl.last_seen_empty["A"] = time.monotonic() - gap
        a.ready = True
        assert (poll_now(vl) is not None) is kept


def test_only_a_voice_over_the_room_is_boosted_without_a_touch():
    def clip(*levels):
        buf = io.BytesIO()
        with wave.open(buf, "wb") as w:
            w.setnchannels(1)
            w.setsampwidth(2)
            w.setframerate(16000)
            for level in levels:
                w.writeframes((level.to_bytes(2, "little", signed=True)
                               + (-level).to_bytes(2, "little", signed=True)) * 4000)
        return buf.getvalue()

    assert stands_out(clip(30, 30, 600, 30))  # an order from across the room
    assert not stands_out(clip(200, 200, 300, 200))  # steady noise
    assert not stands_out(b"nada")


def test_churus_and_clothes_need_the_name():
    from mcp_server.voice_commands import parse_order

    for text, command, arg in (("David, toma un churu", "churu", ""), ("Leti, ¿quieres un churro?", "churu", ""),
                               ("Leti, ponte la bufanda", "ropa", "bufanda"), ("David, quítate el gorro", "ropa", "nada"),
                               ("David, ponte el gorro de fiesta", "ropa", "fiesta")):
        order = parse_order(text)
        assert (order.command, order.arg) == (command, arg), text
    # People say this to the cats and to each other all day long.
    assert parse_order("¿Quieres un churu?") is None
    assert parse_order("Ponte el gorro") is None
    # Ordinary talk to them that only looks like it.
    for text in ("David, hoy tengo mucho curro", "Leti, el dentista me ha puesto una corona"):
        order = parse_order(text)
        assert order is None or order.command not in {"churu", "ropa"}, text
    assert parse_order("David, baila con la bufanda").command == "baila"
    assert parse_order("David, ponte la bufanda sin prisa").arg == "bufanda"


def test_weather_orders():
    for text, robot, day in (
            ("David, ¿qué tiempo hace hoy?", "A", "hoy"), ("Leti, ¿qué tiempo hará mañana?", "B", "manana"),
            ("Leti, ¿qué tiempo hace?", "B", "hoy"), ("David, qué tiempo ara mañana", "A", "manana"),
            ("¿Qué tiempo hace hoy?", None, "hoy"), ("tiempo hará mañana", None, "manana"),
            ("David, ¿qué tiempo va a hacer hoy y mañana?", "A", "los dos"), ("Leti, dime el tiempo de mañana", "B", "manana"),
            ("David, ¿va a llover esta mañana?", "A", "hoy"), ("Leti, ¿qué temperatura hará mañana?", "B", "manana"),
            ("David, ¿qué tiempo hará el sábado?", "A", "otro"), ("David, ¿qué tiempo hará pasado mañana?", "A", "otro")):
        o = parse_order(text)
        assert o and (o.robot, o.command, o.arg) == (robot, "tiempo", day), text


def test_not_weather_orders():
    assert parse_order("David, ¿qué temperatura hace?").command == "temperatura"
    assert parse_order("David, ¿qué hora es?").command == "hora"
    assert parse_order("Leti, recuerda que mañana hará frío").command == "recuerda"
    for text in ("va a llover", "cuánto tiempo hace", "hace tiempo ya", "no sé qué tiempo hará mañana en casa de mi madre"):
        assert parse_order(text) is None, text
    assert parse_order("David, cuánto tiempo hace que llueve").command != "tiempo"


def test_weather_order_goes_to_the_weather(tmp_path, monkeypatch):
    auto = make_autopilot(tmp_path, monkeypatch)
    auto = auto[0] if isinstance(auto, tuple) else auto
    told = []
    monkeypatch.setattr(auto.weather, "tell", lambda robot, day: told.append((robot, day)) or "ok")
    auto.run_order(parse_order("Leti, ¿qué tiempo hará mañana?"), "A")
    auto.run_order(parse_order("¿Qué tiempo hace hoy?"), "A")
    auto.run_order(parse_order("Chicos, ¿qué tiempo hace hoy?"), "B")
    assert told == [("B", "manana"), ("A", "hoy"), ("B", "hoy")]


def test_orders_in_the_quiet_hours(tmp_path, monkeypatch):
    auto, calls = make_autopilot(tmp_path, monkeypatch)
    monkeypatch.setattr(duo_mod, "person_busy", lambda *a, **k: False)
    monkeypatch.setattr(auto, "in_quiet_hours", lambda: True)
    monkeypatch.setattr(auto, "thank_caress", lambda: calls.append(("caress", {})) or True)
    auto.voice.audio_dir = tmp_path
    auto.voice.poll_s = 0.5

    def say(text, source="voice"):
        calls.clear()
        monkeypatch.setattr(auto.voice, "poll", lambda: text and Heard("B", source, text))
        return auto._voice_tick(), [c[0] for c in calls]
    assert say("Leti, baila") == (True, ["dance"])
    assert say("baila", "touch") == (True, ["dance"])
    for noise in ("¡Baila!", "David, no vuelvas a llamarme nunca", "Buenos días", None):
        assert say(noise) == (False, []), noise  # nothing of their own, nothing for the TV
    assert say("Leti") == (True, ["say"])  # "¿Sí? Dime."
    assert say("baila") == (True, ["dance"])


def test_subtitle_credits_are_not_an_order_even_with_a_touch():  # Leti answered this one, 1-ene
    text = "Subtítulos en español de la Iglesia de Jesucristo de los Últimos días"
    assert parse_order(text, need_name=False) is None


def test_followup_for_the_other_robot_whose_name_was_cut():
    """1-ene: after Leti's "¿Sí? Dime.", "David, ¿qué hora es?" reached her without the name."""
    said = {"A": "Sí, dime. David, ¿qué hora es?", "B": "¿qué hora es?"}
    for first_dropped, text, quick, who in ((True, said["A"], True, "A"), (False, said["A"], True, "A"),
                                            (True, "Sí, dime. ¿Qué hora es?", True, "B"),
                                            (True, "Leti, David, ¿qué hora es?", True, "B"),
                                            (True, said["A"], False, "B")):
        a, b = FakeRobot(), FakeRobot()
        vl, _ = listener({"A": a, "B": b}, text=text)
        vl.quick = lambda quick=quick: quick
        vl.call_back("B")
        a.ready, vl.drop_next["A"] = True, True
        vl.need_reset = False
        if first_dropped:
            assert vl._poll_robot("A") is None
        got = vl.order_for(Heard(robot="B", source="voice", text=said["B"]))
        assert (got.robot, got.command) == (who, "hora")


def test_half_heard_temperature():
    assert order("Leti, ¿qué tempera te hace?") == ("B", "temperatura", "")


def test_a_short_order_without_name_waits_for_the_other_recording():
    """1-ene 21:46: no call before, and David was still recording."""
    a, b = FakeRobot(), FakeRobot()
    vl, _ = listener({"A": a, "B": b}, text="son veinticuatro grados David qué hora es")
    vl.quick = lambda: True
    vl.quiet_since = time.monotonic()  # a robot has just talked
    a.mic = "recording"
    states = iter(["recording", "recording", "idle"])

    def playback(timeout=None):
        a.mic = next(states, "idle")
        a.ready = a.mic == "idle"
        return {"mic_state": a.mic, "playing": False}
    a.playback_status = playback
    got = vl.order_for(Heard(robot="B", source="voice", text="¿qué hora eres?"))
    assert (got.robot, got.command) == ("A", "hora")
    a.playback_status = lambda timeout=None: {"mic_state": "idle", "playing": False}
    a.ready = False
    assert vl.order_for(Heard(robot="B", source="voice", text="¿qué hora es?")).robot == "B"
    vl.followup["B"] = time.monotonic() + 5  # touched: always the touched one
    assert vl.order_for(Heard(robot="B", source="touch", text="¿qué hora es?")).robot == "B"


def test_a_robots_answer_is_not_an_order():
    from mcp_server.voice_commands import is_echo
    said = "Son las diez menos 8 de la noche."
    assert is_echo("Son las diez menos ocho de la noche.", said)
    assert not is_echo("Son las diez menos ocho de la noche. Leti, ¿qué temperatura hace hoy aquí?", said)
    assert not is_echo("Leti, ¿qué hora es?", said) and not is_echo("sí, sí", "sí, sí")


def test_no_waiting_for_the_other_mic_if_nobody_has_talked():
    a, b = FakeRobot(), FakeRobot()
    vl, _ = listener({"A": a, "B": b})
    vl.quick, a.mic = lambda: True, "recording"
    t0 = time.monotonic()
    vl.quiet_since = t0 - 60
    assert vl.order_for(Heard(robot="B", source="voice", text="¿qué hora es?")).robot == "B"
    assert time.monotonic() - t0 < 0.3


def test_an_order_not_understood_is_looked_up_in_the_other_recording():
    """1-ene 21:56: David heard "¿qué habrás?" for "¿qué hora es?"."""
    for other_text, source, seen, command in (
            ("David, ¿qué hora es?", "voice", True, "hora"), ("¿qué hora es?", "voice", True, "hora"),
            ("Leti, ¿qué hora es?", "voice", True, None), ("qué habrás", "voice", True, None),
            ("David, ¿qué hora es?", "touch", True, None), ("David, ¿qué hora es?", "voice", False, None)):
        a, b = FakeRobot(), FakeRobot()
        vl, _ = listener({"A": a, "B": b}, text=other_text)
        vl.quick = lambda: True
        b.ready = True
        vl.last_seen_empty["B"] = time.monotonic() if seen else 0.0
        vl.drop_next["B"] = False
        got = vl.order_for(Heard(robot="A", source=source, text="David, ¿qué haces raro?"))
        assert (got.robot, got.command) == ("A", command), (other_text, source, seen)
    got = vl.order_for(Heard(robot="A", source="voice", text="David"))
    assert got.command is None and b.ready  # only the name: "¿Sí? Dime." at once


def test_a_question_right_after_an_answer_is_not_lost():
    """1-ene 22:02: "David, ¿qué hora es?" repeated at once was thrown away twice."""
    for text, since, quick, want in (
            ("Son las diez y dos de la noche. David, ¿qué hora es?", 3, True, "David, ¿qué hora es?"),
            ("David, ¿qué hora es?", 3, True, "David, ¿qué hora es?"),
            ("Son las diez y dos de la noche.", 3, True, None), ("David, qué bien", 3, True, None),
            ("David, ¿qué hora es?", 60, True, None), ("David, ¿qué hora es?", 3, False, None)):
        a = FakeRobot()
        vl, _ = listener({"A": a}, text=text)
        vl.quick = lambda quick=quick: quick
        a.mic = "recording"
        vl.poll()
        vl.answered_at = time.monotonic() - since
        guessed = []
        vl.on_recording = lambda *args: guessed.append(args[:2])
        a.mic, a.ready = "idle", True
        got = poll_now(vl)
        assert (got and got.text) == want, text
        assert ("A" in vl.dropped) == (want is None)
        assert guessed == ([("A", "voice")] if quick and since < 15 else [])


def test_time_misheard_by_whisper():
    assert parse_order("David, ¿qué verás?").command == parse_order("David, ¿qué habrás?").command == "hora"
    assert parse_order("¿Qué verás?") is None
    assert parse_order("David, ¿qué verás mañana?").command != "hora"


def test_only_an_answer_without_names_lets_the_next_question_through(tmp_path, monkeypatch):
    auto, _ = make_autopilot(tmp_path, monkeypatch)
    monkeypatch.setattr(duo_mod, "person_busy", lambda *a, **k: False)
    for answer, ok in (("Son las diez y dos.", True), ("Leti, baila conmigo.", False), (None, False)):
        def run(order, robot, answer=answer):
            if answer:
                auto.last_said = (answer, time.monotonic() + 0.001)
            return "ok"
        monkeypatch.setattr(auto, "run_order", run)
        monkeypatch.setattr(auto.voice, "poll", lambda: Heard("A", "touch", "David, ¿qué hora es?"))
        auto.last_said = ("", 0.0)
        assert auto._voice_tick()
        assert (auto.voice.answered_at > 0) == ok


def test_thanks_made_up_from_a_noise_gets_no_answer():  # 2-ene 02:15: "¿Sí? Dime." at night
    for text in ("¡Gracias!", "Muchas gracias."):
        assert parse_order(text, need_name=False) is None
    assert parse_order("Leti", need_name=False) is not None
    assert parse_order("Leti, gracias").robot == "B"


def test_a_touch_with_only_noise_gets_no_answer(tmp_path, monkeypatch):
    """2-ene 17:20: Leti, touched by nobody, answered the noise of the keyboard."""
    auto, calls = make_autopilot(tmp_path, monkeypatch)
    monkeypatch.setattr(duo_mod, "person_busy", lambda *a, **k: False)
    monkeypatch.setattr(auto, "in_quiet_hours", lambda: False)
    auto.voice.audio_dir = tmp_path

    def say(text, source="touch"):
        calls.clear()
        monkeypatch.setattr(auto.voice, "poll", lambda: Heard("B", source, text))
        return auto._voice_tick(), [c[0] for c in calls]
    for noise in ("No, no, no, no, no, no,", "¡Shhh!", "Está instalado el aviso de Amazon en los robots."):
        assert say(noise) == (False, []), noise
    assert say("baila") == (True, ["dance"])
    assert say("Leti, el cielo es de queso") == (True, ["say"])  # called by her name
    assert say("Leti") == (True, ["say"])
    assert say("el cielo es de queso") == (True, ["say"])  # right after "¿Sí? Dime."
    auto.headline_unanswered = time.monotonic()
    assert say("no, no") == (True, ["say"])


def test_the_touched_robot_answers_although_the_other_finishes_first():  # 2-ene 18:26
    a, b = FakeRobot(), FakeRobot()
    vl, heard = listener({"A": a, "B": b}, text="¿qué hora es?")
    assert poll_now(vl) is None
    a.ready, b.mic, b.recording = True, "recording", "touch"  # David has it, Leti is still recording
    assert poll_now(vl) is None and heard
    b.ready, b.source, b.mic, b.recording = True, "touch", "idle", "none"
    got = poll_now(vl)
    assert got is not None and got.robot == "B" and vl.order_for(got).robot == "B"
    # Both ready in the same check, David first.
    assert poll_now(vl) is None
    a.ready = b.ready = True
    assert poll_now(vl).robot == "B"


def test_a_touch_on_the_other_robot_does_not_take_an_order_with_the_name():
    a, b = FakeRobot(), FakeRobot()
    vl, _ = listener({"A": a, "B": b}, text="David, ¿qué hora es?")
    poll_now(vl)
    a.ready, b.mic, b.recording = True, "recording", "touch"  # maybe a touch nobody made
    got = poll_now(vl)
    assert got is not None and vl.order_for(got).robot == "A"


def test_without_a_touch_the_first_one_still_answers():
    a, b = FakeRobot(), FakeRobot()
    vl, _ = listener({"A": a, "B": b}, text="¿qué hora es?")
    poll_now(vl)
    a.ready, b.mic, b.recording = True, "recording", "voice"
    got = poll_now(vl)
    assert got is not None and got.robot == "A"
