"""Robots look for each other with the camera (18-dic, asked by the owner).

Each robot fills its screen with its own beacon colour (A green, B magenta;
POST /message {"fill":[r,g,b]}, the LEDs are not in the other's view) and
turns its head slowly, taking photos. The PC looks for the other robot's
colour in each photo (OpenCV, the optional "face-tracking" extra). When a
robot sees the other near the middle of its photo it stops there; once both
have seen each other they say "¡Te encontré!", make a shy face and show a
LED rainbow for a few seconds.

Hard rules of the owner: no fast turns (slow glides, ~20 deg/s), pitch 10-80,
yaw here within +-70.
"""

from __future__ import annotations

import logging
import random
import time
from typing import Any

from .stackchan_config import env_float

logger = logging.getLogger("stackchan.duo_seek")

BEACON = {"A": (0, 255, 0), "B": (255, 0, 255)}
# HSV hue ranges (OpenCV 0-179) of each beacon as the camera sees it.
BEACON_HUES = {"A": [(40, 90)], "B": [(135, 179), (0, 3)]}
SEEK_YAWS = list(range(-70, 71, 14))  # 11 stops, 14 deg apart
SEEK_PITCH = 10.0  # head down: the other robot's screen is in view
START_DPS = 6.0                       # first turn of the search, extra gentle
SEEK_DPS = 10.0                       # slow glide between stops (owner: never brusque)
MAX_SECONDS = 240.0


def min_pixels() -> int:
    return int(env_float("STACKCHAN_SEEK_MIN_PIXELS", 300.0))  # a screen is big


def find_colour(jpeg: bytes, robot_seen: str) -> tuple[int, float] | None:
    """Pixels of `robot_seen`'s beacon colour and their mean x (0-1), or None."""
    import cv2  # pyright: ignore[reportMissingImports]
    import numpy as np  # pyright: ignore[reportMissingImports]
    image = cv2.imdecode(np.frombuffer(jpeg, dtype=np.uint8), cv2.IMREAD_COLOR)
    if image is None:
        return None
    hsv = cv2.cvtColor(image, cv2.COLOR_BGR2HSV)
    mask = None
    for lo, hi in BEACON_HUES[robot_seen]:
        m = cv2.inRange(hsv, (lo, 100, 90), (hi, 255, 255))
        mask = m if mask is None else cv2.bitwise_or(mask, m)
    mask = cv2.morphologyEx(mask, cv2.MORPH_OPEN, np.ones((3, 3), np.uint8))
    count = int(cv2.countNonZero(mask))
    if count == 0:
        return None
    xs = np.nonzero(mask)[1]
    return count, float(xs.mean()) / mask.shape[1]


def check_opencv() -> None:
    try:
        import cv2  # noqa: F401  # pyright: ignore[reportMissingImports]
    except ImportError as exc:
        raise RuntimeError(
            "Falta OpenCV en el PC. En PowerShell: cd C:\\Users\\David\\stackchan-mcp ; "
            "uv sync --inexact --extra face-tracking  (y reinicia Claude Desktop)") from exc


def show_beacon(duo: Any, robot: str, seconds: int = 12) -> None:
    client = duo.client(robot)
    client.request("post", f"{client.base_url}/message",
                   json_body={"fill": list(BEACON[robot]), "seconds": seconds},
                   timeout=duo.config.http_command_timeout)


def photo(duo: Any, robot: str) -> bytes | None:
    client = duo.client(robot)
    for attempt in range(3):  # one busy frame should not end the search
        try:
            jpeg, _ = client.snapshot_once(preview=False, camera_session=True)
        except Exception as exc:  # noqa: BLE001
            logger.info("seek %s: photo failed (%s)", robot, exc)
            jpeg = None
        if jpeg is not None:
            return jpeg
        time.sleep(0.8)
        try:  # the session may have timed out: open it again
            client.start_camera_session(8000)
        except Exception:  # noqa: BLE001
            pass
    return None


def start_camera(duo: Any, robot: str) -> bool:
    client = duo.client(robot)
    for attempt in range(4):
        try:
            res = client.start_camera_session(8000)
            if res.get("success"):
                return True
            logger.info("seek %s: camera start refused: %s", robot, res)
        except Exception as exc:  # noqa: BLE001
            logger.info("seek %s: camera start failed (%s)", robot, exc)
        time.sleep(1.0 + attempt)
    return False


