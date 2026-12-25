"""What the person tells the two robots, and how they bring it up later
(person asked 23-dic: "recuerdan lo que les cuentas y lo sacan en sus charlas").

By voice, always with the robot's name or a long press on the head:
  * "Claudio, recuerda que me gusta el café"  -> kept as said
  * "Claudia, mañana tengo médico"           -> a sentence about oneself, also kept
  * "Claudio, ¿qué recuerdas?"                -> says a few of them
  * "Claudio, olvida eso"                     -> drops the last one
  * "Claudio, olvida que me gusta el café"    -> drops that one

PRIVACY: this repository is public, so the memories live OUTSIDE the project
folder, in <user home>/.stackchan/recuerdos.json (STACKCHAN_MEMORY_FILE changes
it). Never write them inside the repository.

Memories are quoted in the person's own words ("me dijiste: ..."), so nothing
has to be rewritten into another grammatical person.
"""

from __future__ import annotations

import contextlib
import json
import logging
import os
import random
import re
import time
from datetime import datetime
from pathlib import Path
from typing import Any, Iterator

from .news import normalize

logger = logging.getLogger(__name__)

MAX_MEMORIES = 200
MAX_TEXT = 200
FIRST_MENTION_S = 45 * 60.0    # not brought up right after being told
REPEAT_MENTION_S = 20 * 3600.0  # the same one at most about once a day


def memory_file() -> Path:
    custom = os.environ.get("STACKCHAN_MEMORY_FILE", "").strip()
    return Path(custom) if custom else Path.home() / ".stackchan" / "recuerdos.json"


# ---- understanding what was said -------------------------------------------

_REMEMBER = re.compile(
    r"\b(?P<verb>recu[eé]rda(?:me|lo|nos)?|recordad(?:me)?|acu[eé]rdate|acordaos|"
    r"ap[uú]nta(?:te|lo|d)?|memoriza|no (?:te |os )?olvid(?:es|[eé]is)|"
    r"(?:quiero )?que sepas|que sep[aá]is|(?:te|os) cuento (?:que|una cosa|esto))\b"
    r"[\s,:;.]*(?:de\s+)?(?:(?:esto|una cosa)\b[\s,:;.]*)?(?:que\s+)?(?P<fact>.+)", re.IGNORECASE | re.DOTALL)
_RECALL = re.compile(
    r"\b(?:que|cosas) (?:\w+ )?(?:recuerdas|recordais|te acuerdas|os acordais)\b|"
    r"\b(?:te acuerdas|os acordais|recuerdas|recordais) (?:de )?(?:mi|algo|lo que)\b|"
    r"\bque (?:sabes|sabeis) (?:de|sobre) mi\b|"
    r"\bque (?:te|os) (?:he contado|conte|dije|he dicho)\b")
_FORGET = re.compile(r"(?:oye |por favor )?(?:olvida(?:lo|te|d|dlo|os)?|borra(?:lo|dlo)|"
                     r"borrad?(?= (?:eso|esto|todo|todos|que|los? recuerdos?|ese recuerdo|el ultimo|lo ultimo)\b))"
                     r"\b ?(?P<what>.*)")
_LAST = re.compile(r"^(?:de )?(?:eso|esto|ese recuerdo|el ultimo(?: recuerdo)?|lo ultimo.*|"
                   r"lo que (?:te|os) (?:acabo de|he) (?:decir|dicho|contar|contado))?$")
_ALL = re.compile(r"^(?:de )?(?:todo|todos|todos los recuerdos|los recuerdos|la memoria)\b")
# A sentence about oneself, said to a robot by its name, is worth keeping even
# without "recuerda que". Only used when no other order was understood.
_ABOUT_ME = re.compile(
    r"^(?:pues |que |oye )?(?:me (?:gusta|gustan|encanta|encantan|llamo|he|voy)|no me gustan?|odio|"
    r"mi|mis|tengo|he|hemos|hoy|ayer|anoche|manana|pasado manana|estoy|estamos|soy|vivo|trabajo|"
    r"voy a|vamos a|esta (?:tarde|noche|semana)|este (?:finde|fin de semana)) ")

