"""The robots play against each other (autopilot scenes)."""

import contextlib
import random
import re
import threading
import time

import pytest

from mcp_server import duo as duo_mod
from mcp_server import games as g
from mcp_server import robot_games as rg
from mcp_server.voice_commands import is_hallucination, parse_order


class FakeClient:
    def __init__(self, shown, robot):
        self.shown, self.robot = shown, robot

    def audio_status(self, timeout):
        return {}

    def show_message(self, text, title, seconds, retro):
        assert retro  # black screen, green letters
        self.shown.append((self.robot, title, text, seconds))
        return {"success": True}


class FakeDuo:
    def __init__(self):
        self.shown, self.lock = [], threading.Lock()
        self.colour = {"A": (0, 0, 255), "B": (255, 0, 255)}

    def client(self, robot):
        return FakeClient(self.shown, robot)

    def other(self, robot):
        return "B" if robot == "A" else "A"

    def face(self, *a):
        pass

    led = face

    @contextlib.contextmanager
    def mics_paused(self, robots):
        yield


def make(monkeypatch):
    waits, said = [], []
    monkeypatch.setattr(time, "sleep", waits.append)
    monkeypatch.setattr(rg, "voice_log", lambda m: None)
    duo = FakeDuo()
    games = g.Games(duo, lambda robot, text, mood, wait: said.append((robot, text, mood)) or "ok",
                    lambda **k: "ok", lambda **k: "ok")
    return rg.RobotGames(games, {"A": "David", "B": "Leti"}), duo.shown, said, waits


def test_board_is_straight_ascii_that_fits_the_screen():
    text = rg.board_text(list("XXXOO    "))
    lines = text.split("\n")
    assert lines[0] == "" and len(lines) == 6 and text.isascii()  # 160 px below the title, 24 px a line
    assert {len(line) for line in lines[1:]} == {18}              # 26 fit
    assert lines[1].strip() == "[X]|[X]|[X]"
    assert lines[2].strip() == "---+---+---" and lines[3][7:] == " O | O |   "


def test_every_move_is_shown_and_games_end_well(monkeypatch):
    results = set()
    for seed in range(150):
        random.seed(seed)
        robots, shown, said, waits = make(monkeypatch)
        result = robots.three()
        boards = [text for robot, _, text, _ in shown if robot == "A"]
        assert boards == [text for robot, _, text, _ in shown if robot == "B"]
        assert 5 <= len(boards) <= 9
        for n, text in enumerate(boards, 1):  # one more mark each time, taking turns
            assert len(re.findall("[XO]", text)) == n
            assert abs(text.count("X") - text.count("O")) <= 1
        assert all(seconds == 2 for *_, seconds in shown) and sum(w > 2 for w in waits) >= len(boards)
        assert ("[" in boards[-1]) == ("empate" not in result)
        assert len(said) <= 13 and all(mood in duo_mod.MOODS for *_, mood in said)
        results.add(result.splitlines()[0].split(": ")[1])
    assert results == {"empate", "gana David", "gana Leti"}


def test_rps_between_them(monkeypatch):
    for seed in range(100):
        random.seed(seed)
        robots, shown, said, _ = make(monkeypatch)
        result = robots.rps()
        a, b = map(int, re.search(r"David (\d), Leti (\d)", result).groups())
        assert max(a, b) <= rg.WINS_NEEDED and len(shown) // 2 <= rg.MAX_ROUNDS
        wins = [0, 0]
        for (_, _, x, _), (_, _, y, _) in zip(shown[::2], shown[1::2]):
            assert len(x) <= 12  # drawn in big letters
            if x != y:
                wins[0 if g.BEATS[x.lower()] == y.lower() else 1] += 1
        assert wins == [a, b]
        assert all(mood in duo_mod.MOODS for *_, mood in said)


def test_end_phrases_do_not_repeat():
    for lines in (rg.WIN_LINES, rg.LOSE_LINES, rg.DRAW_LINES, rg.DRAW_REPLIES):
        phrases = rg.Phrases(lines)
        said = [phrases.next() for _ in range(len(lines) * 20)]
        assert sorted(said[:len(lines)]) == sorted(lines)
        assert all(a != b for a, b in zip(said, said[1:], strict=False))
    assert all(line.count("{}") == 1 for line in rg.WIN_LINES)


