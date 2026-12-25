"""Build the robots' firmware and install it over Wi-Fi (asked for on 24-dic).

    uv run python -m mcp_server.firmware_update              build, then both robots
    uv run python -m mcp_server.firmware_update --robots B   only Leti
    uv run python -m mcp_server.firmware_update --no-build   send the last build

The robots are updated one after the other, and the second one is left alone if
the first one fails. The robot side, with the safety net, is
firmware/src/ota_service.h. The MCP tool runs this module as a separate process,
because a build takes longer than a tool call may last.
"""

import argparse
import hashlib
import hmac
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from collections.abc import Callable
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import requests

from .activity import note_activity, tool_in_use
from .stackchan_config import load_config

ROOT = Path(__file__).resolve().parents[1]
FIRMWARE_DIR = ROOT / "firmware"
PIO_ENV = "m5stack-cores3"
BIN_FILE = FIRMWARE_DIR / ".pio" / "build" / PIO_ENV / "firmware.bin"
BUILD_LOG = FIRMWARE_DIR / ".pio" / "firmware_update.log"
KEY_FILE = FIRMWARE_DIR / "src" / "ota_key.inc"
STATE_FILE = Path(tempfile.gettempdir()) / "stackchan_firmware.json"
NAMES = {"A": "David", "B": "Leti"}
COLOURS = {"A": (0, 0, 255), "B": (255, 60, 150)}  # David blue, Leti pink (heartbeat)

BUILD_TIMEOUT_S = 1800.0
BUSY_WAIT_S = 180.0     # a robot that is talking, dancing or playing the radio
SEND_TRIES = 3          # whole installs, if one arrives damaged
PIECE_BYTES = 256 * 1024
CUTS_MAX = 20           # lost connections in one send; it goes on where it was
CONFIRM_WAIT_S = 300.0  # longer than the robot's own trial (240 s) plus a restart
POLL_S = 3.0
START_WAIT_S = 15.0
STALE_S = 30.0          # no heartbeat for this long: that run died


class UpdateError(Exception):
    """A failure explained to the person."""


class SendError(UpdateError):
    """The image did not arrive whole; the robot kept its firmware."""


@dataclass
class Image:
    data: bytes
    sha256: str
    app_sha256: str  # what the robot reports once it runs this image


def load_image(path: Path) -> Image:
    try:
        data = path.read_bytes()
    except OSError as exc:
        raise UpdateError("no hay firmware compilado") from exc
    # ESP32 image header, then the app description (magic 0xABCD5432) at 0x20.
    if len(data) < 0x120 or data[0] != 0xE9 or data[0x20:0x24] != bytes.fromhex("3254cdab"):
        raise UpdateError("el archivo compilado no es un firmware válido")
    return Image(data, hashlib.sha256(data).hexdigest(), data[0xB0:0xD0].hex())


def load_key(path: Path) -> str:
    try:
        match = re.search(r'^#define STACKCHAN_OTA_KEY "([^"]{16,})"', path.read_text(encoding="utf-8"), re.M)
    except OSError:
        match = None
    if not match:
        raise UpdateError("falta la clave de actualización (firmware/src/ota_key.inc)")
    return match.group(1)


def sign(key: str, nonce: str, image: Image) -> str:
    message = f"stackchan-ota:{nonce}:{len(image.data)}:{image.sha256}"
    return hmac.new(key.encode(), message.encode(), hashlib.sha256).hexdigest()


def find_pio() -> str:
    found = shutil.which("pio") or shutil.which("platformio")
    if found:
        return found
    penv = Path.home() / ".platformio" / "penv"
    for candidate in (penv / "Scripts" / "pio.exe", penv / "bin" / "pio"):
        if candidate.exists():
            return str(candidate)
    raise UpdateError("no encuentro PlatformIO (pio) en el PC")


