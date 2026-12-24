"""Headline of the day for the duo autopilot "titular" scene.

STACKCHAN_NEWS_RSS: RSS feed to read (default: El País front page).
"""

from __future__ import annotations

import html
import json
import os
import random
import re
import tempfile
import time
import unicodedata
import xml.etree.ElementTree as ET  # noqa: S405 - trusted news feed, no DTD/entities expanded by ElementTree.

import requests

DEFAULT_NEWS_RSS = "https://feeds.elpais.com/mrss-s/pages/ep/site/elpais.com/portada"
NEWS_TIMEOUT = 6.0
# Headlines already told, shared by both stackchan servers and kept across
# restarts (13-dic: the person heard the same headline again and again).
TOLD_FILE = os.path.join(tempfile.gettempdir(), "stackchan_titulares.json")
TOLD_KEEP_S = 3 * 24 * 3600  # a story is not told again for 3 days
PICK_TOP = 12  # choose at random among the first stories of the front page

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


def all_titles(xml_data: bytes | str) -> list[str]:
    """Every <item><title> of an RSS document, in order, without duplicates."""
    root = ET.fromstring(xml_data)  # noqa: S314 - see import note.
    out: list[str] = []
    for item in root.iter("item"):
        title = clean_title(item.findtext("title") or "")
        if title and title not in out:
            out.append(title)
    return out


def load_told(path: str = TOLD_FILE, now: float | None = None) -> dict[str, float]:
    """{headline: when it was told}, without entries older than TOLD_KEEP_S."""
    now = time.time() if now is None else now
    try:
        with open(path, "r", encoding="utf-8") as f:
            data = json.load(f)
    except Exception:
        return {}
    if not isinstance(data, dict):
        return {}
    return {str(k): float(v) for k, v in data.items()
            if isinstance(v, (int, float)) and now - v < TOLD_KEEP_S}


def remember_told(title: str, path: str = TOLD_FILE, now: float | None = None) -> None:
    now = time.time() if now is None else now
    told = load_told(path, now)
    told[title] = now
    try:
        tmp = f"{path}.{os.getpid()}.tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(told, f, ensure_ascii=False)
        os.replace(tmp, path)
    except Exception:
        pass


def pick_new_title(xml_data: bytes | str, told: dict[str, float] | set[str] | None = None,
                   top: int = PICK_TOP, rng: random.Random | None = None) -> str | None:
    """A random headline among the first `top` stories not told recently.
    If all of those were told, the next untold one further down; None if none."""
    told = told or {}
    fresh = [t for t in all_titles(xml_data) if t not in told]
    if not fresh:
        return None
    return (rng or random).choice(fresh[:max(1, top)])


def fetch_random_headline(url: str, path: str = TOLD_FILE, timeout: float = NEWS_TIMEOUT) -> str | None:
    """Fetch the feed, pick a headline not told in the last days and remember it."""
    resp = requests.get(url, timeout=timeout, headers={"User-Agent": "stackchan-mcp/1.0"})
    resp.raise_for_status()
    title = pick_new_title(resp.content, load_told(path))
    if title:
        remember_told(title, path)
    return title


def fetch_top_headlines(url: str, count: int = 5, path: str = TOLD_FILE,
                        timeout: float = NEWS_TIMEOUT) -> list[str]:
    """The first `count` headlines of the front page, in order ("los titulares
    del día", person asked 24-dic). They count as told for the single-headline
    pick, so "dame un titular" right after brings a different one."""
    resp = requests.get(url, timeout=timeout, headers={"User-Agent": "stackchan-mcp/1.0"})
    resp.raise_for_status()
    titles = all_titles(resp.content)[:max(1, count)]
    for title in titles:
        remember_told(title, path)
    return titles


def fetch_all_headlines(url: str, timeout: float = NEWS_TIMEOUT) -> list[str]:
    """Every headline of the front page, in order (not marked as told)."""
    resp = requests.get(url, timeout=timeout, headers={"User-Agent": "stackchan-mcp/1.0"})
    resp.raise_for_status()
    return all_titles(resp.content)
