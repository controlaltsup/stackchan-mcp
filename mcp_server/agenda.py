"""Today's events from calendars in iCalendar (.ics) format, for the morning greeting.

Works with any calendar that offers an .ics address (Google Calendar "secret
address in iCal format", Outlook, iCloud, Nextcloud...). No extra packages.

STACKCHAN_AGENDA_ICS: one or more .ics addresses separated by spaces. They are
private: this module never logs them (nor exceptions that would contain them).
"""

from __future__ import annotations

import calendar
import re
from dataclasses import dataclass, field
from datetime import UTC, date, datetime, timedelta
from zoneinfo import ZoneInfo

import requests

AGENDA_TIMEOUT = 10.0
WEEKDAYS = ("MO", "TU", "WE", "TH", "FR", "SA", "SU")
# Outlook writes Windows zone names. Any other unknown zone counts as local time.
WINDOWS_ZONES = {
    "Romance Standard Time": "Europe/Madrid",
    "W. Europe Standard Time": "Europe/Berlin",
    "Central European Standard Time": "Europe/Warsaw",
    "GMT Standard Time": "Europe/London",
    "UTC": "UTC",
    "Eastern Standard Time": "America/New_York",
    "Pacific Standard Time": "America/Los_Angeles",
}


@dataclass
class Event:
    """One event of today, in the PC's local time."""
    title: str
    start: datetime | None  # None = all day
    end: datetime | None = None


@dataclass
class _Raw:
    uid: str = ""
    title: str = ""
    cancelled: bool = False
    all_day: bool = False
    start: datetime | None = None   # wall time in `zone`
    end: datetime | None = None
    duration: timedelta | None = None
    zone: object = None             # tzinfo, or None = local time
    rule: dict[str, str] = field(default_factory=dict)
    skip: set[datetime] = field(default_factory=set)  # EXDATE, local time
    extra: list[datetime] = field(default_factory=list)  # RDATE, local time
    replaces: datetime | None = None  # RECURRENCE-ID, local time


def _zone(name: str):
    try:
        return ZoneInfo(WINDOWS_ZONES.get(name, name))
    except Exception:  # unknown name, or Windows without the tzdata package
        return None


def _to_local(wall: datetime, zone) -> datetime:
    """Naive local time of a wall time in `zone` (None = already local)."""
    if zone is None:
        return wall
    return wall.replace(tzinfo=zone).astimezone().replace(tzinfo=None)


def _parse_when(value: str, params: dict[str, str]) -> tuple[datetime, object, bool]:
    """(wall time, zone, all_day) of a DTSTART-like value."""
    value = value.strip()
    if params.get("VALUE") == "DATE" or re.fullmatch(r"\d{8}", value):
        return datetime.strptime(value[:8], "%Y%m%d"), None, True
    wall = datetime.strptime(value.rstrip("Z"), "%Y%m%dT%H%M%S")
    if value.endswith("Z"):
        return wall, UTC, False
    return wall, _zone(params["TZID"]) if params.get("TZID") else None, False


def _parse_duration(value: str) -> timedelta | None:
    m = re.fullmatch(r"\+?P(?:(\d+)W)?(?:(\d+)D)?(?:T(?:(\d+)H)?(?:(\d+)M)?(?:(\d+)S)?)?", value.strip())
    if not m:
        return None
    w, d, h, mi, s = (int(g or 0) for g in m.groups())
    return timedelta(weeks=w, days=d, hours=h, minutes=mi, seconds=s)


def _unescape(text: str) -> str:
    text = re.sub(r"\\([nN,;\\])", lambda m: " " if m.group(1) in "nN" else m.group(1), text)
    return " ".join(text.split())


