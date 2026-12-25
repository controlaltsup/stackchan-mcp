import hashlib
import hmac
import json
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer

import pytest

from mcp_server import firmware_update as fu

KEY = "k" * 64


def make_bin(tag: bytes) -> bytes:
    head = bytearray(0x120)
    head[0] = 0xE9
    head[0x20:0x24] = bytes.fromhex("3254cdab")
    head[0xB0:0xD0] = hashlib.sha256(tag).digest()
    return bytes(head) + tag * 200_000


class FakeRobot:
    """Same protocol as firmware/src/ota_service.cpp."""

    def __init__(self):
        self.app = "old"
        self.enabled = True
        self.key = KEY
        self.busy = 0
        self.crashes = False       # the new firmware dies during its trial
        self.trial_polls = 0
        self.drop_reply = False
        self.cut = 0               # pieces that will be cut half way
        self.gives_up = False      # ... and the robot tires of waiting
        self.size = 0
        self.led: list[int] = []
        self.error = ""
        self.announced = None
        self.supported = True
        self.count = 0
        self.nonce = ""
        self.got = b""
        self.offsets = []
        robot = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def reply(self, code, body):
                raw = json.dumps(body).encode()
                self.send_response(code)
                self.send_header("Content-Length", str(len(raw)))
                self.end_headers()
                self.wfile.write(raw)

            def do_GET(self):
                if not robot.supported:
                    return self.reply(404, {})
                on_trial = robot.trial_polls > 0
                if on_trial:
                    robot.trial_polls -= 1
                    if robot.trial_polls == 0 and robot.crashes:
                        robot.app = "old"
                robot.count += 1
                robot.nonce = f"{robot.count:032x}"
                self.reply(200, {"enabled": robot.enabled, "app_sha256": robot.app, "on_trial": on_trial,
                                 "max_size": 6553600, "nonce": robot.nonce, "last_error": robot.error,
                                 "receiving": robot.announced is not None, "restarting": False,
                                 "received": len(robot.got)})

            def do_POST(self):
                body = self.rfile.read(int(self.headers["Content-Length"]))
                if self.path == "/ota/begin":
                    req = json.loads(body)
                    text = f"stackchan-ota:{req['nonce']}:{req['size']}:{req['sha256']}"
                    good = hmac.new(robot.key.encode(), text.encode(), hashlib.sha256).hexdigest()
                    if req["nonce"] != robot.nonce:
                        return self.reply(401, {"error": "nonce expired"})
                    if req["auth"] != good:
                        return self.reply(401, {"error": "wrong key"})
                    if robot.busy:
                        robot.busy -= 1
                        return self.reply(409, {"error": "busy"})
                    robot.announced = req["sha256"]
                    robot.size = req["size"]
                    robot.led = req["led"]
                    robot.error = ""
                    robot.got = b""
                    return self.reply(200, {"success": True})
                offset = int(self.headers["X-Stackchan-Ota-Offset"])
                robot.offsets.append(offset)
                if robot.announced is None:
                    return self.reply(410, {"error": robot.error})
                if offset != len(robot.got):
                    return self.reply(409, {"error": "wrong offset"})
                if robot.cut:
                    robot.cut -= 1
                    robot.got += body[:1000]  # the rest is lost, and so is the reply
                    if robot.gives_up:
                        robot.error, robot.announced = "the firmware stopped arriving", None
                    self.close_connection = True
                    return None
                robot.got += body
                if len(robot.got) < robot.size:
                    return self.reply(200, {"success": True, "received": len(robot.got)})
                body = robot.got
                damaged = hashlib.sha256(body).hexdigest() != robot.announced
                robot.announced = None
                if damaged:
                    return self.reply(400, {"error": "the firmware arrived damaged"})
                robot.app = body[0xB0:0xD0].hex()
                robot.trial_polls = 3
                if robot.drop_reply:
                    self.close_connection = True
                    return None
                return self.reply(200, {"success": True, "restarting": True})

        self.server = HTTPServer(("127.0.0.1", 0), Handler)
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.url = f"http://127.0.0.1:{self.server.server_port}"


@pytest.fixture
def robot():
    r = FakeRobot()
    yield r
    r.server.shutdown()
    r.server.server_close()


