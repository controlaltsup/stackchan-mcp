"""Headline of the day for the duo autopilot "titular" scene.

STACKCHAN_NEWS_RSS: RSS feed to read (default: El País front page).
"""

from __future__ import annotations

import html
import re
import unicodedata
import xml.etree.ElementTree as ET  # noqa: S405 - trusted news feed, no DTD/entities expanded by ElementTree.

import requests

DEFAULT_NEWS_RSS = "https://feeds.elpais.com/mrss-s/pages/ep/site/elpais.com/portada"
NEWS_TIMEOUT = 6.0

YES_TERMS = ("si", "vale", "venga", "claro", "dale", "cuentame", "por favor")
NO_TERMS = ("no", "ahora no", "luego", "dejalo")


def normalize(text: str) -> str:
    """Lowercase, drop accents and punctuation: "¡Sí, cuéntame!" -> "si cuentame"."""
    text = unicodedata.normalize("NFKD", text.lower())
    text = "".join(c for c in text if not unicodedata.combining(c))
    return " ".join(re.sub(r"[^a-z0-9ñ]+", " ", text).split())


def _first_match(text: str, terms: tuple[str, ...]) -> int | None:
    positions = [m.start() for term in terms for m in re.finditer(rf"\b{re.escape(term)}\b", text)]
    return min(positions) if positions else None


def parse_answer(transcript: str) -> str | None:
    """"yes", "no" or None (no answer / unclear). The first word that decides wins:
    "no, luego" -> no; "sí, venga" -> yes; "vale... bueno no" -> yes."""
    text = normalize(transcript or "")
    if not text:
        return None
    yes = _first_match(text, YES_TERMS)
    no = _first_match(text, NO_TERMS)
    if yes is None and no is None:
        return None
    if no is None or (yes is not None and yes < no):
        return "yes"
    return "no"


def clean_title(raw: str) -> str:
    text = html.unescape(re.sub(r"<[^>]+>", " ", raw or ""))
    return " ".join(text.split())


def first_new_title(xml_data: bytes | str, seen: set[str] | None = None) -> str | None:
    """First <item><title> of an RSS document that is not in `seen`."""
    root = ET.fromstring(xml_data)  # noqa: S314 - see import note.
    for item in root.iter("item"):
        title = clean_title(item.findtext("title") or "")
        if title and title not in (seen or set()):
            return title
    return None


def fetch_headline(url: str, seen: set[str] | None = None, timeout: float = NEWS_TIMEOUT) -> str | None:
    resp = requests.get(url, timeout=timeout, headers={"User-Agent": "stackchan-mcp/1.0"})
    resp.raise_for_status()
    return first_new_title(resp.content, seen)