def build() -> None:
    env = {k: v for k, v in os.environ.items() if k not in {"VIRTUAL_ENV", "PYTHONPATH", "PYTHONHOME"}}
    env["PYTHONIOENCODING"] = "utf-8"  # a warning that quotes Japanese comments hangs pio in cp1252
    BUILD_LOG.parent.mkdir(parents=True, exist_ok=True)
    # A file and not a pipe: a pipe can hang on Windows when the time runs out.
    with open(BUILD_LOG, "wb") as log:
        try:
            done = subprocess.run(  # noqa: S603 - fixed arguments, no shell
                [find_pio(), "run", "-e", PIO_ENV], cwd=FIRMWARE_DIR, env=env, timeout=BUILD_TIMEOUT_S,
                stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT, check=False,
                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
            )
        except subprocess.TimeoutExpired as exc:
            raise UpdateError("la compilación no ha terminado en media hora") from exc
    if done.returncode != 0:
        lines = BUILD_LOG.read_text(encoding="utf-8", errors="replace").splitlines()
        errors = [line.strip() for line in lines if "error" in line.lower()][:3] or lines[-3:]
        raise UpdateError("la compilación ha fallado: " + " | ".join(errors))


@dataclass
class RobotLink:
    """The update endpoints of one robot."""

    name: str
    base_url: str
    colour: tuple[int, int, int] = COLOURS["A"]
    sleep: Callable[[float], None] = time.sleep
    clock: Callable[[], float] = time.monotonic
    say: Callable[[str], None] = field(default=lambda _text: None)

    def status(self) -> dict[str, Any]:
        response = requests.get(f"{self.base_url}/ota/status", timeout=5)
        if response.status_code == 404:
            raise UpdateError(f"{self.name} aún no admite actualizaciones por Wi-Fi: hay que grabarlo una vez por cable")
        response.raise_for_status()
        return response.json()

    def _first_status(self) -> dict[str, Any]:
        for attempt in range(4):
            try:
                return self.status()
            except (requests.RequestException, ValueError):
                if attempt < 3:
                    self.sleep(POLL_S)
        raise UpdateError(f"{self.name} no responde en la red")

    def _begin(self, image: Image, key: str) -> bool:
        """Announce the image. False: it already runs it."""
        deadline = self.clock() + BUSY_WAIT_S
        waiting = False
        while True:
            status = self._first_status()
            if status.get("app_sha256") == image.app_sha256 and not status.get("on_trial"):
                return False
            if not status.get("enabled"):
                raise UpdateError(f"el firmware de {self.name} no lleva clave de actualización: hay que grabarlo por cable")
            if len(image.data) > int(status.get("max_size") or 0):
                raise UpdateError(f"el firmware no cabe en {self.name}")
            nonce = str(status.get("nonce") or "")
            error = "an update is already in progress"
            if nonce:
                try:
                    response = requests.post(
                        f"{self.base_url}/ota/begin", timeout=10,
                        json={"size": len(image.data), "sha256": image.sha256, "nonce": nonce,
                              "auth": sign(key, nonce, image), "led": self.colour},
                    )
                    if response.status_code == 200:
                        return True
                    error = str(response.json().get("error", response.status_code))
                    if error == "wrong key":
                        raise UpdateError(f"la clave de {self.name} es otra: hay que grabarlo una vez por cable")
                    if response.status_code not in {401, 409}:
                        raise UpdateError(f"{self.name} rechaza el firmware: {error}")
                except (requests.RequestException, ValueError) as exc:
                    error = type(exc).__name__
            if self.clock() >= deadline:
                raise UpdateError(f"{self.name} sigue ocupado ({error}); no se ha tocado")
            if not waiting:
                self.say(f"{self.name} está ocupado, espero a que termine")
                waiting = True
            self.sleep(POLL_S)

    def _send(self, image: Image) -> None:
        """Send the image in pieces. After a cut, the robot says where to go on."""
        size = len(image.data)
        offset = cuts = 0
        told = 0
        while True:
            piece = image.data[offset:offset + PIECE_BYTES]
            try:
                response = requests.post(
                    f"{self.base_url}/ota/data", data=piece, timeout=(10, 30),
                    headers={"Content-Type": "application/octet-stream", "X-Stackchan-Ota-Offset": str(offset)},
                )
                reply = response.json()
            except (requests.RequestException, ValueError):
                reply = None
            else:
                if response.status_code == 200:
                    if reply.get("restarting"):
                        return
                    offset = int(reply["received"])
                    if offset * 100 // size >= told + 25:
                        told = offset * 100 // size // 25 * 25
                        self.say(f"{self.name}: {told} %")
                    continue
                if response.status_code != 409:
                    raise SendError(f"{self.name} no ha aceptado el firmware ({reply.get('error')}); sigue con el que tenía")

            cuts += 1
            if cuts > CUTS_MAX:
                raise SendError(f"la Wi-Fi de {self.name} se corta demasiado; sigue con el firmware que tenía")
            self.sleep(2.0)
            try:
                status = self.status()
            except (requests.RequestException, ValueError):
                if reply is None and offset + len(piece) == size:
                    return  # probably restarting with the new firmware: _confirm() decides
                continue
            if status.get("restarting") or status.get("app_sha256") == image.app_sha256:
                return
            if not status.get("receiving"):
                raise SendError(f"el envío a {self.name} se ha cortado ({status.get('last_error')}); sigue con el que tenía")
            offset = int(status["received"])

    def _confirm(self, image: Image) -> None:
        deadline = self.clock() + CONFIRM_WAIT_S
        started = False  # the new firmware has answered at least once
        while self.clock() < deadline:
            self.sleep(POLL_S)
            try:
                status = self.status()
            except (requests.RequestException, ValueError, UpdateError):
                continue
            if status.get("app_sha256") == image.app_sha256:
                started = True
                if not status.get("on_trial"):
                    return
            elif started:
                raise UpdateError(f"el firmware nuevo ha fallado en {self.name}, que ha vuelto solo al anterior")
            elif status.get("receiving") or status.get("last_error"):
                raise SendError(f"el envío a {self.name} no ha terminado; sigue con el que tenía")
        raise UpdateError(f"{self.name} no ha confirmado el firmware nuevo; mira su pantalla")

    def install(self, image: Image, key: str) -> str:
        for attempt in range(1, SEND_TRIES + 1):
            if not self._begin(image, key):
                return f"{self.name} {'actualizado' if attempt > 1 else 'ya tenía este firmware'}"
            self.say(f"Enviando el firmware a {self.name}")
            try:
                self._send(image)
                self.say(f"Esperando a que {self.name} se reinicie y compruebe el firmware nuevo")
                self._confirm(image)
                break
            except SendError as exc:
                if attempt == SEND_TRIES:
                    raise
                self.say(f"{exc}. Lo intento otra vez")
        return f"{self.name} actualizado"


