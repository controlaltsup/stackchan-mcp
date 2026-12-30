import time

import pytest
from test_cats import NAMES, FakeDuo

from mcp_server import duo as duo_mod
from mcp_server import photo_talk as pt
from mcp_server.stackchan_config import VALID_FACES

BOX = (0.2, 0.2, 0.5, 0.5)
SMALL = (0.2, 0.2, 0.2, 0.2)


class Detector:
    def __init__(self, found=(), light=120.0):
        self.found, self.light = list(found), light

    def objects(self, jpeg):
        return self.found

    def brightness(self, jpeg):
        return self.light


class Cats:
    def __init__(self, detector):
        self._detector, self.is_free = detector, True

    def free(self, robot):
        return self.is_free

    def detector(self):
        if isinstance(self._detector, Exception):
            raise self._detector
        return self._detector


def make(detector=None, jpeg=b"jpeg"):
    duo = FakeDuo()
    duo.both = lambda fns: {r: fn() for r, fn in fns.items()}
    log = []
    for robot, client in duo.clients.items():
        client.snapshot = lambda fit_light, robot=robot: fit_light and log.append(("photo", robot, duo.pos[robot])) or (jpeg, 4)

    def say(robot, text, mood):
        assert not duo.lock.locked()  # the real one takes duo.lock itself
        assert mood in VALID_FACES
        log.append(("say", robot, text))
        return "ok"

    def dialogue(lines, look_at_each_other):
        assert not duo.lock.locked()
        log.extend(("line", line["robot"], line["text"]) for line in lines)
        return "ok"

    talk = pt.PhotoTalk(duo, {"say": say, "dialogue": dialogue}, Cats(detector or Detector()), NAMES)
    return talk, duo, log


def test_one_takes_the_photo_and_the_other_comments():
    talk, duo, log = make(Detector([(41, 0.8, BOX), (73, 0.7, SMALL)]))
    result = talk.scene("B")
    assert [(kind, robot) for kind, robot, _ in log] == [
        ("say", "B"), ("photo", "B"), ("line", "A"), ("line", "B")]
    assert log[1][2][0] in pt.YAWS  # the head was turned to the room, not to the other robot
    assert "taza" in log[2][2] and "un libro" in log[2][2]
    assert result == "foto de Leti comentada por David (una taza y un libro)"
    assert duo.glides[-1] == ("B", 0.0, 25.0)
    assert not talk.due()


def test_they_take_turns():
    talk, _, log = make()
    talk.scene()
    talk.scene()
    assert {robot for kind, robot, _ in log if kind == "photo"} == {"A", "B"}


def test_doubtful_small_or_impossible_things_are_not_named():
    talk, _, _ = make(Detector([(41, 0.3, BOX), (73, 0.9, (0, 0, 0.01, 0.01)), (23, 0.9, BOX)]))
    said, seen = talk.comment(b"jpeg")
    assert seen == [] and said in pt.NOTHING


def test_dark_photo_and_broken_detector():
    assert make(Detector(light=5.0))[0].comment(b"jpeg")[0] in pt.TOO_DARK
    assert make(RuntimeError("no OpenCV"))[0].comment(b"jpeg")[0] in pt.UNSEEN


def test_the_same_sofa_is_not_commented_twice_in_a_row():
    talk, _, _ = make(Detector([(57, 0.9, BOX), (58, 0.9, SMALL)]))
    assert talk.comment(b"jpeg")[1][0] == "un sofá"
    assert talk.comment(b"jpeg")[1][0] == "una planta"


def test_busy_robot_or_no_photo():
    talk, duo, log = make()
    talk.cats.is_free = False
    talk.scene("A")
    assert log == [] and duo.glides == []
    assert talk.next_at < time.monotonic() + pt.RETRY_S + 1
    talk, duo, log = make(jpeg=None)
    assert "no dio imagen" in talk.scene("A")
    assert log[-1][0] == "say" and duo.glides[-1] == ("A", 0.0, 25.0)


def test_the_person_goes_first():
    talk, duo, log = make()
    assert "cortada" in talk.scene("A", keep_going=lambda: False)
    assert log == [] and duo.glides[-1] == ("A", 0.0, 25.0)


def test_texts_are_complete():
    assert set(pt.COMMENTS) == set(pt.THINGS)
    talks = [t for ts in pt.COMMENTS.values() for t in ts] + pt.NOTHING + pt.TOO_DARK + pt.UNSEEN
    for talk in talks:
        for text, mood in talk:
            assert "{" not in text.format(foto="Leti", otro="David")
            assert mood in duo_mod.MOODS
    assert len({t[0][0] for t in talks}) == len(talks)


@pytest.mark.parametrize("minutes, plays", [("30", True), ("0", False)])
def test_autopilot_plays_it_now_and_then(monkeypatch, minutes, plays):
    monkeypatch.setenv("STACKCHAN_VOICE_COMMANDS", "0")
    monkeypatch.setenv("STACKCHAN_PHOTO_EVERY_MIN", minutes)
    monkeypatch.setattr(duo_mod.time, "sleep", lambda s: None)
    monkeypatch.setattr(duo_mod.random, "choices",
                        lambda kinds, weights: ["foto"] if "foto" in kinds else ["look"])
    monkeypatch.setattr(duo_mod, "person_busy", lambda: False)
    talk, duo, _ = make()
    auto = duo_mod.Autopilot(duo, {"look": lambda **k: "ok"})
    auto.photo_talk = talk
    assert auto.play_random().startswith("mirada")  # not right after the start
    talk.next_at = 0.0
    assert auto.play_random().startswith("foto de") is plays
    assert auto.play_random().startswith("mirada")  # and not twice in a row
