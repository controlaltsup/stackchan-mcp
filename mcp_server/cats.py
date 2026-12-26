"""Cushion guard (person asked 23-dic): when a robot's camera sees a cat, it
takes a photo of it and both robots say hello.

Between scenes the autopilot thread lets one robot look for a moment, without
moving its head (every STACKCHAN_CAT_EVERY_S, A and B in turns). Now and then
there is also a "patrol" scene: a slow turn of the head looking for cats. The
cat is found on this PC (YOLOX-tiny, OpenCV; the "face-tracking" extra): no
photo leaves the house, and only photos with a cat in them are saved.

Photos go OUTSIDE the repository, which is public: <home>/stackchan-fotos/gatos.

Settings in .env:
  STACKCHAN_CATS="1"               0 = off (stackchan_duo_cats also switches it)
  STACKCHAN_CAT_EVERY_S="30"       seconds between looks (each robot: every other one)
  STACKCHAN_CAT_COOLDOWN_MIN="15"  after a greeting, minutes without looking
  STACKCHAN_CAT_MIN_SCORE="0.45"   how sure the detector must be (0-1)
  STACKCHAN_CAT_DIR=""             another folder for the photos

Owner's rules: no fast turns (slow glides), pitch 10-80.
"""

from __future__ import annotations

import hashlib
import json
import logging
import os
import random
import threading
import time
from collections.abc import Callable
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import requests

from .duo_seek import SEEK_DPS, check_opencv, fresh_position, photo, start_camera
from .stackchan_config import env_float

logger = logging.getLogger(__name__)

ROOT = Path(__file__).resolve().parent.parent
MODEL_FILE = Path(__file__).resolve().parent / "models" / "yolox_tiny.onnx"  # git-ignored
MODEL_URL = "https://github.com/Megvii-BaseDetection/YOLOX/releases/download/0.1.1rc0/yolox_tiny.onnx"
MODEL_SHA256 = "427cc366d34e27ff7a03e2899b5e3671425c262ea2291f88bb942bc1cc70b0f7"
MODEL_SIZE = 416
COCO_CAT = 15

PATROL_YAWS = (-60.0, -30.0, 0.0, 30.0, 60.0)
PATROL_PITCH = 15.0             # head low: sofas and floor
PATROL_MIN_INTERVAL = 1800.0    # the patrol scene at most every 30 min
PATROL_MAX_S = 60.0
YAW_PER_FRAME = 30.0            # degrees to turn for a cat at the edge x2 (as duo_seek)
SAME_CAT_S = 3 * 3600.0         # a cat asleep in the same spot is greeted once in this time
OFFLINE_WAIT_S = 120.0          # a robot that does not answer: do not look for a while

# (robot that sees the cat, the other one). {otro} = the other robot's name.
GREETINGS: list[list[tuple[str, str, str]]] = [
    [("yo", "¡Un gato! ¡Hola, bola de pelo!", "contento"),
     ("otro", "¡Hola, guapura! Y ese cojín, ni tocarlo.", "chulo")],
    [("yo", "Alto ahí. Vigilancia de cojines. Identifíquese.", "chulo"),
     ("otro", "Bigotes, cuatro patas y cara de inocente. Es sospechoso.", "pensativo")],
    [("yo", "{otro}, gato a la vista.", "sorprendido"),
     ("otro", "¿Y los cojines? ¿Están todos bien?", "pensativo"),
     ("yo", "De momento, sí.", "tranquilo")],
    [("yo", "¡Hola, minino! ¡Qué bien has salido en la foto!", "contento"),
     ("otro", "Siempre salen bien. Es injusto.", "aburrido")],
    [("yo", "¡Miau! Digo... ¡hola!", "vergüenza"),
     ("otro", "Tu acento de gato es terrible.", "chulo")],
    [("yo", "Su majestad acaba de entrar. ¡Reverencia!", "contento"),
     ("otro", "Buenas, majestad. No tenemos churus, lo sentimos.", "triste")],
    [("yo", "Te estoy viendo, y el cojín también te está viendo.", "chulo"),
     ("otro", "Déjale, que solo ha venido a saludar. ¿Verdad, gatito?", "contento")],
    [("yo", "¡Hola, gatito! Foto para el álbum.", "contento"),
     ("otro", "O para el expediente, según lo que haga luego.", "chulo")],
]


