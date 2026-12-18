"""Follow a face with a robot's head, from the PC (tanda 3, 18-dic).

The robot only takes photos; the PC finds the face (OpenCV, the optional
"face-tracking" extra) and moves the head in small, slow steps. Runs in a
background thread for a limited time, then the head goes back slowly.

Hard rules of the owner: no fast turns (steps of a few degrees, ~15 deg/s at
most), pitch always 10-80 (here 10-55), yaw within +-60.
"""

from __future__ import annotations

import logging
import threading
import time
from pathlib import Path
from typing import Any, Callable

from dataclasses import replace

from .activity import note_activity, tool_in_use
from .face_tracking import FaceBox, FaceMotionController, FaceTrackingSettings, select_face
from .stackchan_config import env_float

logger = logging.getLogger("stackchan.face_follow")

FOLLOW_MAX_SECONDS = 270  # below the 300 s "busy" mark of activity.py
# Slow on purpose: <= 6 deg per step, one step every >= 0.4 s -> <= 15 deg/s.
FOLLOW_SETTINGS = FaceTrackingSettings(
    fps=2.0,
    lost_timeout_seconds=6.0,
    dead_zone_x=0.12,
    dead_zone_y=0.15,
    smoothing_alpha=0.45,
    yaw_gain=12.0,
    pitch_gain=8.0,
    max_yaw_step=6.0,
    max_pitch_step=4.0,
    yaw_limit=60.0,
    pitch_min=10.0,
    pitch_max=55.0,
    min_command_delta=1.0,
    min_command_interval=0.4,
    acquire_frames=2,
    speed=15,
)
# Which way the head must turn when the face is right of / below the centre;
# flip with -1 / 1 in .env if a robot turns away from the face.
FOLLOW_SETTINGS = replace(
    FOLLOW_SETTINGS,
    yaw_direction=-1.0 if env_float("STACKCHAN_FOLLOW_YAW_DIRECTION", -1.0) < 0 else 1.0,
    pitch_direction=-1.0 if env_float("STACKCHAN_FOLLOW_PITCH_DIRECTION", -1.0) < 0 else 1.0,
)


class FaceDetector:
    """OpenCV Haar face detector (same as scripts/stackchan_face_tracker.py)."""

    def __init__(self, min_face_pixels: int = 30):
        try:
            import cv2  # pyright: ignore[reportMissingImports]
            import numpy as np  # pyright: ignore[reportMissingImports]
        except ImportError as exc:
            raise RuntimeError(
                "Falta OpenCV en el PC. En PowerShell: cd C:\\Users\\David\\stackchan-mcp ; "
                "uv sync --inexact --extra face-tracking  (y reinicia Claude Desktop)"
            ) from exc
        self.cv2: Any = cv2
        self.np = np
        cascade = Path(cv2.data.haarcascades) / "haarcascade_frontalface_default.xml"
        self.detector = cv2.CascadeClassifier(str(cascade))
        if self.detector.empty():
            raise RuntimeError(f"No se pudo cargar el detector de caras: {cascade}")
        self.clahe = cv2.createCLAHE(clipLimit=2.0, tileGridSize=(8, 8))
        self.min_face = min_face_pixels

    def detect(self, jpeg: bytes) -> tuple[list[FaceBox], int, int]:
        with _detect_lock:  # OpenCV objects are shared by both robots' threads
            return self._detect(jpeg)

    def _detect(self, jpeg: bytes) -> tuple[list[FaceBox], int, int]:
        image = self.cv2.imdecode(self.np.frombuffer(jpeg, dtype=self.np.uint8), self.cv2.IMREAD_COLOR)
        if image is None:
            raise ValueError("la cámara devolvió un JPEG no válido")
        gray = self.cv2.cvtColor(image, self.cv2.COLOR_BGR2GRAY)
        opts = {"scaleFactor": 1.05, "minNeighbors": 5, "minSize": (self.min_face, self.min_face)}
        found = self.detector.detectMultiScale(self.clahe.apply(gray), **opts)
        if len(found) == 0:
            found = self.detector.detectMultiScale(self.cv2.equalizeHist(gray), **opts)
        h, w = gray.shape[:2]
        return [FaceBox(int(x), int(y), int(bw), int(bh)) for x, y, bw, bh in found], w, h


_detector: FaceDetector | None = None
_detector_lock = threading.Lock()
_detect_lock = threading.Lock()


def get_detector() -> FaceDetector:
    global _detector
    with _detector_lock:
        if _detector is None:
            _detector = FaceDetector()
        return _detector


