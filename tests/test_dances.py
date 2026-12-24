import math
import random
import threading
import time
from concurrent.futures import ThreadPoolExecutor

import pytest

from mcp_server import dances
from mcp_server.dances import CENTRE, FIGURES, MODES, RANDOM_DANCES, DancePlayer, make_dance
from mcp_server.duo import Y_MAX, Y_MIN, parse_colour


@pytest.mark.parametrize("name", FIGURES)
def test_figures_are_slow_closed_and_in_range(name):
    path, dt = FIGURES[name], 0.01
    points = [path.at(i * dt) for i in range(int(path.seconds / dt) + 2)]
    assert math.dist(points[0], (0, 0)) < 1e-6 and math.dist(points[-1], (0, 0)) < 1e-6
    peak = max(math.dist(a, b) / dt for a, b in zip(points, points[1:]))
    assert peak <= 37  # a bit faster than a glide (30), as the owner asked on 23-dic; never brusque
    for _, dy in points:  # also when the figure or the partner is turned around
        assert Y_MIN <= CENTRE[1] - abs(dy) and CENTRE[1] + abs(dy) <= Y_MAX
    assert 1.5 <= path.seconds <= 10


@pytest.mark.parametrize("style", RANDOM_DANCES)
def test_dances_are_random_and_keep_their_mode(style):
    dances_made = [make_dance(style, rng=random.Random(i)) for i in range(20)]
    assert len({tuple(s.figure for s in d) for d in dances_made}) > 15
    for dance in dances_made:
        assert len({s.figure for s in dance}) == len(dance) == 5
        assert {s.mode for s in dance} == set(RANDOM_DANCES[style][0])
        assert 12 <= sum(FIGURES[s.figure].seconds for s in dance) <= 45


def test_partner_does_the_same_or_the_inverse():
    for step in make_dance("aleatorio", figures=11):
        sx, sy = MODES[step.mode]
        for t in (0.3, 1.1, 1.9):
            pos = step.targets(t)
            assert pos["B"][0] - CENTRE[0] == pytest.approx(sx * (pos["A"][0] - CENTRE[0]))
            assert pos["B"][1] - CENTRE[1] == pytest.approx(sy * (pos["A"][1] - CENTRE[1]))


class FakeDuo:
    def __init__(self, fail=lambda robot, n: False, delay=0.0):
        self.pos = {"A": (0.0, 10.0), "B": (0.0, 10.0)}
        self.pool = ThreadPoolExecutor(4)
        self.moves = {"A": [], "B": []}
        self.tries = {"A": 0, "B": 0}
        self.fail, self.delay, self.other_calls = fail, delay, []

    def both(self, jobs):
        futures, out = {r: self.pool.submit(fn) for r, fn in jobs.items()}, {}
        for r, f in futures.items():
            try:
                out[r] = f.result(timeout=30)
            except Exception as exc:
                out[r] = {"success": False, "error": str(exc)}
        return out

    def glide(self, robot, x, y):
        self.pos[robot] = (x, y)

    def _move(self, robot, x, y, speed):
        self.tries[robot] += 1
        time.sleep(self.delay)
        if self.fail(robot, self.tries[robot]):
            raise RuntimeError("timeout")
        self.pos[robot] = (x, y)
        self.moves[robot].append((time.monotonic(), x, y))

    def led(self, robot, rgb):
        self.other_calls.append(("led", robot, rgb))

    def face(self, robot, face):
        raise RuntimeError("cara no disponible")  # decoration: must not stop the dance


def short_dance(mode):
    return [dances.Step("reverencia", mode, (1, 1), ("red", "cyan"), "happy"),
            dances.Step("cabeceo", mode, (1, 1), ("red", "cyan"), "happy")]


def steps_of(moves):
    return [math.dist(a[1:], b[1:]) for a, b in zip(moves, moves[1:])]


def test_both_heads_move_at_the_same_time():
    duo, beeps = FakeDuo(), []
    DancePlayer(duo, parse_colour, lambda r, n: beeps.append((r, n))).play(short_dance("inverso"))
    a, b = duo.moves["A"], duo.moves["B"]
    assert len(a) == len(b) > 20
    for (ta, xa, ya), (tb, xb, yb) in zip(a, b):
        assert abs(ta - tb) < 0.08
        assert ya - CENTRE[1] == pytest.approx(CENTRE[1] - yb)
    assert duo.pos == {"A": CENTRE, "B": CENTRE}
    assert max(steps_of(a) + steps_of(b)) <= dances.MAX_STEP_DEG + 1e-6


def test_lost_commands_and_slow_network_never_make_a_jump():
    duo = FakeDuo(fail=lambda r, n: r == "B" and n % 9 in (3, 4, 5), delay=0.13)
    DancePlayer(duo, parse_colour).play(short_dance("igual"))
    assert max(steps_of(duo.moves["A"]) + steps_of(duo.moves["B"])) <= dances.MAX_STEP_DEG + 1e-6


def test_gives_up_when_a_robot_is_gone():
    duo = FakeDuo(fail=lambda r, n: r == "B" and n > 3)
    with pytest.raises(RuntimeError, match="no responde"):
        DancePlayer(duo, parse_colour).play(short_dance("igual"))
    assert duo.tries["B"] == 3 + dances.MAX_MISSES


