"""Short silent videos on the robots' screens (asked for on 26-dic).

    uv run python -m mcp_server.video clip.mp4                 David, 15 pictures a second
    uv run python -m mcp_server.video clip.mp4 --robots ambos --fps 12 --seconds 10
    uv run python -m mcp_server.video clip.mp4 --bench         measure what the robot can do

ffmpeg turns the clip into 320x240 JPEG pictures that fill the screen without
distorting it (what does not fit is cropped, like the photos). The robot keeps
them all in memory and plays them: firmware/src/video_service.h.
"""

import argparse
import shutil
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from typing import Any

import requests

from .activity import note_activity, tool_in_use
from .firmware_update import NAMES, UpdateError, parse_robots, robot_urls

FPS_MAX = 30
SECONDS_MAX = 60.0
LOOPS_MAX = 20
QUALITIES = (5, 8, 12, 18)  # ffmpeg -q:v, best first; the next one if the clip does not fit
CONVERT_TIMEOUT_S = 180
SEND_TIMEOUT_S = 90
DEFAULT_MAX_BYTES = 3 * 1024 * 1024
BENCH_RUNS = ((15, "sprite"), (15, "direct"), (30, "sprite"), (30, "direct"))


class VideoError(Exception):
    """A failure explained to the person."""


def convert_command(ffmpeg: str, source: Path, fps: int, seconds: float, start: float, quality: int) -> list[str]:
    return [
        ffmpeg, "-nostdin", "-hide_banner", "-loglevel", "error",
        "-ss", f"{start:g}", "-i", str(source), "-t", f"{seconds:g}", "-an", "-sn",
        "-vf", f"fps={fps},scale=320:240:force_original_aspect_ratio=increase,crop=320:240",
        "-pix_fmt", "yuvj420p", "-c:v", "mjpeg", "-q:v", str(quality), "-f", "mjpeg", "pipe:1",
    ]


def convert(source: Path, fps: int, seconds: float, start: float, max_bytes: int) -> bytes:
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        raise VideoError("ffmpeg no está en el PATH del PC")
    if not source.is_file():
        raise VideoError(f"no encuentro el vídeo {source}")
    size = 0
    for quality in QUALITIES:
        try:
            done = subprocess.run(  # noqa: S603 - fixed arguments, no shell
                convert_command(ffmpeg, source, fps, seconds, start, quality),
                stdin=subprocess.DEVNULL, capture_output=True, timeout=CONVERT_TIMEOUT_S, check=False,
                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
            )
        except subprocess.TimeoutExpired as exc:
            raise VideoError("convertir el vídeo tarda demasiado") from exc
        if done.returncode != 0 or not done.stdout:
            detail = done.stderr.decode("utf-8", "replace").strip().splitlines()
            raise VideoError("ffmpeg no puede convertirlo" + (f": {detail[-1]}" if detail else ""))
        size = len(done.stdout)
        if size <= max_bytes:
            return done.stdout
    raise VideoError(
        f"no cabe en el robot ({size / 1e6:.1f} MB de {max_bytes / 1e6:.1f}): usa menos segundos o menos fps"
    )


def video_status(url: str) -> dict[str, Any]:
    response = requests.get(f"{url}/video/status", timeout=5)
    if response.status_code == 404:
        raise VideoError("el firmware de este robot aún no reproduce vídeos")
    response.raise_for_status()
    return response.json()


def send(url: str, clip: bytes, fps: int, loops: int = 1, mode: str = "sprite") -> dict[str, Any]:
    response = requests.post(
        f"{url}/video/play", data=clip, timeout=SEND_TIMEOUT_S,
        headers={
            "Content-Type": "application/octet-stream",
            "X-Stackchan-Video-Fps": str(fps),
            "X-Stackchan-Video-Loops": str(loops),
            "X-Stackchan-Video-Mode": mode,
        },
    )
    try:
        reply = response.json()
    except ValueError:
        reply = {}
    if response.status_code != 200:
        raise VideoError(f"el robot no lo acepta: {reply.get('error', response.status_code)}")
    return reply


def wait_end(url: str, duration_s: float) -> dict[str, Any]:
    limit = time.monotonic() + duration_s + 15
    time.sleep(duration_s)
    while True:
        status = video_status(url)
        if not status.get("playing"):
            return status.get("last", {})
        if time.monotonic() > limit:
            raise VideoError("el vídeo no termina")
        time.sleep(0.5)


def describe(last: dict[str, Any]) -> str:
    if not last:
        return "aún no ha reproducido ningún vídeo"
    text = (
        f"{last.get('fps_shown', 0):.1f} imágenes por segundo de {last['fps_asked']} pedidas "
        f"({last['shown']} mostradas, {last['skipped']} saltadas, {last['failed']} fallidas)"
    )
    if "decode_ms" in last:
        text += (
            f"; por imagen {last['decode_ms']:.0f} ms de decodificar y {last['push_ms']:.0f} ms de pintar, "
            f"la peor {last['worst_ms']:.0f} ms"
        )
    return f"{text}; modo {last['mode']}, final: {last['end']}"


def bench(url: str, source: Path, seconds: float, start: float) -> list[str]:
    """Play the clip at several speeds, one after another; what the robot managed."""
    max_bytes = int(video_status(url).get("max_bytes") or DEFAULT_MAX_BYTES)
    lines = []
    for fps, mode in BENCH_RUNS:
        clip = convert(source, fps, seconds, start, max_bytes)
        began = time.monotonic()
        reply = send(url, clip, fps, mode=mode)
        sent = time.monotonic() - began
        last = wait_end(url, reply["duration_ms"] / 1000)
        lines.append(f"{fps} fps, {len(clip) / 1024:.0f} KB enviados en {sent:.1f} s: {describe(last)}")
    return lines


