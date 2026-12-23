"""Reads a hand in a photo: piedra, papel or tijera (23-dic, asked by the owner).

Two small models from Google MediaPipe (hand_landmarker, Apache 2.0), kept in
mcp_server/models/, run on the PC with the OpenCV that is already installed for
face following: the first finds the palm, the second gives 21 points of the
hand. The shape comes from which fingers are stretched. Nothing leaves the PC.
"""

from __future__ import annotations

import math
import threading
from collections import Counter
from collections.abc import Iterable
from pathlib import Path
from typing import Any

MODELS_DIR = Path(__file__).resolve().parent / "models"
PALM_MODEL = MODELS_DIR / "hand_detector.tflite"
HAND_MODEL = MODELS_DIR / "hand_landmarks_detector.tflite"
PALM_SIZE = 192
HAND_SIZE = 224
PALM_MIN_SCORE = 0.4
HAND_MIN_SCORE = 0.5
SHAPES = ("piedra", "papel", "tijera")

# (knuckle, middle joint, tip) of index, middle, ring and little finger.
FINGERS = ((5, 6, 8), (9, 10, 12), (13, 14, 16), (17, 18, 20))


def _angle(a: Any, b: Any, c: Any) -> float:
    """Angle in degrees at b of the corner a-b-c (180 = straight)."""
    u = [a[i] - b[i] for i in range(3)]
    v = [c[i] - b[i] for i in range(3)]
    norm = math.hypot(*u) * math.hypot(*v)
    if norm < 1e-6:
        return 180.0
    cos = sum(p * q for p, q in zip(u, v, strict=True)) / norm
    return math.degrees(math.acos(max(-1.0, min(1.0, cos))))


def stretched_fingers(points: Any) -> list[bool]:
    """Index, middle, ring and little finger: True = stretched."""
    out = []
    for knuckle, joint, tip in FINGERS:
        straight = _angle(points[knuckle], points[joint], points[tip]) > 130
        reach = math.dist(points[tip], points[0]) > math.dist(points[joint], points[0])
        out.append(straight and reach)
    return out


def shape_from_points(points: Any) -> str | None:
    """Shape of a hand given its 21 (x, y, z) points, or None if it is none of
    the three (e.g. only one finger up)."""
    fingers = stretched_fingers(points)
    if sum(fingers) == 0:
        return "piedra"
    if fingers == [True, True, False, False]:
        return "tijera"
    if sum(fingers) >= 3:
        return "papel"
    return None


def vote(shapes: Iterable[str | None], needed: int = 2) -> str | None:
    """The shape seen in at least `needed` photos and more often than any other."""
    top = Counter(s for s in shapes if s).most_common(2)
    if not top or top[0][1] < needed or (len(top) > 1 and top[1][1] == top[0][1]):
        return None
    return top[0][0]


class HandReader:
    def __init__(self) -> None:
        try:
            import cv2  # pyright: ignore[reportMissingImports]
            import numpy as np  # pyright: ignore[reportMissingImports]
        except ImportError as exc:
            raise RuntimeError(
                "Falta OpenCV en el PC. En PowerShell: cd C:\\Users\\David\\stackchan-mcp ; "
                "uv sync --inexact --extra face-tracking  (y reinicia Claude Desktop)") from exc
        for path in (PALM_MODEL, HAND_MODEL):
            if not path.exists():
                raise RuntimeError(f"Falta el modelo de manos {path}")
        self.cv2: Any = cv2
        self.np: Any = np
        # From memory: OpenCV on Windows cannot open paths with accents.
        self.palm = cv2.dnn.readNetFromTFLite(np.frombuffer(PALM_MODEL.read_bytes(), np.uint8))
        self.hand = cv2.dnn.readNetFromTFLite(np.frombuffer(HAND_MODEL.read_bytes(), np.uint8))
        # Fixed grid of the palm model: 24x24 cells with 2 boxes, 12x12 with 6.
        cells = [((x + 0.5) / n, (y + 0.5) / n)
                 for n, boxes in ((24, 2), (12, 6)) for y in range(n) for x in range(n)
                 for _ in range(boxes)]
        self.anchors = np.array(cells, dtype=np.float32)
        self.lock = threading.Lock()  # the networks are not thread safe

    def shape(self, jpeg: bytes) -> tuple[bool, str | None]:
        """(is there a hand?, its shape or None if unclear) for one photo."""
        image = self.cv2.imdecode(self.np.frombuffer(jpeg, dtype=self.np.uint8),
                                  self.cv2.IMREAD_COLOR)
        if image is None:
            return False, None
        points = self.points(image)
        return (False, None) if points is None else (True, shape_from_points(points))

    def points(self, image: Any) -> Any:
        """21 (x, y, z) points of the clearest hand, turned upright, or None."""
        rgb = self.cv2.cvtColor(image, self.cv2.COLOR_BGR2RGB)
        with self.lock:
            palm = self._find_palm(rgb)
            return None if palm is None else self._read_hand(rgb, *palm)

    def _find_palm(self, rgb: Any) -> tuple[float, float, float, float] | None:
        """(centre x, centre y, side, turn in radians) of the square with the hand."""
        cv2, np = self.cv2, self.np
        h, w = rgb.shape[:2]
        side = max(h, w)
        square = np.zeros((side, side, 3), np.uint8)
        left, top = (side - w) // 2, (side - h) // 2
        square[top:top + h, left:left + w] = rgb
        self.palm.setInput(cv2.dnn.blobFromImage(square, 1 / 255.0, (PALM_SIZE, PALM_SIZE)))
        scores, boxes = self.palm.forward(["Identity_1", "Identity"])
        scores = scores.reshape(-1)
        best = int(scores.argmax())
        if 1 / (1 + math.exp(-float(np.clip(scores[best], -50, 50)))) < PALM_MIN_SCORE:
            return None
        raw = boxes.reshape(-1, 18)[best] / PALM_SIZE
        ax, ay = self.anchors[best]
        cx, cy = (raw[0] + ax) * side - left, (raw[1] + ay) * side - top
        size = max(raw[2], raw[3]) * side
        # Turn the hand so that wrist -> middle finger points up.
        dx, dy = raw[8] - raw[4], raw[9] - raw[5]
        turn = math.pi / 2 - math.atan2(-dy, dx)
        # The palm box is moved towards the fingers and enlarged to hold them.
        cx += 0.5 * size * math.sin(turn)
        cy -= 0.5 * size * math.cos(turn)
        return float(cx), float(cy), float(size * 2.6), turn

    def _read_hand(self, rgb: Any, cx: float, cy: float, side: float, turn: float) -> Any:
        cv2, np = self.cv2, self.np
        if side < 8:
            return None
        k = HAND_SIZE / side
        cos, sin = math.cos(turn) * k, math.sin(turn) * k
        half = HAND_SIZE / 2
        matrix = np.array([[cos, sin, half - cos * cx - sin * cy],
                           [-sin, cos, half + sin * cx - cos * cy]], dtype=np.float32)
        crop = cv2.warpAffine(rgb, matrix, (HAND_SIZE, HAND_SIZE))
        self.hand.setInput(cv2.dnn.blobFromImage(crop, 1 / 255.0))
        points, present = self.hand.forward(["Identity", "Identity_1"])
        if float(present.reshape(-1)[0]) < HAND_MIN_SCORE:
            return None
        return points.reshape(21, 3)


_reader: HandReader | None = None
_reader_lock = threading.Lock()


def get_reader() -> HandReader:
    global _reader
    with _reader_lock:
        if _reader is None:
            _reader = HandReader()
        return _reader
