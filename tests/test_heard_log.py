import json

import pytest

from mcp_server import heard_log


@pytest.fixture(autouse=True)
def own_file(tmp_path, monkeypatch):
    monkeypatch.setattr(heard_log, "HEARD_FILE", str(tmp_path / "oido.json"))
    monkeypatch.setattr(heard_log, "_state", (None, 0.0))


def test_order_goes_from_wait_to_its_result():
    shown = heard_log.record("B", "Leti, cuéntame un chiste", False, "wait")
    assert heard_log.payload()["items"][0]["kind"] == "wait"
    heard_log.finish(shown, "chiste")
    item = heard_log.payload()["items"][0]
    assert (item["robot"], item["kind"], item["result"]) == ("Leti", "ok", "chiste")


@pytest.mark.parametrize("result", ["no entendida", "falló (timeout)", "juego trivial: ❌ ocupado", "foto falló: sin cámara"])
def test_failed_orders(result):
    heard_log.finish(heard_log.record("A", "chicos, hablas entre vosotros", True, "wait"), result)
    item = heard_log.payload()["items"][0]
    assert item["kind"] == "no" and item["touch"] and "❌" not in item["result"]


def test_no_pc_paths_in_the_page():
    heard_log.finish(heard_log.record("A", "foto", True, "wait"), r"foto (C:\Users\x\fotos\foto.jpg)")
    assert heard_log.payload()["items"][0]["result"] == "foto"


def test_noises_are_joined_and_do_not_push_out_the_orders():
    heard_log.record("A", "David, baila", False, "wait")
    for text in ("", "Subtítulos por la comunidad de Amara.org", " "):
        heard_log.record("A", text, False, "other")
    items = heard_log.payload()["items"]
    assert len(items) == 2 and items[0]["kind"] == "noise" and items[0]["count"] == 3


def test_keeps_the_last_ones_and_fits_in_the_firmware():
    for i in range(30):
        heard_log.record("A", f"{i} " + "ñáé «»" * 60, False, "other")
    body = heard_log.payload()
    assert body["items"][0]["text"].startswith("29 ")
    assert 3 <= len(body["items"]) <= heard_log.MAX_ITEMS
    assert len(json.dumps(body)) <= heard_log.MAX_BODY


def test_listening_state():
    assert heard_log.payload()["why_not"] == "ocupados"  # nobody has listened yet
    heard_log.listening()
    assert heard_log.payload()["why_not"] == ""
    heard_log.listening(deaf=("B",))
    assert heard_log.payload()["deaf"] == ["Leti"]
    heard_log.mic_off("A", True)
    heard_log.listening()
    assert heard_log.payload()["deaf"] == ["David"]
    heard_log.mic_off("A", False)
    heard_log.listening()
    assert heard_log.payload()["deaf"] == []
    heard_log.listening("noche")
    assert heard_log.payload()["why_not"] == "noche"


class Client:
    base_url = "http://robot"

    def __init__(self, status):
        self.status, self.calls = status, []

    def request(self, method, url, json_body=None, timeout=None):
        self.calls.append((method, url, json_body))
        return type("R", (), {"status_code": self.status})()


def test_sends_only_what_is_new():
    client, sender = Client(200), heard_log.HeardSender()
    heard_log.listening()
    sender.run("A", client)
    sender.run("A", client)
    assert len(client.calls) == 1 and client.calls[0][1] == "http://robot/heard"
    heard_log.record("A", "hola", False, "other")
    sender.run("A", client)
    assert len(client.calls) == 2


def test_old_firmware_is_not_asked_every_second():
    client, sender = Client(404), heard_log.HeardSender()
    sender.run("A", client)
    sender.run("A", client)
    assert len(client.calls) == 1


def test_waits_while_another_server_reads_the_file(monkeypatch):
    shown = heard_log.record("A", "David, baila", False, "wait")
    real, fails = heard_log.os.replace, [1, 1, 1]

    def busy(src, dst):
        if fails:
            fails.pop()
            raise PermissionError("in use")
        real(src, dst)
    monkeypatch.setattr(heard_log.os, "replace", busy)
    heard_log.finish(shown, "baila")
    assert heard_log.payload()["items"][0]["kind"] == "ok"


def test_never_raises():
    heard_log.record("A", "mal \ud800 texto", False, "other")
    with open(heard_log.HEARD_FILE, "w") as f:
        f.write('{"items": [3, {"kind": "noise", "robot": "A", "count": "x"}]}')
    heard_log.record("A", "", False, "other")