def play(source: Path, robots: list[str], fps: int, seconds: float, start: float, loops: int) -> list[str]:
    urls = robot_urls()
    missing = [NAMES[r] for r in robots if r not in urls]
    if missing:
        raise VideoError(f"falta la IP de {missing[0]} en el archivo .env")
    room = min(int(video_status(urls[r]).get("max_bytes") or DEFAULT_MAX_BYTES) for r in robots)
    clip = convert(source, fps, seconds, start, room)

    def one(robot: str) -> str:
        try:
            reply = send(urls[robot], clip, fps, loops)
            return f"✅ {NAMES[robot]}: {reply['frames']} imágenes, {reply['duration_ms'] / 1000:.1f} s"
        except (VideoError, requests.RequestException) as exc:
            return f"❌ {NAMES[robot]}: {exc}"

    with ThreadPoolExecutor(max_workers=len(robots)) as pool:
        return list(pool.map(one, robots))


def check_limits(fps: int, seconds: float, start: float, loops: int) -> None:
    if not 1 <= fps <= FPS_MAX:
        raise VideoError(f"fps va de 1 a {FPS_MAX}")
    if not 0 < seconds <= SECONDS_MAX:
        raise VideoError(f"segundos va hasta {SECONDS_MAX:.0f}")
    if start < 0:
        raise VideoError("desde no puede ser negativo")
    if not 1 <= loops <= LOOPS_MAX:
        raise VideoError(f"veces va de 1 a {LOOPS_MAX}")


def register_video_tools(mcp: Any) -> None:
    @mcp.tool()
    def stackchan_video(action: str = "play", archivo: str = "", robots: str = "A", fps: int = 15,
                        segundos: float = 10, desde: float = 0, veces: int = 1) -> str:
        """Reproduce un vídeo corto, sin sonido, a pantalla completa en los robots.

        action: "play", "stop" (lo corta), "status" (cómo fue el último: imágenes por segundo
            reales) o "medir" (lo pone cuatro veces en un robot, a 15 y 30 fps, y da los tiempos).
        archivo: ruta completa del vídeo en el PC (mp4, mkv, gif...).
        robots: "A" (David), "B" (Leti) o "ambos" (empiezan casi a la vez, no sincronizados).
        fps: imágenes por segundo, 1-30; si el robot no llega, salta imágenes y dura lo mismo.
        segundos: cuánto se reproduce, desde el segundo `desde` del vídeo. veces: repeticiones.

        Un toque en la cabeza también lo corta. Unos 10-20 s de vídeo caben en el robot.
        """
        try:
            targets = parse_robots(robots)
            act = action.strip().lower()
            if act in {"stop", "status"}:
                urls = robot_urls()
                lines = []
                for robot in targets:
                    if robot not in urls:
                        lines.append(f"❌ {NAMES[robot]}: falta su IP en el archivo .env")
                    elif act == "stop":
                        requests.post(f"{urls[robot]}/video/stop", timeout=5).raise_for_status()
                        lines.append(f"✅ {NAMES[robot]}: parado")
                    else:
                        lines.append(f"{NAMES[robot]}: {describe(video_status(urls[robot]).get('last', {}))}")
                return "\n".join(lines)
            if act not in {"play", "medir"}:
                return "❌ action debe ser play, stop, status o medir"
            check_limits(fps, segundos, desde, veces)
            source = Path(archivo).expanduser()
            note_activity()
            with tool_in_use():
                if act == "medir":
                    urls = robot_urls()
                    if targets[0] not in urls:
                        return f"❌ falta la IP de {NAMES[targets[0]]} en el archivo .env"
                    return "\n".join(bench(urls[targets[0]], source, segundos, desde))
                return "\n".join(play(source, targets, fps, segundos, desde, veces))
        except (VideoError, UpdateError) as exc:
            return f"❌ {exc}"
        except requests.RequestException as exc:
            return f"❌ el robot no responde: {exc}"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Reproduce un vídeo corto sin sonido en los robots")
    parser.add_argument("source", type=Path)
    parser.add_argument("--robots", default="A", help="A (David), B (Leti) o ambos")
    parser.add_argument("--fps", type=int, default=15)
    parser.add_argument("--seconds", type=float, default=10)
    parser.add_argument("--start", type=float, default=0)
    parser.add_argument("--loops", type=int, default=1)
    parser.add_argument("--bench", action="store_true", help="mide las imágenes por segundo reales")
    args = parser.parse_args(argv)
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")  # type: ignore[union-attr]
    try:
        robots = parse_robots(args.robots)
        check_limits(args.fps, args.seconds, args.start, args.loops)
        with tool_in_use():
            if args.bench:
                urls = robot_urls()
                if robots[0] not in urls:
                    raise VideoError(f"falta la IP de {NAMES[robots[0]]} en el archivo .env")
                lines = bench(urls[robots[0]], args.source, args.seconds, args.start)
            else:
                lines = play(args.source, robots, args.fps, args.seconds, args.start, args.loops)
    except (VideoError, UpdateError, requests.RequestException) as exc:
        print(f"Error: {exc}")
        return 1
    print("\n".join(lines))
    return 0


if __name__ == "__main__":
    sys.exit(main())