def test_the_partner_dances_on_while_a_robot_is_gone(monkeypatch):
    monkeypatch.setattr(dances, "REJOIN_S", 0.3)
    duo = FakeDuo(fail=lambda r, n: r == "B" and 3 < n <= 3 + dances.MAX_MISSES)
    # Meanwhile its head has moved by itself: it comes back from there, without a jump.
    duo.position = lambda robot: duo.pos.update({robot: (20.0, 40.0)}) or duo.pos[robot]
    player = DancePlayer(duo, parse_colour, carry_on=True)
    player.play(short_dance("igual"))
    assert player.dropped == {"B"} and not player.out
    assert len(duo.moves["A"]) > len(duo.moves["B"]) > 5
    assert max(steps_of(duo.moves["A"])) <= dances.MAX_STEP_DEG + 1e-6
    assert max(steps_of([(0.0, 20.0, 40.0), *duo.moves["B"][3:]])) <= dances.MAX_STEP_DEG + 1e-6


def test_one_robot_dances_alone_if_the_other_is_off():
    duo = FakeDuo()
    duo.pos["B"] = None
    duo.position = lambda robot: None
    player = DancePlayer(duo, parse_colour, carry_on=True, missing={"B"})
    player.play(short_dance("igual"))
    assert player.dropped == {"B"} and len(duo.moves["A"]) > 20 and duo.moves["B"] == []


def test_carrying_on_needs_at_least_one_robot():
    duo = FakeDuo(fail=lambda r, n: n > 3)
    duo.position = lambda robot: None
    with pytest.raises(RuntimeError, match="ningún robot"):
        DancePlayer(duo, parse_colour, carry_on=True).play(short_dance("igual"))


@pytest.fixture
def dance_files(tmp_path, monkeypatch):
    monkeypatch.setattr(dances, "STOP_FILE", str(tmp_path / "stop.txt"))
    monkeypatch.setattr(dances, "LOCK_FILE", str(tmp_path / "heads.lock"))
    monkeypatch.setattr(dances, "STATE_FILE", str(tmp_path / "state.json"))


def wait_for(check, seconds=5):
    until = time.monotonic() + seconds
    while not check() and time.monotonic() < until:
        time.sleep(0.01)
    assert check()


def test_buttons_stop_and_replace_the_running_dance(dance_files):
    log = []

    def run(order):
        log.append(("start", order))
        try:
            dances.wait_or_stop(3 if order != "corto" else 0, dances.order_time())
        except dances.DanceStopped:
            log.append(("stopped", order))
            raise
        log.append(("end", order))
        return "❌ falló" if order == "corto" else "ok"

    buttons = dances.DanceButtons(run)
    buttons.press("vals")
    wait_for(lambda: ("start", "vals") in log)
    buttons.press("corto")  # replaces the waltz
    wait_for(lambda: ("end", "corto") in log)
    assert log[:3] == [("start", "vals"), ("stopped", "vals"), ("start", "corto")]
    wait_for(lambda: dances.current_state() == "❌ falló")
    buttons.press("disco")
    wait_for(lambda: ("start", "disco") in log)
    buttons.press("parar")
    wait_for(lambda: ("stopped", "disco") in log)
    assert ("end", "disco") not in log


def test_state_text_expires(dance_files):
    dances.show_state("bailando: vals", 0.05)
    assert dances.current_state() == "bailando: vals"
    time.sleep(0.08)
    assert dances.current_state() == ""


def test_parse_figure():
    assert dances.parse_figure("circulo-espejo") == ("circulo", "espejo")
    assert dances.parse_figure("ocho") == ("ocho", "igual")
    for bad in ("", "espejo", "circulo-raro", "vals", "x-igual"):
        assert dances.parse_figure(bad) is None


def test_stop_counts_from_the_press_even_before_the_order_starts(dance_files):
    ran, gate = [], threading.Event()

    def run(order):
        gate.wait(5)  # the previous scene is still ending
        dances.wait_or_stop(0, dances.order_time())
        ran.append(order)
        return "ok"

    buttons = dances.DanceButtons(run)
    buttons.press("vals")
    time.sleep(0.05)
    dances.request_stop()  # pressed on the other robot: the other server takes it
    gate.set()
    time.sleep(0.2)
    assert ran == []


def test_only_one_server_moves_the_heads(dance_files):
    with dances.heads_lock(1, time.time()):
        with pytest.raises(RuntimeError, match="ocupados"):
            with dances.heads_lock(0.2, time.time()):
                pass
    with dances.heads_lock(0.2, time.time()):
        pass


def test_unknown_head_position_never_moves():
    duo = FakeDuo()
    duo.glide = lambda robot, x, y: duo.pos.update({robot: None})
    with pytest.raises(RuntimeError, match="no responde"):
        DancePlayer(duo, parse_colour).play(short_dance("igual"))
    assert duo.moves == {"A": [], "B": []}


def test_reflejo_is_five_percent_faster():
    for step in make_dance("reflejo"):
        plain = dances.Step(step.figure, step.mode, step.flip, step.colours, step.face)
        assert step.seconds == pytest.approx(plain.seconds / 1.05)
        assert step.targets(1.0) == plain.targets(1.05)
        moves = [step.targets(i * 0.01)["A"] for i in range(int(step.seconds * 100) + 2)]
        assert max(math.dist(a, b) for a, b in zip(moves, moves[1:])) / 0.01 <= 38.5
    assert all(step.tempo == 1.0 for step in make_dance("gemelos"))