def robot_urls() -> dict[str, str]:
    config = load_config()
    urls = {"A": f"http://{config.stackchan_ip}:{config.stackchan_port}"}
    ip_b = os.environ.get("STACKCHAN_IP_B", "").strip()
    if ip_b:
        urls["B"] = f"http://{ip_b}:{os.environ.get('STACKCHAN_PORT_B', config.stackchan_port)}"
    return urls


def parse_robots(value: str) -> list[str]:
    text = value.strip().lower()
    if text in {"", "both", "ambos", "los dos", "ab"}:
        return ["A", "B"]
    if text in {"claudio", "claude"}:  # its names until 25-dic
        return ["A"]
    if text == "claudia":
        return ["B"]
    for key, name in NAMES.items():
        if text in {key.lower(), name.lower()}:
            return [key]
    raise UpdateError("robots debe ser ambos, A (David) o B (Leti)")


class Progress:
    """What the last or current run is doing, shared through a file in %TEMP%."""

    def __init__(self, path: Path = STATE_FILE, echo: bool = True):
        self.path = path
        self.echo = echo
        self.lock = threading.Lock()
        self.data: dict[str, Any] = {"running": True, "ok": None, "started": time.time(), "lines": []}
        self._stop = threading.Event()

    def _save(self) -> None:
        self.data["beat"] = time.time()
        tmp = self.path.with_name(f"{self.path.name}.{os.getpid()}.tmp")
        try:
            tmp.write_text(json.dumps(self.data, ensure_ascii=False), encoding="utf-8")
            os.replace(tmp, self.path)
        except OSError:
            pass  # someone is reading it: the next beat writes it

    def say(self, text: str) -> None:
        with self.lock:
            self.data["lines"].append(f"{time.strftime('%H:%M:%S')} {text}")
            self._save()
        if self.echo:
            print(text, flush=True)

    def _beat(self) -> None:
        while not self._stop.wait(5.0):
            with self.lock:
                self._save()

    def __enter__(self) -> "Progress":
        with self.lock:
            self._save()
        threading.Thread(target=self._beat, name="firmware-beat", daemon=True).start()
        return self

    def finish(self, ok: bool) -> None:
        self._stop.set()
        with self.lock:
            self.data.update(running=False, ok=ok)
            for _ in range(5):
                self._save()
                if read_state(self.path).get("running") is False:
                    break
                time.sleep(0.2)

    def __exit__(self, *exc: object) -> None:
        if self.data["running"]:
            self.finish(False)