_DAY_WORDS = re.compile(r"\b(?:hoy|ayer|anoche|manana|ahora|esta (?:tarde|noche))\b")
_WEEK_WORDS = re.compile(r"\b(?:esta semana|este (?:finde|fin|lunes|martes|miercoles|jueves|viernes|sabado|domingo)|"
                         r"el (?:finde|fin de semana|lunes|martes|miercoles|jueves|viernes|sabado|domingo))\b")
# Never joked about nor brought up on their own; only told when asked.
_DELICATE = re.compile(
    r"\b(?:muert\w*|murio|muri\w*|morir\w*|falleci\w*|suicid\w*|funeral|entierro|tanatorio|hospital\w*|"
    r"ingresad\w*|enferm\w*|cancer|tumor|operaci\w*|operan|accidente|triste\w*|llor\w*|depresi\w*|"
    r"deprimid\w*|ansiedad|despedid\w*|despido|divorci\w*|separad\w*|ruptura|contrasena|clave|pin)\b")


def is_delicate(text: str) -> bool:
    return bool(_DELICATE.search(normalize(text)))


def clean_fact(text: str) -> str:
    """One tidy sentence without the punctuation Whisper puts around it."""
    text = " ".join(str(text).split()).strip(" .,;:¡!¿?\"«»")
    if len(text) > MAX_TEXT:
        text = text[:MAX_TEXT].rsplit(" ", 1)[0]
    return text


def after_name(raw: str, dropped: int) -> str:
    """The original transcript without its first `dropped` normalized words."""
    words = raw.split()
    i = 0
    while i < len(words) and dropped > 0:
        dropped -= len(normalize(words[i]).split())
        i += 1
    return " ".join(words[i:])


def parse_memory(raw: str) -> tuple[str, str] | None:
    """(command, arg) for explicit memory orders, or None. `raw` is the
    transcript after the name, with its accents. Commands: recuerda (arg =
    fact), recuerdame (same, but it sounds like an alarm), recuerdos, olvida
    (arg = "last", "all" or the fact)."""
    text = normalize(raw)
    if _RECALL.search(text):
        return "recuerdos", ""
    m = _REMEMBER.search(raw)
    # The verb must open the sentence ("oye, recuerda que..."), not sit inside it.
    if m and len(normalize(raw[:m.start()]).split()) <= 2:
        fact = clean_fact(m.group("fact"))
        if len(normalize(fact).split()) >= 2:
            verb = normalize(m.group("verb"))
            return ("recuerdame" if verb in {"recuerdame", "recordadme", "recuerdanos"} else "recuerda"), fact
    f = _FORGET.match(text)
    if f:
        what = f.group("what").strip()
        if _LAST.match(what):
            return "olvida", "last"
        if _ALL.match(what):
            return "olvida", "all"
        return "olvida", re.sub(r"^(?:de )?(?:lo de )?(?:que )?", "", what)
    return None


def parse_about_me(raw: str) -> str | None:
    """The fact in "mañana tengo médico" (no "recuerda"), or None."""
    if "?" in raw or "¿" in raw:
        return None
    fact = clean_fact(raw)
    text = normalize(fact)
    if len(text.split()) < 3 or not _ABOUT_ME.match(text + " "):
        return None
    return fact


# Too common to tell one memory from another ("te" stays: it may be "té").
_FILLER = set("a al con de del el en es la las lo los me mi mis no o por que se su un una y yo".split())


# ---- the store -------------------------------------------------------------

@contextlib.contextmanager
def _locked(path: Path) -> Iterator[None]:
    """Both stackchan servers may write: one at a time (stale lock: 10 s)."""
    path.parent.mkdir(parents=True, exist_ok=True)
    lock = path.with_name(path.name + ".lock")
    deadline = time.monotonic() + 3.0
    fd = None
    while fd is None:
        try:
            fd = os.open(str(lock), os.O_CREAT | os.O_EXCL | os.O_WRONLY)
        except (FileExistsError, PermissionError):
            try:
                if time.time() - lock.stat().st_mtime > 10:
                    lock.unlink()
                    continue
            except OSError:
                pass
            if time.monotonic() > deadline:
                raise TimeoutError("el archivo de recuerdos está ocupado") from None
            time.sleep(0.05)
    try:
        yield
    finally:
        os.close(fd)
        with contextlib.suppress(OSError):
            lock.unlink()


