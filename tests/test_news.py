from mcp_server.news import clean_title, first_new_title, parse_answer

RSS = """<?xml version="1.0" encoding="utf-8"?>
<rss version="2.0"><channel><title>Portada</title>
<item><title><![CDATA[<b>Primer</b> titular &amp; más]]></title><link>https://example.com/1</link></item>
<item><title>Segundo   titular</title></item>
</channel></rss>"""


def test_parse_answer_yes():
    for text in ("Sí", "si, cuéntame", "¡Vale!", "venga", "claro que sí", "dale", "Por favor"):
        assert parse_answer(text) == "yes", text


def test_parse_answer_no():
    for text in ("No", "ahora no", "luego", "Déjalo", "no, luego sí"):
        assert parse_answer(text) == "no", text


def test_parse_answer_unclear():
    for text in ("", "¿Eh?", "sin más", "silencio"):
        assert parse_answer(text) is None, text


def test_first_new_title_strips_html_and_skips_seen():
    assert first_new_title(RSS) == "Primer titular & más"
    assert first_new_title(RSS.encode("utf-8"), {"Primer titular & más"}) == "Segundo titular"
    assert first_new_title(RSS, {"Primer titular & más", "Segundo titular"}) is None


def test_clean_title():
    assert clean_title("  Hola <i>mundo</i>&nbsp;") == "Hola mundo"