def read_state(path: Path = STATE_FILE) -> dict[str, Any]:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def is_running(state: dict[str, Any]) -> bool:
    return bool(state.get("running")) and time.time() - float(state.get("beat") or 0) < STALE_S


def describe(state: dict[str, Any]) -> str:
    if not state:
        return "Aún no se ha hecho ninguna actualización por Wi-Fi desde este PC"
    if is_running(state):
        head = "⏳ Actualización en marcha"
    elif state.get("running"):
        head = "❌ La última actualización se interrumpió"
    else:
        head = "✅ Última actualización terminada" if state.get("ok") else "❌ La última actualización falló"
    return "\n".join([head, *map(str, state.get("lines", []))])


def run(robots: list[str], do_build: bool, progress: Progress) -> bool:
    try:
        urls = robot_urls()
        missing = [NAMES[r] for r in robots if r not in urls]
        if missing:
            raise UpdateError(f"falta la IP de {missing[0]} en el archivo .env")
        if do_build:
            progress.say("Compilando el firmware")
            began = time.monotonic()
            build()
            progress.say(f"Compilado en {time.monotonic() - began:.0f} s")
        image = load_image(BIN_FILE)
        key = load_key(KEY_FILE)
        for robot in robots:
            with tool_in_use():  # the autopilot leaves the robots alone meanwhile
                progress.say(RobotLink(NAMES[robot], urls[robot], COLOURS[robot], say=progress.say).install(image, key))
        return True
    except UpdateError as exc:
        progress.say(f"Error: {exc}")
    except Exception as exc:  # the state file must always get an end
        progress.say(f"Error inesperado: {type(exc).__name__}: {exc}")
    return False


def start_in_background(robots: list[str]) -> bool:
    """Launch the update apart. False: it did not get to start."""
    launched = time.time()
    subprocess.Popen(  # noqa: S603 - fixed arguments, no shell
        [sys.executable, "-m", "mcp_server.firmware_update", "--robots", "".join(robots)],
        cwd=ROOT, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
    )
    while time.time() - launched < START_WAIT_S:
        if float(read_state().get("started") or 0) >= launched:
            return True
        time.sleep(0.3)
    return False


def register_firmware_tools(mcp: Any) -> None:
    @mcp.tool()
    def stackchan_firmware_update(action: str = "status", robots: str = "ambos") -> str:
        """Compila el firmware en el PC y lo instala por Wi-Fi en los robots, sin cable.

        action: "status" (cómo va la actualización en marcha o cómo acabó la última) o
            "install" (compila lo que hay en la carpeta firmware y lo instala). "install" vuelve
            enseguida y sigue en segundo plano: consulta "status" cada minuto hasta que termine.
        robots: "ambos", "A" (David) o "B" (Leti). Van de uno en uno; si el primero falla, el
            segundo no se toca.

        Usa "install" solo si la persona lo ha pedido y el código ya ha pasado el revisor. Cada
        robot tarda unos tres minutos y al reiniciarse deja de responder un rato. Si el firmware nuevo no arranca bien, el
        robot vuelve solo al anterior.
        """
        act = action.strip().lower()
        state = read_state()
        if act == "status":
            return describe(state)
        if act != "install":
            return "❌ action debe ser status o install"
        if is_running(state):
            return describe(state)
        try:
            targets = parse_robots(robots)
        except UpdateError as exc:
            return f"❌ {exc}"
        note_activity()
        if not start_in_background(targets):
            return "❌ La actualización no ha llegado a empezar: pruébala en PowerShell con uv run python -m mcp_server.firmware_update"
        names = " y ".join(NAMES[r] for r in targets)
        return f"⏳ Compilando e instalando en {names}. Mira cómo va con action=\"status\" en un minuto."


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Compila el firmware y lo instala por Wi-Fi")
    parser.add_argument("--robots", default="ambos", help="ambos, A (David) o B (Leti)")
    parser.add_argument("--no-build", action="store_true", help="envía el último firmware compilado")
    args = parser.parse_args(argv)
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")  # type: ignore[union-attr]
    try:
        robots = parse_robots(args.robots)
    except UpdateError as exc:
        parser.error(str(exc))
    if is_running(read_state()):
        print("Ya hay una actualización en marcha")
        return 1
    with Progress() as progress:
        ok = run(robots, not args.no_build, progress)
        progress.finish(ok)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
