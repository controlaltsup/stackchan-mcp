import random

from mcp_server import news

RSS = "<rss><channel>" + "".join(
    f"<item><title>Noticia {i}</title></item>" for i in range(20)) + "</channel></rss>"


def test_pick_skips_told_and_stays_in_top():
    told = {"Noticia 0": 1.0, "Noticia 1": 1.0}
    rng = random.Random(1)
    picks = {news.pick_new_title(RSS, told, top=5, rng=rng) for _ in range(50)}
    assert picks <= {f"Noticia {i}" for i in range(2, 7)}
    assert len(picks) > 1  # not always the same one


def test_pick_goes_further_down_when_top_all_told():
    told = {f"Noticia {i}": 1.0 for i in range(19)}
    assert news.pick_new_title(RSS, told, top=5) == "Noticia 19"
    told["Noticia 19"] = 1.0
    assert news.pick_new_title(RSS, told, top=5) is None


def test_told_file_round_trip_and_expiry(tmp_path):
    path = str(tmp_path / "told.json")
    news.remember_told("A", path, now=1000.0)
    news.remember_told("B", path, now=1000.0 + news.TOLD_KEEP_S - 10)
    told = news.load_told(path, now=1000.0 + news.TOLD_KEEP_S + 1)
    assert told.keys() == {"B"}