class FollowSession:
    """One robot following a face for up to `seconds`."""

    def __init__(self, robot: str, client: Any, seconds: float, home: tuple[float, float],
                 on_end: Callable[[str, str], None] | None = None, *,
                 get_pose: Callable[[], tuple[float, float] | None],
                 glide: Callable[[float, float], Any]):
        """get_pose: checked servo read (None if unknown). glide: slow smooth
        move (Duo.glide), used for the big moves at the start and the end."""
        self.robot = robot
        self.client = client
        self.get_pose = get_pose
        self.glide = glide
        self.seconds = max(5.0, min(float(seconds), FOLLOW_MAX_SECONDS))
        self.home = home
        self.on_end = on_end
        self.stop_event = threading.Event()
        self.thread = threading.Thread(target=self._run, name=f"stackchan-follow-{robot}", daemon=True)
        self.status = "empezando"
        self.faces_seen = 0
        self.moves = 0
        self.started = time.monotonic()

    def start(self) -> None:
        self.thread.start()

    def stop(self) -> None:
        self.stop_event.set()

    def alive(self) -> bool:
        return self.thread.is_alive()


    def _run(self) -> None:
        reason = "tiempo acabado"
        # The autopilot waits while it follows, and while the head goes back.
        with tool_in_use():
            camera = False
            try:
                camera, reason = self._follow()
            except Exception as exc:  # noqa: BLE001
                reason = f"error: {exc}"
                logger.warning("follow %s: %s", self.robot, exc)
                camera = True  # unknown state: stop it anyway
            finally:
                if camera:
                    try:
                        self.client.stop_camera_session()
                    except Exception:  # noqa: BLE001
                        pass
                try:  # back to the usual pose with a slow glide
                    self.glide(*self.home)
                except Exception as exc:  # noqa: BLE001
                    logger.warning("follow %s: return glide failed: %s", self.robot, exc)
                self.status = f"terminado: {reason}"
                if self.on_end:
                    self.on_end(self.robot, reason)

    def _follow(self) -> tuple[bool, str]:
        """Returns (camera session maybe open, why it ended)."""
        detector = get_detector()
        controller = FaceMotionController(FOLLOW_SETTINGS)
        # Start from a pose inside the follow range, reached by a slow glide.
        pose = self.get_pose()
        if pose is None:
            start = self.home
            self.glide(*start)
        else:
            start = (max(-60.0, min(pose[0], 60.0)), max(10.0, min(pose[1], 55.0)))
            if abs(start[0] - pose[0]) > 1 or abs(start[1] - pose[1]) > 1:
                self.glide(*start)
        controller.reset(yaw=start[0], pitch=start[1])
        res = self.client.start_camera_session(8000)
        if not res.get("success"):
            return True, f"la cámara no arrancó ({res.get('error', res)})"
        self.status = "buscando una cara"
        interval = 1.0 / FOLLOW_SETTINGS.fps
        last_face = time.monotonic()
        last_note = 0.0
        previous: tuple[float, float] | None = None
        lost = False
        while not self.stop_event.is_set():
            t0 = time.monotonic()
            if t0 - self.started >= self.seconds:
                return True, "tiempo acabado"
            if t0 - last_note > 10.0:  # keeps the other server's autopilot waiting too
                note_activity()
                last_note = t0
            jpeg, _ = self.client.snapshot_once(preview=False, camera_session=True)
            if jpeg is None:
                return True, "la cámara dejó de dar fotos"
            faces, w, h = detector.detect(jpeg)
            face = select_face(faces, previous)
            now = time.monotonic()
            if face is None:
                self.status = "buscando una cara"
                if not lost and now - last_face > FOLLOW_SETTINGS.lost_timeout_seconds:
                    lost = True  # a new face later starts fresh, not smoothed to the old one
                    previous = None
                    controller.reset(yaw=controller.yaw, pitch=controller.pitch)
                if now - last_face > 30.0:
                    return True, "30 s sin ver ninguna cara"
            else:
                lost = False
                self.faces_seen += 1
                self.status = "siguiendo una cara"
                last_face = now
                previous = face.center
                cmd = controller.observe(face, frame_width=w, frame_height=h, now=now)
                if cmd is not None:
                    r = self.client.move(cmd.yaw, max(10.0, min(cmd.pitch, 80.0)),
                                         cmd.speed, interrupt_gesture=False)
                    if r.get("success") and r.get("ack", True):
                        controller.accept(cmd, now=now)
                        self.moves += 1
            self.stop_event.wait(max(0.05, interval - (time.monotonic() - t0)))
        return True, "parado"