def sweep(duo: Any, robot: str, deadline: float, log: list[str]) -> float | None:
    """Turn `robot` slowly over SEEK_YAWS (from the nearer end) taking photos;
    returns the yaw where it saw the other robot near the middle, or None."""
    other = "B" if robot == "A" else "A"
    client = duo.client(robot)
    pos = duo.position(robot) or (0.0, SEEK_PITCH)
    yaws = SEEK_YAWS if pos[0] <= 0 else list(reversed(SEEK_YAWS))
    if not start_camera(duo, robot):
        log.append(f"{robot}: la cámara no arrancó")
        return None
    best: tuple[int, float] | None = None
    try:
        for yaw in yaws:
            if time.monotonic() > deadline:
                break
            duo.glide(robot, yaw, SEEK_PITCH, SEEK_DPS)
            time.sleep(0.5)  # let the head settle before the photo
            jpeg = photo(duo, robot)
            if jpeg is None:
                log.append(f"{robot}: la cámara dejó de dar fotos")
                break
            hit = find_colour(jpeg, other)
            if hit is None or hit[0] < min_pixels():
                continue
            count, x = hit
            log.append(f"{robot} en {yaw}º ve {count} px del color de {other} (x={x:.2f})")
            if best is None or count > best[0]:
                best = (count, yaw)
            if 0.25 <= x <= 0.75:  # near the middle: facing it
                return float(yaw)
    finally:
        try:
            client.stop_camera_session()
        except Exception:  # noqa: BLE001
            pass
    if best is not None:  # seen, but never centred: take the best stop
        return float(best[1])
    return None


def fresh_position(duo: Any, robot: str) -> None:
    """Forget the cached head position so the next glide starts from the live
    servo reading: if the head moved by itself (firmware gesture, home, touch)
    a stale cache would make the first glide step a sudden jump."""
    for _ in range(4):  # a failed read would make the first move a plain (fast) jump
        duo.pos[robot] = None
        if duo.position(robot) is not None:
            return
        time.sleep(0.3)


def seek(duo: Any) -> tuple[bool, list[str]]:
    """Both robots look for each other in turns. Returns (found, log).
    Caller holds duo.lock and restores faces/LEDs afterwards."""
    check_opencv()
    log: list[str] = []
    for r in ("A", "B"):
        fresh_position(duo, r)
    deadline = time.monotonic() + MAX_SECONDS
    duo.both({r: (lambda r=r: duo.face(r, "thinking")) for r in ("A", "B")})
    # Start looking somewhere else, so there is something to search.
    # Gentle start (owner, 18-dic): a smaller first turn, slower than the search.
    duo.both({r: (lambda r=r: duo.glide(r, random.choice([-40, 40]), SEEK_PITCH, START_DPS)) for r in ("A", "B")})
    found: dict[str, float | None] = {"A": None, "B": None}
    first = random.choice("AB")
    try:
        for robot in (first, "B" if first == "A" else "A"):
            other = "B" if robot == "A" else "A"
            if found[other] is None:  # the one being looked for turns to the front
                duo.glide(other, duo.look_x[other], SEEK_PITCH, SEEK_DPS)
            show_beacon(duo, other, 60)  # the one being looked for shows its colour
            found[robot] = sweep(duo, robot, deadline, log)
            if found[robot] is None:
                # Not seen: point it back where they were placed (face to face).
                duo.glide(robot, duo.look_x[robot], SEEK_PITCH, SEEK_DPS)
    finally:
        for r in ("A", "B"):  # end the colour screens
            try:
                show_beacon(duo, r, 1)
            except Exception:  # noqa: BLE001
                pass
    return found["A"] is not None and found["B"] is not None, log


def rainbow(duo: Any, robot: str) -> None:
    client = duo.client(robot)
    client.request("post", f"{client.base_url}/led", json_body={"rainbow": True},
                   timeout=duo.config.http_command_timeout)


# ---- 18-dic: one robot looks around for the person's face ------------------

PERSON_YAWS = list(range(-60, 61, 15))
PERSON_PITCHES = (30.0, 45.0)


def seek_person(duo: Any, robot: str, deadline_s: float = 120.0) -> tuple[float, float] | None:
    """Turn `robot`'s head slowly over a few yaws and two pitches, taking photos,
    until a face is near the middle. Returns (yaw, pitch) or None. Caller holds
    duo.lock."""
    from .face_follow import get_detector
    detector = get_detector()  # raises with the OpenCV install hint
    client = duo.client(robot)
    fresh_position(duo, robot)
    deadline = time.monotonic() + deadline_s
    if not start_camera(duo, robot):
        return None
    try:
        for pitch in PERSON_PITCHES:
            yaws = PERSON_YAWS if pitch == PERSON_PITCHES[0] else list(reversed(PERSON_YAWS))
            for yaw in yaws:
                if time.monotonic() > deadline:
                    return None
                duo.glide(robot, yaw, pitch, SEEK_DPS)
                time.sleep(0.5)
                jpeg = photo(duo, robot)
                if jpeg is None:
                    return None
                faces, w, h = detector.detect(jpeg)
                if faces:
                    f = max(faces, key=lambda b: b.width * b.height)
                    cx = (f.x + f.width / 2) / w
                    # Small final correction towards the face (a few degrees, slow).
                    yaw2 = max(-70.0, min(70.0, yaw - (cx - 0.5) * 30.0))
                    duo.glide(robot, yaw2, pitch, SEEK_DPS)
                    return yaw2, pitch
    finally:
        try:
            client.stop_camera_session()
        except Exception:  # noqa: BLE001
            pass
    return None