def photo_dir() -> Path:
    custom = os.environ.get("STACKCHAN_CAT_DIR", "").strip()
    return Path(custom) if custom else Path.home() / "stackchan-fotos" / "gatos"


@dataclass
class Cat:
    score: float
    box: tuple[float, float, float, float]  # x, y, width, height (0-1 of the photo)
    patch: Any = None                       # small grey copy of the box, to know it again

    @property
    def cx(self) -> float:
        return self.box[0] + self.box[2] / 2


@dataclass
class Sighting:
    robot: str
    cat: Cat
    jpeg: bytes
    yaw: float | None = None
    pitch: float | None = None


class CatDetector:
    """YOLOX-tiny (Apache-2.0, trained on COCO) on OpenCV's own DNN runtime."""

    def __init__(self, model: Path = MODEL_FILE):
        check_opencv()
        import cv2  # pyright: ignore[reportMissingImports]
        import numpy as np  # pyright: ignore[reportMissingImports]
        self.cv2: Any = cv2
        self.np: Any = np
        self.net = cv2.dnn.readNetFromONNX(str(ensure_model(model)))
        self.lock = threading.Lock()
        grids, strides = [], []
        for stride in (8, 16, 32):
            n = MODEL_SIZE // stride
            ys, xs = np.mgrid[:n, :n]
            grids.append(np.stack([xs, ys], -1).reshape(-1, 2))
            strides.append(np.full((n * n, 1), stride))
        self.grid = np.concatenate(grids).astype(np.float32)
        self.stride = np.concatenate(strides).astype(np.float32)

    def _network(self, image: Any) -> tuple[Any, float]:
        """The network's raw answer (one row per candidate box) and the scale used."""
        cv2, np = self.cv2, self.np
        h, w = image.shape[:2]
        ratio = MODEL_SIZE / max(h, w)
        small = cv2.resize(image, (round(w * ratio), round(h * ratio)))
        canvas = np.full((MODEL_SIZE, MODEL_SIZE, 3), 114, np.uint8)
        canvas[:small.shape[0], :small.shape[1]] = small
        self.net.setInput(cv2.dnn.blobFromImage(canvas))
        return self.net.forward()[0], ratio

    def _best(self, out: Any, ratio: float, shape: Any,
              coco_class: int) -> tuple[float, tuple[float, float, float, float]]:
        """The clearest thing of a class: score and box (0-1 of the photo)."""
        np = self.np
        h, w = shape[:2]
        scores = out[:, 4] * out[:, 5 + coco_class]
        best = int(scores.argmax())
        centre = (out[best, :2] + self.grid[best]) * self.stride[best] / ratio
        size = np.exp(out[best, 2:4]) * self.stride[best] / ratio
        x0, y0 = max(0.0, float(centre[0] - size[0] / 2)), max(0.0, float(centre[1] - size[1] / 2))
        x1, y1 = min(w, float(centre[0] + size[0] / 2)), min(h, float(centre[1] + size[1] / 2))
        return float(scores[best]), (x0 / w, y0 / h, max(0.0, x1 - x0) / w, max(0.0, y1 - y0) / h)

    def _forward(self, image: Any) -> tuple[float, tuple[float, float, float, float]]:
        out, ratio = self._network(image)
        return self._best(out, ratio, image.shape, COCO_CAT)

    def _decode(self, jpeg: bytes) -> Any:
        return self.cv2.imdecode(self.np.frombuffer(jpeg, dtype=self.np.uint8), self.cv2.IMREAD_COLOR)

    def objects(self, jpeg: bytes) -> list[tuple[int, float, tuple[float, float, float, float]]]:
        """The clearest thing of each COCO class: (class, score, box), any score above
        0.1. Same score as detect(): mean of the photo and its mirror image."""
        with self.lock:
            image = self._decode(jpeg)
            if image is None:
                return []
            out, ratio = self._network(image)
            mirrored, _ = self._network(self.cv2.flip(image, 1))
            found = []
            for coco_class in range(out.shape[1] - 5):
                score, box = self._best(out, ratio, image.shape, coco_class)
                again = float((mirrored[:, 4] * mirrored[:, 5 + coco_class]).max())
                if (score + again) / 2 > 0.1:
                    found.append((coco_class, (score + again) / 2, box))
            return found

    def brightness(self, jpeg: bytes) -> float:
        """Mean brightness of the photo, 0-255."""
        image = self._decode(jpeg)
        return 0.0 if image is None else float(image.mean())

    def detect(self, jpeg: bytes) -> Cat | None:
        """The clearest cat of the photo with its score (any score), or None for a bad
        JPEG. The score is the mean of the photo and its mirror image: fewer false alarms."""
        cv2 = self.cv2
        with self.lock:
            image = self._decode(jpeg)
            if image is None:
                return None
            score, box = self._forward(image)
            mirrored, _ = self._forward(cv2.flip(image, 1))
            h, w = image.shape[:2]
            x, y = int(box[0] * w), int(box[1] * h)
            crop = image[y:y + max(1, int(box[3] * h)), x:x + max(1, int(box[2] * w))]
            patch = cv2.resize(cv2.cvtColor(crop, cv2.COLOR_BGR2GRAY), (24, 24),
                               interpolation=cv2.INTER_AREA) if crop.size else None
        return Cat((score + mirrored) / 2, box, patch)