@pytest.fixture
def image(tmp_path):
    path = tmp_path / "firmware.bin"
    path.write_bytes(make_bin(b"new!"))
    return fu.load_image(path)


def install(robot, image, key=KEY):
    now = [0.0]

    def sleep(seconds):
        now[0] += seconds

    return fu.RobotLink("David", robot.url, sleep=sleep, clock=lambda: now[0]).install(image, key)


def test_installs_and_waits_for_the_trial(robot, image):
    assert install(robot, image) == "David actualizado"
    assert robot.app == image.app_sha256 and robot.trial_polls == 0
    assert "ya tenía" in install(robot, image)


def test_waits_while_busy_and_gives_up_untouched(robot, image):
    robot.busy = 3
    assert install(robot, image) == "David actualizado"
    robot.app, robot.busy = "old", 10_000
    with pytest.raises(fu.UpdateError, match="ocupado"):
        install(robot, image)
    assert robot.app == "old"


def test_retries_a_cut_upload(robot, image):
    robot.cut = 2
    assert install(robot, image) == "David actualizado"
    assert robot.offsets[:4] == [0, 1000, 2000, 2000 + fu.PIECE_BYTES]


def test_lost_reply_is_not_a_failure(robot, image):
    robot.drop_reply = True
    assert install(robot, image) == "David actualizado"


@pytest.mark.parametrize("change, message", [
    ({"crashes": True}, "vuelto solo al anterior"),
    ({"cut": 99}, "se corta demasiado"),
    ({"cut": 99, "gives_up": True}, "se ha cortado"),
    ({"key": "z" * 64}, "la clave de David es otra"),
    ({"enabled": False}, "no lleva clave"),
    ({"supported": False}, "una vez por cable"),
])
def test_failures_leave_the_old_firmware(robot, image, change, message):
    for name, value in change.items():
        setattr(robot, name, value)
    with pytest.raises(fu.UpdateError, match=message):
        install(robot, image)
    assert robot.app == "old"


def test_second_robot_is_left_alone_if_the_first_fails(robot, tmp_path, monkeypatch):
    second = FakeRobot()
    path = tmp_path / "firmware.bin"
    path.write_bytes(make_bin(b"new!"))
    key = tmp_path / "ota_key.inc"
    key.write_text(f'// secret\n#define STACKCHAN_OTA_KEY "{KEY}"\n')
    monkeypatch.setattr(fu, "BIN_FILE", path)
    monkeypatch.setattr(fu, "KEY_FILE", key)
    monkeypatch.setattr(fu, "POLL_S", 0.01)
    monkeypatch.setattr(fu, "robot_urls", lambda: {"A": robot.url, "B": second.url})
    state = tmp_path / "state.json"
    robot.enabled = False
    with fu.Progress(state, echo=False) as progress:
        assert fu.run(["A", "B"], False, progress) is False
        assert fu.is_running(fu.read_state(state))
        progress.finish(False)
    assert second.count == 0
    assert "❌" in fu.describe(fu.read_state(state)) and KEY not in state.read_text(encoding="utf-8")

    robot.enabled = True
    with fu.Progress(state, echo=False) as progress:
        assert fu.run(["A", "B"], False, progress) is True
        progress.finish(True)
    assert "✅" in fu.describe(fu.read_state(state)) and second.app == robot.app != "old"
    assert robot.led == [0, 0, 255] and second.led == [255, 60, 150]  # blue and pink
    second.server.shutdown()
    second.server.server_close()


def test_rejects_bad_files_and_names(tmp_path):
    bad = tmp_path / "x.bin"
    bad.write_bytes(b"<html>" * 100)
    with pytest.raises(fu.UpdateError):
        fu.load_image(bad)
    with pytest.raises(fu.UpdateError):
        fu.load_key(tmp_path / "missing.inc")
    with pytest.raises(fu.UpdateError):
        fu.parse_robots("C")
    assert fu.parse_robots("AB") == ["A", "B"] and fu.parse_robots("claudia") == ["B"]
    assert fu.parse_robots("David") == fu.parse_robots("claudio") == fu.parse_robots("claude") == ["A"]
    assert fu.parse_robots("leti") == ["B"]