class MemoryStore:
    def __init__(self, path: Path | None = None):
        self.path = path or memory_file()

    def _load(self) -> list[dict[str, Any]]:
        try:
            data = json.loads(self.path.read_text(encoding="utf-8"))
        except FileNotFoundError:
            return []
        items = data.get("recuerdos", []) if isinstance(data, dict) else None
        if not isinstance(items, list):
            raise ValueError("formato desconocido")
        return [i for i in items if isinstance(i, dict) and i.get("texto") and isinstance(i.get("id"), int)]

    def _load_for_write(self) -> list[dict[str, Any]]:
        """Like _load, but a broken file is set aside instead of overwritten."""
        try:
            return self._load()
        except ValueError:
            backup = self.path.with_name(f"{self.path.stem}.roto-{int(time.time())}.json")
            os.replace(self.path, backup)
            logger.warning("Memories file was unreadable; kept as %s", backup)
            return []

    def _save(self, items: list[dict[str, Any]]) -> None:
        tmp = self.path.with_name(f"{self.path.name}.{os.getpid()}.tmp")
        tmp.write_text(json.dumps({"recuerdos": items}, ensure_ascii=False, indent=1), encoding="utf-8")
        for attempt in range(5):
            try:
                os.replace(tmp, self.path)
                return
            except PermissionError:  # Windows: someone is reading it right now
                if attempt == 4:
                    raise
                time.sleep(0.05)

    def all(self) -> list[dict[str, Any]]:
        try:
            return self._load()
        except (OSError, ValueError) as exc:
            logger.warning("Memories not readable: %s", exc)
            return []

    def add(self, text: str, robot: str = "", now: float | None = None) -> dict[str, Any]:
        """Keep a fact. Told again, it counts as told now (no duplicates)."""
        fact = clean_fact(text)
        if not fact:
            raise ValueError("no hay nada que recordar")
        now = time.time() if now is None else now
        with _locked(self.path):
            items = self._load_for_write()
            new_id = max((i["id"] for i in items), default=0) + 1
            key = normalize(fact)
            items = [i for i in items if normalize(str(i["texto"])) != key]
            item = {"id": new_id, "texto": fact, "cuando": now, "robot": robot, "dicho": 0.0}
            items.append(item)
            self._save(items[-MAX_MEMORIES:])
        return item

    def forget(self, what: str) -> list[dict[str, Any]]:
        """Drop "last", "all", an id ("3") or the best match of a text."""
        with _locked(self.path):
            items = self._load_for_write()
            if not items:
                return []
            key = normalize(what)
            if key == "last":
                gone = [items[-1]]
            elif key == "all":
                gone = list(items)
            elif key.isdigit():
                gone = [i for i in items if i["id"] == int(key)]
            else:
                match = self._best_match(items, key)
                gone = [match] if match else []
            if gone:
                ids = {i["id"] for i in gone}
                self._save([i for i in items if i["id"] not in ids])
            return gone

    @staticmethod
    def _best_match(items: list[dict[str, Any]], key: str) -> dict[str, Any] | None:
        wanted = set(key.split()) - _FILLER
        if not wanted:
            return None
        best, best_score = None, 0.0
        for item in items:
            words = set(normalize(str(item["texto"])).split()) - _FILLER
            score = len(wanted & words) / len(wanted)
            if score >= best_score and score > 0:
                best, best_score = item, score
        return best if best_score >= 0.6 else None

    def pick(self, now: float | None = None) -> dict[str, Any] | None:
        """A memory worth bringing up now: the ones told least recently first.
        "Mañana tengo médico" stops being news after a couple of days."""
        now = time.time() if now is None else now
        ready = []
        for item in self.all():
            text = normalize(str(item["texto"]))
            age = now - float(item.get("cuando") or 0)
            limit = 2 * 86400 if _DAY_WORDS.search(text) else 7 * 86400 if _WEEK_WORDS.search(text) else None
            if (age < FIRST_MENTION_S or (limit is not None and age > limit)
                    or now - float(item.get("dicho") or 0) < REPEAT_MENTION_S or is_delicate(text)):
                continue
            ready.append(item)
        if not ready:
            return None
        ready.sort(key=lambda i: float(i.get("dicho") or 0))
        return random.choice(ready[:3])

    def mark_told(self, item_id: int, now: float | None = None) -> None:
        with _locked(self.path):
            items = self._load_for_write()
            for item in items:
                if item["id"] == item_id:
                    item["dicho"] = time.time() if now is None else now
            self._save(items)