def test_a_game_asked_for_waits_and_their_own_ends(monkeypatch):
    """26-dic: a quick call from another chat ended the game that the person had asked for."""
    robots, shown, _, _ = make(monkeypatch)
    monkeypatch.setattr(g, "voice_log", lambda m: None)
    monkeypatch.setattr(g, "is_autopilot_thread", lambda: True)
    busy = iter([False, False, True, True, True])
    monkeypatch.setattr(g, "person_busy", lambda recent_s=3.0: next(busy, False))
    assert "terminado antes" not in robots.rps() and shown
    shown.clear()
    monkeypatch.setattr(g, "person_busy", lambda recent_s=3.0: True)
    assert "terminado antes" in robots.three(asked=False) and not shown
    monkeypatch.setattr(g, "GIVE_WAY_MAX_S", 0.05)
    assert "terminado antes" in robots.three() and not shown  # busy for too long
    assert g._game_lock.acquire(blocking=False)
    g._game_lock.release()


def test_spoken_order():
    def order(text, **kw):
        o = parse_order(text, **kw)
        return o and (o.robot, o.command, o.arg)
    assert order("David, jugad") == ("A", "juegan", "")
    assert order("Jugad entre vosotros.") == (None, "juegan", "")
    assert order("Chicos, jugad a tres en raya") == ("both", "juegan", "raya")
    assert order("Leti, jugad al 3 en raya entre vosotros") == ("B", "juegan", "raya")
    assert order("Juga, está interesante.", need_name=False) == (None, "juegan", "")  # heard 26-dic
    assert order("Chicos, jugad a piedra, papel o tijera") == ("both", "juegan", "piedra")
    # With the person, as before:
    assert order("Chicos, jugad conmigo")[1] == "juego"
    assert order("Chicos, jugad al trivial")[1] == "trivial"
    assert order("David, ¿jugamos?")[1] == "juego"
    assert order("David, piedra, papel o tijera")[1] == "piedra"
    assert order("Chicos, hablad entre vosotros")[1] == "charla"
    assert order("Ayer jugamos al fútbol entre los dos equipos del barrio") is None
    assert not is_hallucination("David, jugad entre vosotros a tres en raya")


def test_spoken_order_plays(monkeypatch):
    monkeypatch.setenv("STACKCHAN_VOICE_COMMANDS", "0")
    played = []
    tools = {k: (lambda k=k, asked=True: played.append(k) or f"{k}\nlog") for k in ("robots_rps", "robots_three")}
    auto = duo_mod.Autopilot(FakeDuo(), tools)
    for text in ("Chicos, jugad a tres en raya", "Chicos, jugad", "Chicos, jugad"):
        auto.run_order(parse_order(text), "A")
    assert played == ["robots_three", "robots_rps", "robots_three"]


@pytest.mark.parametrize("first", ["robots_rps", "robots_three"])
def test_autopilot_alternates_the_two_games(monkeypatch, first):
    monkeypatch.setenv("STACKCHAN_VOICE_COMMANDS", "0")
    played = []
    tools = {k: (lambda k=k, asked=True: played.append(k) or f"{k}\nlog") for k in ("robots_rps", "robots_three")}
    tools["look"] = lambda **k: "ok"
    auto = duo_mod.Autopilot(FakeDuo(), tools)
    monkeypatch.setattr(duo_mod.time, "sleep", lambda s: None)
    monkeypatch.setattr(duo_mod.random, "choices",
                        lambda kinds, weights: ["juego"] if "juego" in kinds else ["look"])
    auto.next_game = first
    assert auto.play_random().startswith("mirada")  # not right after the start
    for _ in range(2):
        auto.last_game = -1e9
        auto.play_random()
        assert auto.play_random().startswith("mirada")  # and not twice in a row
    assert played == [first, "robots_three" if first == "robots_rps" else "robots_rps"]