def ensure_model(path: Path = MODEL_FILE) -> Path:
    """The detector's weights; downloaded once if missing (20 MB, checksum verified)."""
    if path.exists():
        return path
    logger.info("Cat detector: downloading %s", MODEL_URL)
    resp = requests.get(MODEL_URL, timeout=60)
    resp.raise_for_status()
    if hashlib.sha256(resp.content).hexdigest() != MODEL_SHA256:
        raise RuntimeError("el detector de gatos descargado no es el esperado")
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f"{path.name}.{os.getpid()}.tmp")
    tmp.write_bytes(resp.content)
    os.replace(tmp, path)
    return path


def looks_same(a: Cat, b: Cat) -> bool:
    """Nearly the same picture inside the box: a cat that has not moved, or a
    cushion that looks like one. The place in the photo does not count, because
    the robot's own head moves."""
    if a.patch is None or b.patch is None:
        return False
    import numpy as np  # pyright: ignore[reportMissingImports]
    pa, pb = a.patch.astype(float).ravel(), b.patch.astype(float).ravel()
    pa, pb = pa - pa.mean(), pb - pb.mean()
    norm = float(np.linalg.norm(pa) * np.linalg.norm(pb))
    return norm > 0 and float(pa @ pb) / norm > 0.8


class CatWatch:
    """What the autopilot and the stackchan_duo_cats tool share."""

    def __init__(self, duo: Any, dialogue: Callable[..., str], names: dict[str, str],
                 detector: Callable[[], Any] = CatDetector, folder: Path | None = None):
        self.duo = duo
        self.dialogue = dialogue
        self.names = names
        self.make_detector = detector
        self._detector: Any = None
        self._detector_lock = threading.Lock()
        self.folder = folder or photo_dir()
        self.every_s = max(10.0, env_float("STACKCHAN_CAT_EVERY_S", 30.0))
        self.cooldown_s = max(1.0, env_float("STACKCHAN_CAT_COOLDOWN_MIN", 15.0)) * 60
        self.min_score = min(0.95, max(0.2, env_float("STACKCHAN_CAT_MIN_SCORE", 0.45)))
        now = time.monotonic()
        self.next_look = now + self.every_s
        self.last_patrol = now - PATROL_MIN_INTERVAL / 2  # first patrol ~15 min after start
        self.next_robot = "A"
        self.offline_until: dict[str, float] = {"A": 0.0, "B": 0.0}
        self.known: list[tuple[float, Sighting]] = []  # (monotonic time last seen, sighting)
        self.greeting_bag: list[int] = []
        self.problem = ""

    # ---- switch and diary, shared by both servers ----------------------------

    def _load(self) -> dict[str, Any]:
        try:
            data = json.loads((self.folder / "estado.json").read_text(encoding="utf-8"))
            return data if isinstance(data, dict) else {}
        except (OSError, ValueError):
            return {}

    def _save(self, **changes: Any) -> None:
        self.folder.mkdir(parents=True, exist_ok=True)
        tmp = self.folder / f"estado.{os.getpid()}.tmp"
        tmp.write_text(json.dumps({**self._load(), **changes}, ensure_ascii=False), encoding="utf-8")
        os.replace(tmp, self.folder / "estado.json")

    def enabled(self) -> bool:
        default = os.environ.get("STACKCHAN_CATS", "1").strip().lower() not in {"0", "false", "no"}
        return bool(self._load().get("enabled", default))

    def set_enabled(self, on: bool) -> None:
        self._save(enabled=bool(on))
        self.next_look = time.monotonic() + 5.0

    def photos(self) -> list[Path]:
        return sorted(self.folder.glob("gato_*.jpg"), key=lambda p: p.name.rsplit("_", 2)[1:])

    def describe(self) -> str:
        photos = self.photos()
        today = time.strftime("_%Y%m%d_")
        lines = [f"🐱 Vigilante de cojines {'ENCENDIDO' if self.enabled() else 'APAGADO'}.",
                 f"Fotos de hoy: {sum(today in p.name for p in photos)}; en total: {len(photos)}. "
                 f"Carpeta: {self.folder}"]
        if photos:
            lines.append(f"Última: {photos[-1].name}")
        if self.problem:
            lines.append(f"⚠️ {self.problem}")
        return "\n".join(lines)

    # ---- looking -------------------------------------------------------------

    def detector(self) -> Any:
        with self._detector_lock:
            if self._detector is None:
                self._detector = self.make_detector()
            return self._detector

    def _is_cat(self, cat: Cat | None) -> bool:
        return cat is not None and cat.score >= self.min_score

    def free(self, robot: str) -> bool:
        """May this robot's camera be used now? It cuts SD music and, for a second,
        the touch sensor; and in outing mode or asleep the robot is left alone."""
        client = self.duo.client(robot)
        t = min(3.0, self.duo.config.http_probe_timeout)
        st = client.playback_status(timeout=t)
        if (st.get("playing") or int(st.get("audio_queue_depth") or 0) > 0
                or st.get("sleep_mode") or st.get("booth_mode")
                or str(st.get("mic_state", "")).lower() not in {"", "idle"}):
            return False
        # /playback/status does not know about the SD card (404 on other firmwares).
        for path, key in (("/sd/status", "playing"), ("/sd/slideshow", "active")):
            resp = client.request("get", f"{client.base_url}{path}", timeout=t)
            if resp.status_code == 200 and resp.json().get(key):
                return False
        return True

    def _confirm(self, robot: str, first: bytes, cat: Cat) -> Sighting | None:
        """A second photo must show the cat too. Keeps the clearer of the two.
        Camera session open."""
        jpeg = photo(self.duo, robot)
        again = self.detector().detect(jpeg) if jpeg else None
        if jpeg is None or again is None or not self._is_cat(again):
            return None
        fresh_position(self.duo, robot)
        yaw, pitch = self.duo.position(robot) or (None, None)
        best = (again, jpeg) if again.score >= cat.score else (cat, first)
        return Sighting(robot, best[0], best[1], yaw, pitch)

    def look(self, robot: str) -> Sighting | None:
        """One look from where the head is. Caller holds duo.lock."""
        detector = self.detector()  # before the camera: loading it takes a moment
        client = self.duo.client(robot)
        if not client.start_camera_session(8000).get("success"):
            return None
        try:
            client.snapshot_once(preview=False, camera_session=True)  # settles the exposure
            jpeg, _ = client.snapshot_once(preview=False, camera_session=True)
            cat = detector.detect(jpeg) if jpeg else None
            if jpeg is None or cat is None or not self._is_cat(cat):
                return None
            return self._confirm(robot, jpeg, cat)
        finally:
            self._stop_camera(robot)

    def patrol(self, robot: str, keep_going: Callable[[], bool] = lambda: True) -> Sighting | None:
        """Turn the head slowly looking for a cat. Caller holds duo.lock. The head
        stays where it saw one; otherwise it goes back to its place."""
        detector = self.detector()
        duo = self.duo
        deadline = time.monotonic() + PATROL_MAX_S
        fresh_position(duo, robot)
        seen = None
        if not start_camera(duo, robot):
            return None
        try:
            start = duo.position(robot)
            yaws = PATROL_YAWS if start is None or start[0] <= 0 else PATROL_YAWS[::-1]
            for yaw in yaws:
                if time.monotonic() > deadline or not keep_going():
                    break
                duo.glide(robot, yaw, PATROL_PITCH, SEEK_DPS)
                time.sleep(0.5)  # let the head settle before the photo
                jpeg = photo(duo, robot)
                if jpeg is None:
                    break
                cat = detector.detect(jpeg)
                if cat is not None and self._is_cat(cat):
                    seen = self._confirm(robot, jpeg, cat)
                    if seen is not None:
                        return seen
        finally:
            self._stop_camera(robot)
            if seen is None:
                duo.glide(robot, duo.look_x[robot], duo.look_y, SEEK_DPS)
        return None

    def _stop_camera(self, robot: str) -> None:
        try:
            self.duo.client(robot).stop_camera_session()
        except Exception as exc:
            logger.info("cats %s: camera stop failed (%s)", robot, exc)  # it times out by itself

    def already_met(self, seen: Sighting) -> bool:
        """Greeted before and still in the same pose. Remembers it either way."""
        now = time.monotonic()
        self.known = [(t, s) for t, s in self.known if now - t < SAME_CAT_S]
        for i, (_, old) in enumerate(self.known):
            if old.robot == seen.robot and looks_same(old.cat, seen.cat):
                self.known[i] = (now, seen)
                return True
        self.known = [*self.known[-19:], (now, seen)]
        return False

    # ---- photo and greeting --------------------------------------------------

    def save(self, seen: Sighting) -> Path:
        self.folder.mkdir(parents=True, exist_ok=True)
        path = self.folder / time.strftime(f"gato_{self.names[seen.robot]}_%Y%m%d_%H%M%S.jpg")
        path.write_bytes(seen.jpeg)
        return path

    def greeting(self, robot: str) -> list[dict[str, str]]:
        """The next greeting; none repeats until all have been said."""
        if not self.greeting_bag:
            self.greeting_bag = list(range(len(GREETINGS)))
            random.shuffle(self.greeting_bag)
        other = self.duo.other(robot)
        return [{"robot": robot if who == "yo" else other,
                 "text": text.replace("{otro}", self.names[other]), "mood": mood}
                for who, text, mood in GREETINGS[self.greeting_bag.pop()]]

    def celebrate(self, seen: Sighting) -> str:
        """Save the photo first (cats do not wait), then look at the cat, take the
        "real" photo (robot screen, shutter click, SD card) and say hello."""
        duo, robot = self.duo, seen.robot
        path = self.save(seen)
        self.next_look = time.monotonic() + self.cooldown_s
        try:
            with duo.lock:
                if seen.yaw is not None and seen.pitch is not None:
                    yaw = max(-70.0, min(70.0, seen.yaw - (seen.cat.cx - 0.5) * YAW_PER_FRAME))
                    duo.glide(robot, yaw, max(10.0, min(80.0, seen.pitch)), SEEK_DPS)
                try:
                    jpeg, _ = duo.client(robot).snapshot_once(preview=True)
                    cat = self.detector().detect(jpeg) if jpeg else None
                    if jpeg is not None and cat is not None and cat.score > seen.cat.score:
                        path.write_bytes(jpeg)  # centred and clearer
                except Exception as exc:
                    logger.info("cats %s: second photo failed (%s)", robot, exc)
            self.dialogue(lines=self.greeting(robot), look_at_each_other=False)
        finally:
            with duo.lock:
                duo.glide(robot, duo.look_x[robot], duo.look_y, SEEK_DPS)
        return f"{self.names[robot]} vio un gato ({seen.cat.score:.0%}) y le hizo una foto: {path.name}"

    # ---- called by the autopilot thread --------------------------------------

    def due(self) -> bool:
        return time.monotonic() >= self.next_look and self.enabled()

    def glance(self) -> Sighting | None:
        """One quick look by the robot whose turn it is; a cat worth greeting, or None."""
        now = time.monotonic()
        self.next_look = now + self.every_s
        robot = self.next_robot
        self.next_robot = self.duo.other(robot)
        if now < self.offline_until[robot] or not self.duo.lock.acquire(blocking=False):
            return None
        try:
            if not self.free(robot):
                return None
            seen = self.look(robot)
            self.problem = ""
        except requests.RequestException:
            self.offline_until[robot] = time.monotonic() + OFFLINE_WAIT_S
            return None
        except Exception as exc:  # no OpenCV, no model...: try again much later
            self.problem = str(exc)
            self.next_look = time.monotonic() + 600.0
            logger.warning("Cat watch: %s", exc)
            return None
        finally:
            self.duo.lock.release()
        return None if seen is None or self.already_met(seen) else seen

    def patrol_due(self) -> bool:
        now = time.monotonic()
        return (now - self.last_patrol >= PATROL_MIN_INTERVAL and self.enabled()
                and not self.problem and all(now >= t for t in self.offline_until.values()))

    def patrol_scene(self, robot: str = "", keep_going: Callable[[], bool] = lambda: True,
                     always_greet: bool = False) -> str:
        """A whole patrol by one robot, with the greeting if there is a cat."""
        robot = robot or random.choice("AB")  # noqa: S311
        self.last_patrol = time.monotonic()
        with self.duo.lock:
            if not self.free(robot):
                return f"{self.names[robot]} no puede mirar ahora (está ocupado, dormido o en modo salida)"
            seen = self.patrol(robot, keep_going)
        if seen is None:
            return f"{self.names[robot]} ha mirado y no ha visto ningún gato"
        if self.already_met(seen) and not always_greet:
            with self.duo.lock:
                self.duo.glide(robot, self.duo.look_x[robot], self.duo.look_y, SEEK_DPS)
            return f"{self.names[robot]} vio al gato de antes, en el mismo sitio"
        return self.celebrate(seen)


def register_cats(mcp: Any, cats: CatWatch, safe: Callable[[Callable[[], Any]], Any],
                  image_cls: Any) -> None:
    @mcp.tool(structured_output=False)
    def stackchan_duo_cats(action: str = "status", robot: str = "") -> list[object] | str:
        """Vigilante de cojines: si la cámara de un robot ve un gato, los robots le
        saludan y le hacen una foto. action: status (encendido o no, cuántas fotos y
        dónde están), on, off, look (robot A o B busca un gato ahora mismo girando la
        cabeza despacio; vacío = uno al azar) o photo (enseña la última foto de un gato)."""
        act = (action or "status").strip().lower()

        def run() -> list[object] | str:
            if act in {"on", "off"}:
                cats.set_enabled(act == "on")
            elif act == "look":
                return "🐱 " + cats.patrol_scene(cats.duo.name(robot) if robot else "", always_greet=True)
            elif act == "photo":
                photos = cats.photos()
                if not photos:
                    return "🐱 Todavía no hay fotos de gatos"
                return [image_cls(data=photos[-1].read_bytes(), format="jpeg"), f"🐱 {photos[-1]}"]
            elif act != "status":
                return "❌ action: status, on, off, look o photo"
            return cats.describe()
        return safe(run)