def _parse_events(ics: str) -> list[_Raw]:
    lines = re.sub(r"\r?\n[ \t]", "", ics).splitlines()  # unfold long lines
    events: list[_Raw] = []
    current: _Raw | None = None
    nested = 0  # inside a VALARM of the event
    broken = False
    for line in lines:
        head, sep, value = _split_line(line)
        if not sep:
            continue
        name, *raw_params = head.split(";")
        name = name.upper()
        if name == "BEGIN":
            if value.upper() == "VEVENT":
                current, nested, broken = _Raw(), 0, False
            elif current is not None:
                nested += 1
            continue
        if name == "END":
            if value.upper() == "VEVENT":
                if current is not None and current.start is not None and not broken:
                    events.append(current)
                current = None
            elif current is not None and nested:
                nested -= 1
            continue
        if current is None or nested:
            continue
        params = {k.upper(): v.strip('"') for k, _, v in (p.partition("=") for p in raw_params)}
        try:
            if name == "UID":
                current.uid = value
            elif name == "SUMMARY":
                current.title = _unescape(value)
            elif name == "STATUS":
                current.cancelled = value.upper() == "CANCELLED"
            elif name == "DTSTART":
                current.start, current.zone, current.all_day = _parse_when(value, params)
            elif name == "DTEND":
                wall, zone, _ = _parse_when(value, params)
                current.end = _to_local(wall, zone)
            elif name == "DURATION":
                current.duration = _parse_duration(value)
            elif name == "RRULE":
                current.rule = dict(p.split("=", 1) for p in value.upper().split(";") if "=" in p)
            elif name == "EXDATE":
                for part in value.split(","):
                    wall, zone, _ = _parse_when(part, params)
                    current.skip.add(_to_local(wall, zone))
            elif name == "RDATE" and params.get("VALUE") != "PERIOD":
                for part in value.split(","):
                    wall, zone, _ = _parse_when(part, params)
                    current.extra.append(_to_local(wall, zone))
            elif name == "RECURRENCE-ID":
                wall, zone, _ = _parse_when(value, params)
                current.replaces = _to_local(wall, zone)
        except (ValueError, KeyError, OverflowError):
            broken = broken or name in {"DTSTART", "RRULE"}
    return events


def _split_line(line: str) -> tuple[str, str, str]:
    """NAME;PARAM="a:b":value -> split at the first colon outside quotes."""
    quoted = False
    for i, c in enumerate(line):
        if c == '"':
            quoted = not quoted
        elif c == ":" and not quoted:
            return line[:i], ":", line[i + 1:]
    return line, "", ""


# ---- repeating events ------------------------------------------------------

def _month_days(year: int, month: int, rule: dict[str, str], start: date) -> list[int]:
    """Days of that month that match BYMONTHDAY / BYDAY (BYSETPOS applied)."""
    last = calendar.monthrange(year, month)[1]
    days = set(range(1, last + 1))
    if "BYMONTHDAY" in rule:
        wanted = {int(v) for v in rule["BYMONTHDAY"].split(",")}
        days &= {d if d > 0 else last + 1 + d for d in wanted}
    if "BYDAY" in rule:
        match: set[int] = set()
        for item in rule["BYDAY"].split(","):
            m = re.fullmatch(r"([+-]?\d+)?(MO|TU|WE|TH|FR|SA|SU)", item)
            if not m:
                continue
            same = [d for d in range(1, last + 1) if date(year, month, d).weekday() == WEEKDAYS.index(m.group(2))]
            if m.group(1):
                n = int(m.group(1))
                if n and abs(n) <= len(same):
                    match.add(same[n - 1] if n > 0 else same[n])
            else:
                match.update(same)
        days &= match
    if "BYMONTHDAY" not in rule and "BYDAY" not in rule:
        days &= {start.day}
    out = sorted(days)
    if "BYSETPOS" in rule and out:
        picks = {int(v) for v in rule["BYSETPOS"].split(",")}
        out = sorted({out[p - 1] if p > 0 else out[p] for p in picks if p and abs(p) <= len(out)})
    return out


def _matches(rule: dict[str, str], start: date, day: date) -> bool:
    """True if the rule (without COUNT / UNTIL) falls on `day`."""
    if day < start:
        return False
    every = max(1, int(rule.get("INTERVAL", "1")))
    freq = rule.get("FREQ", "")
    if "BYMONTH" in rule and day.month not in {int(v) for v in rule["BYMONTH"].split(",")}:
        return False
    if freq == "DAILY":
        if "BYDAY" in rule and WEEKDAYS[day.weekday()] not in rule["BYDAY"].split(","):
            return False
        return (day - start).days % every == 0
    if freq == "WEEKLY":
        first = WEEKDAYS.index(rule.get("WKST", "MO"))
        week = lambda d: d - timedelta(days=(d.weekday() - first) % 7)  # noqa: E731
        days = rule["BYDAY"].split(",") if "BYDAY" in rule else [WEEKDAYS[start.weekday()]]
        return WEEKDAYS[day.weekday()] in days and (week(day) - week(start)).days // 7 % every == 0
    if freq == "MONTHLY":
        months = (day.year - start.year) * 12 + day.month - start.month
        return months % every == 0 and day.day in _month_days(day.year, day.month, rule, start)
    if freq == "YEARLY":
        if (day.year - start.year) % every or ("BYMONTH" not in rule and day.month != start.month):
            return False
        return day.day in _month_days(day.year, day.month, rule, start)
    return False