# ---- saying it -------------------------------------------------------------

_WEEKDAYS = ["el lunes", "el martes", "el miércoles", "el jueves", "el viernes", "el sábado", "el domingo"]


def when_words(told: float, now: float | None = None) -> str:
    now_d = datetime.fromtimestamp(time.time() if now is None else now).date()
    told_d = datetime.fromtimestamp(told).date()
    days = (now_d - told_d).days
    if days <= 0:
        return "hoy"
    if days == 1:
        return "ayer"
    if days < 7:
        return _WEEKDAYS[told_d.weekday()]
    if days < 14:
        return "la semana pasada"
    if days < 45:
        return "hace unas semanas"
    return "hace tiempo"


# (speaker, text, mood); X starts, Y is the other one. {dato} is quoted as told.
_CHATS = [
    [("X", "{Y}, ¿sabes de qué me acuerdo?", "pensativo"), ("Y", "Sorpréndeme.", "chulo"),
     ("X", "De lo que nos contaron {cuando}: {dato}.", "contento"),
     ("Y", "¡Y luego dicen que los robots no escuchamos!", "contento")],
    [("X", "Oye, {cuando} nos dijiste una cosa: {dato}.", "contento"),
     ("Y", "Yo también me acuerdo. Lo tengo guardado al lado de los chistes.", "chulo")],
    [("Y", "{X}, ¿en qué piensas?", "tranquilo"), ("X", "En algo que oí {cuando}.", "pensativo"),
     ("Y", "¿En qué?", "pensativo"), ("X", "{Dato}.", "tranquilo"),
     ("Y", "Es verdad. Qué buena memoria tienes.", "contento")],
    [("X", "Prueba de memoria, {Y}. ¿Qué nos contaron {cuando}?", "chulo"),
     ("Y", "Fácil: {dato}.", "contento"), ("X", "Correcto. Diez puntos.", "contento")],
    [("X", "Estoy repasando mis recuerdos.", "pensativo"), ("Y", "¿Y cuál te ha salido?", "tranquilo"),
     ("X", "Uno que me contaste tú: {dato}.", "contento"),
     ("Y", "Ese también es de mis favoritos.", "vergüenza")],
    [("X", "{Y}, no se te habrá olvidado lo que nos dijeron {cuando}.", "pensativo"),
     ("Y", "¿Lo de «{dato}»? Claro que no.", "chulo"), ("X", "Bien. Somos un buen equipo.", "contento")],
]


def memory_dialogue(item: dict[str, Any], names: dict[str, str],
                    now: float | None = None) -> list[tuple[str, str, str]]:
    fact = clean_fact(str(item["texto"]))
    first = random.choice("AB")
    who = {"X": first, "Y": "B" if first == "A" else "A"}
    fill = {"X": names[who["X"]], "Y": names[who["Y"]], "dato": fact, "Dato": fact[:1].upper() + fact[1:],
            "cuando": when_words(float(item.get("cuando") or 0), now)}
    return [(who[r], text.format(**fill), mood) for r, text, mood in random.choice(_CHATS)]


def recall_text(items: list[dict[str, Any]], now: float | None = None) -> str:
    """Spoken answer to "¿qué recuerdas?": the newest and up to two others."""
    if not items:
        return "Todavía no me has contado nada. Dime, por ejemplo: recuerda que me gusta el café."
    chosen = [items[-1]] + random.sample(items[:-1], min(2, len(items) - 1))
    parts = []
    for item in chosen:
        when = when_words(float(item.get("cuando") or 0), now)
        parts.append(f"{when[:1].upper() + when[1:]} me dijiste: {clean_fact(str(item['texto']))}.")
    rest = len(items) - len(chosen)
    if rest:
        parts.append("Y me acuerdo de una cosa más." if rest == 1 else f"Y me acuerdo de {rest} cosas más.")
    return " ".join(parts)


def listing(items: list[dict[str, Any]]) -> str:
    if not items:
        return "🧠 No recuerdan nada todavía."
    lines = [f"{i['id']}. {i['texto']}  ({time.strftime('%d/%m/%Y', time.localtime(float(i.get('cuando') or 0)))})"
             for i in items]
    return f"🧠 Recuerdan {len(items)}:\n" + "\n".join(lines)
