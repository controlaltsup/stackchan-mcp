"""The mic of a robot that did not answer when a dialogue ended (26-dic)."""
import json
import threading
import time

import pytest

from mcp_server import duo as duo_module
from mcp_server.duo import Duo


class FakeRobot:
    def __init__(self, booth=False):
        self.booth = booth
        self.fail = 0  # how many requests fail from now on

    def get_booth_mode(self):
        return {"booth_mode": self.booth}

    def set_booth_mode(self, enabled):
        if self.fail:
            self.fail -= 1
            raise TimeoutError("no answer")
        self.booth = enabled
        return {"booth_mode": self.booth}


@pytest.fixture
def duo(tmp_path, monkeypatch):
    monkeypatch.setattr(duo_module, "MIC_PAUSE_FILE", tmp_path / "pausa.json")
    monkeypatch.setattr(duo_module, "MIC_RETRY_S", 0.05)
    monkeypatch.setattr(duo_module, "voice_log", lambda *_: None)
    d = Duo.__new__(Duo)  # only the microphone part
    d.clients = {"A": FakeRobot(), "B": FakeRobot()}
    d._mic_retry = None
    d._mic_retry_lock = threading.Lock()
    return d


def wait_for(condition, seconds=3.0):
    end = time.monotonic() + seconds
    while not condition() and time.monotonic() < end:
        time.sleep(0.02)
    return condition()


def test_a_failed_resume_is_tried_again_until_the_robot_answers(duo):
    leti = duo.clients["B"]
    assert duo._pause_mic("B") and leti.booth
    leti.fail = 3
    duo._resume_mic("B")
    assert leti.booth
    assert wait_for(lambda: not leti.booth)
    assert wait_for(lambda: json.loads(duo_module.MIC_PAUSE_FILE.read_text()) == {})


def test_the_next_dialogue_takes_over_a_mic_left_off(duo, monkeypatch):
    monkeypatch.setattr(duo_module, "MIC_RETRY_S", 60.0)
    leti = duo.clients["B"]
    duo._pause_mic("B")
    leti.fail = 1
    duo._resume_mic("B")
    duo._mic_retry.cancel()
    assert duo._pause_mic("B")
    duo._resume_mic("B")
    assert not leti.booth


def test_the_persons_own_outing_mode_is_respected(duo):
    duo.clients["B"].booth = True
    assert duo._pause_mic("B") is False
    duo.recover_paused_mics()
    assert duo.clients["B"].booth


def test_a_retry_waits_for_a_dialogue_that_is_running(duo):
    leti = duo.clients["B"]
    duo._pause_mic("B")
    leti.fail = 1
    duo._resume_mic("B")
    assert duo._pause_mic("B")
    time.sleep(0.2)
    assert leti.booth  # still off while they talk
    duo._resume_mic("B")
    assert not leti.booth