def _occurs(raw: _Raw, day: date) -> bool:
    """True if the event (repeating or not) starts on `day`, in its own zone."""
    if raw.start is None:
        return False
    first = raw.start.date()
    if day == first:
        return True  # DTSTART always counts
    if not raw.rule or not _matches(raw.rule, first, day):
        return False
    until = raw.rule.get("UNTIL")
    if until:
        wall, zone, whole_day = _parse_when(until, {})
        if whole_day:
            if day > wall.date():
                return False
        elif _to_local(datetime.combine(day, raw.start.time()), raw.zone) > _to_local(wall, zone):
            return False
    if "COUNT" in raw.rule:
        seen = 1 + sum(_matches(raw.rule, first, first + timedelta(days=i))
                       for i in range(1, (day - first).days + 1))
        return seen <= int(raw.rule["COUNT"])
    return True


def events_on(ics: str, day: date) -> list[Event]:
    """Events of `day` (local time), all-day ones first, then by hour."""
    raws = _parse_events(ics)
    replaced = {(r.uid, r.replaces) for r in raws if r.replaces is not None}
    out: list[Event] = []
    for raw in raws:
        if raw.cancelled or raw.start is None:
            continue
        title = raw.title or "algo sin título"
        local_first = _to_local(raw.start, raw.zone)
        length = raw.duration or (raw.end - local_first if raw.end else
                                  timedelta(days=1 if raw.all_day else 0))
        # Candidate starts: around today (time zones), and for all-day events
        # the earlier days whose span could still cover today.
        back = min(60, max(1, length.days)) if raw.all_day else 1
        starts: list[datetime] = []
        for offset in range(-back, 2):
            candidate = day + timedelta(days=offset)
            try:
                if _occurs(raw, candidate):
                    starts.append(_to_local(datetime.combine(candidate, raw.start.time()), raw.zone))
            except (ValueError, IndexError, KeyError):
                break  # a rule we do not understand
        starts += [s for s in raw.extra if s not in starts]
        for start in starts:
            if raw.replaces is None and (start in raw.skip or (raw.uid, start) in replaced):
                continue
            if raw.all_day:
                if start.date() <= day < max((start + length).date(), start.date() + timedelta(days=1)):
                    out.append(Event(title, None))
            elif start.date() == day:
                out.append(Event(title, start, start + length))
    out.sort(key=lambda e: (e.start is not None, e.start or datetime.min))
    unique: list[Event] = []
    for event in out:  # the same event in two calendars is told once
        if not any(e.title == event.title and e.start == event.start for e in unique):
            unique.append(event)
    return unique


def fetch_today(urls: str, day: date | None = None, timeout: float = AGENDA_TIMEOUT) -> list[Event]:
    """Today's events of every calendar in `urls` (separated by spaces).
    Raises RuntimeError, without the address, if none could be read."""
    day = day or date.today()
    events: list[Event] = []
    errors: list[str] = []
    addresses = urls.split()
    for url in addresses:
        if url.lower().startswith("webcal://"):
            url = "https://" + url[len("webcal://"):]
        try:
            resp = requests.get(url, timeout=timeout, headers={"User-Agent": "stackchan-mcp/1.0"})
            if resp.status_code != 200:
                raise RuntimeError(f"HTTP {resp.status_code}")
            text = resp.content.decode("utf-8", errors="replace")
            if "BEGIN:VCALENDAR" not in text:
                raise RuntimeError("no es un calendario .ics")
            events += [e for e in events_on(text, day)
                       if not any(e.title == o.title and e.start == o.start for o in events)]
        except RuntimeError as exc:
            errors.append(str(exc))
        except Exception as exc:  # noqa: BLE001 - its text may hold the private address
            errors.append(type(exc).__name__)
    if errors and len(errors) == len(addresses):
        raise RuntimeError(", ".join(errors))
    events.sort(key=lambda e: (e.start is not None, e.start or datetime.min))
    return events
