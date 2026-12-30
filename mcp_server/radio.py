"""Web radio for the Stack-chans, decoded on the PC.

ffmpeg opens the station (MP3, AAC, HTTPS or HLS), turns it into mono
16-bit PCM at 24 kHz and this module sends it to the robots through the same
UDP audio session the firmware already uses for speech. No firmware change.

- One ffmpeg per station; one sender thread per robot (both can play the
  same station at once).
- The sender keeps its own 10 ms clock and sends silence when the station
  stalls, because the firmware ends a UDP session after 0.5 s without packets.
- Speaking or listening pauses the radio on that robot (radio_yield) and it
  resumes by itself once the robot has been quiet for RESUME_QUIET_S.
"""

from __future__ import annotations

import array
import collections
import json
import logging
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from dataclasses import replace
from typing import Any

import requests

from .activity import note_activity
from .dances import DanceButtons, current_state
from .heard_log import HeardSender
from .stackchan_client import StackchanClient
from .stackchan_config import (
    PCM_SAMPLE_RATE,
    PCM_UDP_FRAME_BYTES,
    PCM_UDP_FRAME_MS,
    StackchanConfig,
)

logger = logging.getLogger(__name__)

# Stations checked with ffmpeg on the PC before adding them (see RADIO.md).
STATIONS: dict[str, tuple[str, str]] = {
    "kiss": ("Kiss FM", "https://kissfm.kissfmradio.cires21.com/kissfm.mp3"),
    "rockfm": ("Rock FM", "https://rockfm-cope-rrcast.flumotion.com/cope/rockfm-low.mp3"),
    "zeno": ("FM Radio (Zeno)", "https://stream.zeno.fm/m3cdcomvtlhuv"),
    "los40": ("LOS40", "https://playerservices.streamtheworld.com/api/livestream-redirect/LOS40.mp3"),
    "los40classic": ("LOS40 Classic", "https://playerservices.streamtheworld.com/api/livestream-redirect/LOS40_CLASSIC.mp3"),
    "radio3": ("Radio 3 (RNE)", "https://rtvelivestream.rtve.es/rtvesec/rne/rne_r3_main.m3u8"),
}
BUILTIN_STATIONS = dict(STATIONS)

# Stations the person adds by hand (from /status or with the tool). Kept outside
# %TEMP% so they survive; keys "u1".."u8".
CUSTOM_FILE = os.path.join(os.path.expanduser("~"), ".stackchan", "radio_emisoras.json")
CUSTOM_MAX = 8
NAME_MAX = 24
URL_MAX = 300
_custom_mtime = -1.0
_custom_lock = threading.Lock()


def _clean_name(name: str) -> str:
    name = "".join(ch for ch in str(name or "") if ch.isprintable() and ch not in '"\\<>').strip()
    return name[:NAME_MAX]


def _valid_url(url: str) -> bool:
    url = str(url or "").strip()
    return (url.lower().startswith(("http://", "https://")) and len(url) <= URL_MAX
            and all(ch.isprintable() and not ch.isspace() and ch not in '"\\<>' for ch in url))


def refresh_custom_stations() -> None:
    """Reload the hand-added stations if the file changed (any process may write it)."""
    global STATIONS, _custom_mtime
    try:
        mtime = os.path.getmtime(CUSTOM_FILE)
    except OSError:
        mtime = 0.0
    if mtime == _custom_mtime:
        return
    custom: dict[str, tuple[str, str]] = {}
    if mtime:
        try:
            with open(CUSTOM_FILE, "r", encoding="utf-8") as f:
                for key, (name, url) in (json.load(f) or {}).items():
                    if str(key).startswith("u") and _valid_url(url):
                        custom[str(key)] = (_clean_name(name) or "Mi emisora", url)
        except Exception:
            return  # try again next time
    _custom_mtime = mtime
    merged = dict(BUILTIN_STATIONS)
    merged.update(custom)
    STATIONS = merged  # rebind: readers iterating the old dict are not disturbed


def _custom_stations() -> dict[str, tuple[str, str]]:
    refresh_custom_stations()
    return {k: v for k, v in STATIONS.items() if k not in BUILTIN_STATIONS}


def _save_custom(custom: dict[str, tuple[str, str]]) -> None:
    os.makedirs(os.path.dirname(CUSTOM_FILE), exist_ok=True)
    tmp = CUSTOM_FILE + f".{os.getpid()}.tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump({k: [n, u] for k, (n, u) in custom.items()}, f, ensure_ascii=False)
    for _ in range(50):
        try:
            os.replace(tmp, CUSTOM_FILE)
            break
        except OSError:
            time.sleep(0.02)
    refresh_custom_stations()


def add_custom_station(name: str, url: str) -> tuple[bool, str]:
    """Probe the stream and, if it plays, add it to the list. Returns (ok, message)."""
    url = str(url or "").strip()
    name = _clean_name(name) or "Mi emisora"
    if not _valid_url(url):
        return False, "la dirección debe empezar por http:// o https:// (máx. 300 caracteres)"
    with _custom_lock:
        custom = _custom_stations()
        for key, (_n, u) in custom.items():
            if u == url:
                custom[key] = (name, url)
                _save_custom(custom)
                return True, f"ya estaba: renombrada a {name}"
        if len(custom) >= CUSTOM_MAX:
            return False, f"ya hay {CUSTOM_MAX} emisoras propias; quita una antes"
    res = probe_station(url)
    if not res.get("ok"):
        return False, f"no suena: {str(res.get('error') or 'sin audio')[:80]}"
    with _custom_lock:
        custom = _custom_stations()
        key = next(f"u{i}" for i in range(1, CUSTOM_MAX + 2) if f"u{i}" not in custom)
        custom[key] = (name, url)
        _save_custom(custom)
    return True, f"añadida {name}"


def remove_custom_station(key: str) -> tuple[bool, str]:
    with _custom_lock:
        custom = _custom_stations()
        if key not in custom:
            return False, "solo se pueden quitar emisoras añadidas a mano"
        name = custom.pop(key)[0]
        _save_custom(custom)
    return True, f"quitada {name}"


ALIASES = {
    "kissfm": "kiss", "kiss fm": "kiss",
    "rock": "rockfm", "rock fm": "rockfm",
    "40": "los40", "los 40": "los40", "los40principales": "los40", "cuarenta": "los40",
    "los40 classic": "los40classic", "los 40 classic": "los40classic", "classic": "los40classic",
    "rne3": "radio3", "radio 3": "radio3", "rne": "radio3", "r3": "radio3",
}

FRAME_S = PCM_UDP_FRAME_MS / 1000.0
FRAME_SAMPLES = PCM_UDP_FRAME_BYTES // 2
SILENCE = b"\x00" * PCM_UDP_FRAME_BYTES
START_BURST_FRAMES = 40          # 0.4 s sent at once so the firmware starts (needs 12)
QUEUE_MAX_FRAMES = 300           # 3 s per robot; older frames are dropped if the PC falls behind
QUEUE_TARGET_FRAMES = 150        # above this the sender drops 1 frame in 50 (clock drift)
STATUS_CHECK_S = 2.0             # how often a sender checks the robot still has our session
RESUME_QUIET_S = float(os.environ.get("STACKCHAN_RADIO_RESUME_S", "8"))
BUSY_RETRY_S = 2.0
RECONNECT_WAIT_S = 1.0           # pause before reopening a session the robot dropped
SEND_ERRORS_LOST = 50            # consecutive UDP send errors that count as a lost session
STATION_STALL_S = 12.0           # no audio from ffmpeg for this long: restart it
PCM_UDP_PORT_DEFAULT = 9091
RESEND_LAGS = (4, 15)            # every frame goes out 3 times: now, 40 ms and 150 ms later (Wi-Fi
                                 # drops packets, sometimes in bursts; the firmware keeps the first copy)
BURST_GAP_S = 0.003              # spacing of the start burst, so the robot's Wi-Fi buffer does not overflow
FFMPEG_RESTART_S = 3.0           # wait before reopening a station that dropped
DEFAULT_VOLUME = int(os.environ.get("STACKCHAN_RADIO_VOLUME", "60"))
_HEADER = struct.Struct("<4sBBHIIIHH")  # same packet header as post_pcm_udp_stream

# Claude Desktop runs two stackchan servers (chat and Code tabs). The radio may
# play from one while the other speaks, so play/stop/volume/pause go through a
# small JSON file in %TEMP% that every sender reads every 100 ms:
#   robots: {A: {gen, pid, ip, station, volume, state, updated}}
#   yield:  {ip: wall time of the last "pause, I am going to speak"}
SHARED_FILE = os.path.join(tempfile.gettempdir(), "stackchan_radio.json")
LOCK_FILE = SHARED_FILE + ".lock"
_shared_lock = threading.Lock()


class _FileLock:
    """Cross-process lock (both stackchan servers) around read-modify-write."""

    def __enter__(self):
        self.f = open(LOCK_FILE, "a+b")
        deadline = time.monotonic() + 2.0
        while True:
            try:
                if sys.platform == "win32":
                    import msvcrt
                    self.f.seek(0)
                    msvcrt.locking(self.f.fileno(), msvcrt.LK_NBLCK, 1)
                else:
                    import fcntl
                    fcntl.flock(self.f.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
                self.locked = True
                return self
            except OSError:
                if time.monotonic() > deadline:
                    self.locked = False  # go on unlocked rather than hang
                    return self
                time.sleep(0.01)

    def __exit__(self, *exc):
        try:
            if self.locked:
                if sys.platform == "win32":
                    import msvcrt
                    self.f.seek(0)
                    msvcrt.locking(self.f.fileno(), msvcrt.LK_UNLCK, 1)
                else:
                    import fcntl
                    fcntl.flock(self.f.fileno(), fcntl.LOCK_UN)
        except OSError:
            pass
        self.f.close()
        return False


def _shared_read() -> dict | None:
    """The shared state, or None when it cannot be read right now (retry later)."""
    for attempt in range(3):
        try:
            with open(SHARED_FILE, "r", encoding="utf-8") as f:
                data = json.load(f)
            return data if isinstance(data, dict) else {}
        except FileNotFoundError:
            return {}
        except Exception:
            time.sleep(0.01)
    return None


def _shared_update(change) -> bool:
    """Read, change (a function on the dict) and write back. False if the write failed."""
    with _shared_lock, _FileLock():
        data = _shared_read()
        if data is None:
            return False
        data.setdefault("robots", {})
        data.setdefault("yield", {})
        change(data)
        tmp = f"{SHARED_FILE}.{os.getpid()}.tmp"
        try:
            with open(tmp, "w", encoding="utf-8") as f:
                json.dump(data, f)
        except OSError:
            return False
        deadline = time.monotonic() + 1.0
        while True:
            try:
                os.replace(tmp, SHARED_FILE)  # Windows refuses while someone has it open
                return True
            except OSError:
                if time.monotonic() > deadline:
                    try:
                        os.remove(tmp)
                    except OSError:
                        pass
                    return False
                time.sleep(0.01)


def _pid_alive(pid: int) -> bool:
    if pid == os.getpid():
        return True
    if sys.platform == "win32":
        import ctypes
        from ctypes import wintypes
        k32 = ctypes.windll.kernel32
        k32.OpenProcess.restype = wintypes.HANDLE
        k32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
        handle = k32.OpenProcess(0x1000, False, pid)  # QUERY_LIMITED_INFORMATION
        if not handle:
            return False
        code = wintypes.DWORD()
        k32.GetExitCodeProcess(wintypes.HANDLE(handle), ctypes.byref(code))
        k32.CloseHandle(wintypes.HANDLE(handle))
        return code.value == 259  # STILL_ACTIVE
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def resolve_station(station: str) -> tuple[str, str, str]:
    """Returns (key, name, url). A station key, an alias or an http(s) URL."""
    refresh_custom_stations()
    raw = (station or "").strip()
    if raw.lower().startswith(("http://", "https://")):
        for key, (name, url) in STATIONS.items():
            if url == raw:
                return key, name, url
        return "url", raw, raw
    for key, (name, url) in STATIONS.items():
        if name.lower() == raw.lower():
            return key, name, url
    key = raw.lower().replace("_", " ").strip()
    key = ALIASES.get(key, key.replace(" ", ""))
    key = ALIASES.get(key, key)
    if key not in STATIONS:
        raise ValueError(f"emisora desconocida: {station!r} (hay: {', '.join(STATIONS)})")
    name, url = STATIONS[key]
    return key, name, url


def ffmpeg_command(url: str, ffmpeg_bin: str) -> list[str]:
    cmd = [ffmpeg_bin, "-nostdin", "-hide_banner", "-loglevel", "error"]
    if not url.lower().split("?")[0].endswith(".m3u8"):
        # Icecast/Shoutcast: reopen the HTTP stream if it drops.
        cmd += ["-reconnect", "1", "-reconnect_streamed", "1", "-reconnect_delay_max", "5"]
    cmd += ["-rw_timeout", "15000000",  # 15 s without data: fail instead of hanging
            "-user_agent", "Mozilla/5.0 (stackchan-radio)", "-i", url,
            "-vn", "-ac", "1", "-ar", str(PCM_SAMPLE_RATE), "-f", "s16le", "pipe:1"]
    return cmd


def _popen_kwargs() -> dict[str, Any]:
    kwargs: dict[str, Any] = {"stdin": subprocess.DEVNULL, "stdout": subprocess.PIPE,
                              "stderr": subprocess.PIPE, "bufsize": 0}
    if sys.platform == "win32":
        kwargs["creationflags"] = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    return kwargs


def probe_station(url: str, seconds: float = 6.0) -> dict[str, Any]:
    """Decode a few seconds of a station and say whether real audio came out."""
    ffmpeg_bin = shutil.which("ffmpeg")
    if not ffmpeg_bin:
        return {"ok": False, "error": "ffmpeg no está en el PATH"}
    started = time.monotonic()
    proc = subprocess.Popen(ffmpeg_command(url, ffmpeg_bin), **_popen_kwargs())
    stderr_tail: collections.deque = collections.deque(maxlen=20)
    threading.Thread(target=_Station._drain_stderr, args=(proc, stderr_tail), daemon=True).start()
    killer = threading.Timer(seconds + 10, proc.kill)  # a read that never returns
    killer.start()
    got = bytearray()
    first_audio_s = None
    try:
        while time.monotonic() - started < seconds + 10 and len(got) < seconds * PCM_SAMPLE_RATE * 2:
            chunk = proc.stdout.read(4800)
            if not chunk:
                break
            if first_audio_s is None:
                first_audio_s = round(time.monotonic() - started, 1)
            got.extend(chunk)
    finally:
        killer.cancel()
        proc.kill()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            pass
    err = " | ".join(stderr_tail)
    samples = array.array("h")
    samples.frombytes(bytes(got[: len(got) - len(got) % 2]))
    peak = max((abs(s) for s in samples), default=0)
    audio_s = round(len(samples) / PCM_SAMPLE_RATE, 1)
    ok = audio_s >= min(3.0, seconds * 0.5) and peak > 300
    result: dict[str, Any] = {"ok": ok, "audio_s": audio_s, "first_audio_s": first_audio_s, "peak": peak}
    if not ok:
        result["error"] = err[-300:] or "sin audio"
    return result


def scale_frame(frame: bytes, volume: int) -> bytes:
    if volume >= 100:
        return frame
    samples = array.array("h")
    samples.frombytes(frame)
    factor = max(0, volume) / 100.0
    for i, s in enumerate(samples):
        samples[i] = int(s * factor)
    return samples.tobytes()


class _Station:
    """One ffmpeg process; its reader thread fans 10 ms frames out to the robots."""

    def __init__(self, key: str, name: str, url: str):
        self.key, self.name, self.url = key, name, url
        self.queues: dict[str, collections.deque] = {}
        self.lock = threading.Lock()
        self.stop_event = threading.Event()
        self.proc: subprocess.Popen | None = None
        self.last_error = ""
        self.restarts = 0
        self.thread = threading.Thread(target=self._run, name=f"radio-{key}", daemon=True)

    def add_listener(self, robot: str) -> collections.deque:
        with self.lock:
            queue = self.queues.get(robot)
            if queue is None:
                queue = collections.deque(maxlen=QUEUE_MAX_FRAMES)
                self.queues[robot] = queue
            return queue

    def remove_listener(self, robot: str, queue: collections.deque) -> bool:
        """Removes this queue (not a newer one of the same robot). True when nobody is left."""
        with self.lock:
            if self.queues.get(robot) is queue:
                del self.queues[robot]
            return not self.queues

    def start(self) -> None:
        self.thread.start()

    def stop(self) -> None:
        self.stop_event.set()
        proc = self.proc
        if proc is not None:
            try:
                proc.kill()
            except OSError:
                pass

    def _run(self) -> None:
        ffmpeg_bin = shutil.which("ffmpeg")
        if not ffmpeg_bin:
            self.last_error = "ffmpeg no está en el PATH"
            return
        while not self.stop_event.is_set():
            try:
                self.proc = subprocess.Popen(ffmpeg_command(self.url, ffmpeg_bin), **_popen_kwargs())
            except OSError as exc:
                self.last_error = str(exc)
                self.stop_event.wait(FFMPEG_RESTART_S)
                continue
            stderr_tail: collections.deque = collections.deque(maxlen=20)
            threading.Thread(target=self._drain_stderr, args=(self.proc, stderr_tail), daemon=True).start()
            self.last_data = time.monotonic()
            threading.Thread(target=self._watchdog, args=(self.proc,), daemon=True).start()
            pending = b""
            while not self.stop_event.is_set():
                chunk = self.proc.stdout.read(PCM_UDP_FRAME_BYTES * 4)
                if not chunk:
                    break
                self.last_data = time.monotonic()
                pending += chunk
                usable = len(pending) - len(pending) % PCM_UDP_FRAME_BYTES
                with self.lock:
                    for pos in range(0, usable, PCM_UDP_FRAME_BYTES):
                        frame = pending[pos:pos + PCM_UDP_FRAME_BYTES]
                        for queue in self.queues.values():
                            queue.append(frame)
                pending = pending[usable:]
            try:
                self.proc.kill()
                self.proc.wait(timeout=5)
            except (OSError, subprocess.TimeoutExpired):
                pass
            if self.stop_event.is_set():
                break
            self.restarts += 1
            self.last_error = " | ".join(stderr_tail)[-300:] or "la emisora cortó"
            logger.warning("Radio %s: ffmpeg ended (%s); reopening", self.name, self.last_error)
            self.stop_event.wait(FFMPEG_RESTART_S)

    def _watchdog(self, proc: subprocess.Popen) -> None:
        """Kill ffmpeg if the station connection stalls without closing."""
        while proc.poll() is None and not self.stop_event.is_set():
            if time.monotonic() - self.last_data > STATION_STALL_S:
                logger.warning("Radio %s: no audio for %.0f s; restarting ffmpeg", self.name, STATION_STALL_S)
                try:
                    proc.kill()
                except OSError:
                    pass
                return
            time.sleep(1.0)

    @staticmethod
    def _drain_stderr(proc: subprocess.Popen, tail: collections.deque) -> None:
        try:
            for line in iter(proc.stderr.readline, b""):
                tail.append(line.decode("utf-8", "replace").strip())
        except (OSError, ValueError):
            pass


class _Sender:
    """Plays one station on one robot through a UDP audio session."""

    def __init__(self, robot: str, client: StackchanClient, station: _Station, volume: int,
                 gen: int, on_exit):
        self.robot = robot
        self.client = client
        self.ip = client.config.stackchan_ip
        self.station = station
        self.queue = station.add_listener(robot)
        self.volume = volume
        self.gen = gen
        self.on_exit = on_exit
        self.stop_event = threading.Event()
        self.paused = threading.Event()      # set while someone else uses the speaker
        self.idle = threading.Event()        # set when no UDP session of ours is open
        self.idle.set()
        self.last_yield = time.time()        # wall time; any process can ask for a pause
        self.state = "arrancando"
        self.session_id = ""
        self.frames_sent = 0
        self.silence_frames = 0
        self.dropped_frames = 0
        self.sessions = 0
        self._shared_mtime = 0.0
        self._last_publish = 0.0
        self.exited = False                  # on_exit already ran (guarded by Radio.lock)
        self.thread = threading.Thread(target=self._run, name=f"radio-send-{robot}", daemon=True)

    def start(self) -> None:
        self.thread.start()

    def stop(self, wait: bool = True) -> None:
        self.stop_event.set()
        self.paused.set()
        if wait and threading.current_thread() is not self.thread:
            self.thread.join(timeout=3)

    def yield_speaker(self) -> None:
        """Close our session now and keep quiet until the robot is idle again."""
        self.last_yield = time.time()
        self.paused.set()
        self.idle.wait(timeout=3.0)

    # -- shared state (other stackchan server processes) ----------------
    def _poll_shared(self) -> None:
        try:
            mtime = os.path.getmtime(SHARED_FILE)
        except OSError:
            mtime = 0.0
        if mtime != self._shared_mtime:
            data = _shared_read()
            if data is None:
                return  # unreadable right now: keep the old mtime and retry next time
            self._shared_mtime = mtime
            entry = (data.get("robots") or {}).get(self.robot)
            if not isinstance(entry, dict):
                return
            if entry.get("gen") != self.gen or entry.get("pid") != os.getpid():
                self.stop_event.set()  # stopped or replaced from somewhere else
                return
            vol = entry.get("volume")
            if isinstance(vol, int) and vol != self.volume:
                self.volume = vol
            asked = (data.get("yield") or {}).get(self.ip)
            if isinstance(asked, (int, float)) and asked > self.last_yield:
                self.last_yield = asked
                self.paused.set()

    def _publish(self) -> None:
        self._last_publish = time.monotonic()
        state = self.state
        sent, silence = self.frames_sent // 100, self.silence_frames // 100

        def change(data):
            entry = data["robots"].get(self.robot)
            if entry and entry.get("gen") == self.gen and entry.get("pid") == os.getpid():
                entry.update(state=state, sent_s=sent, silence_s=silence, restarts=self.station.restarts,
                             error=self.station.last_error if self.station.restarts else "",
                             updated=time.time())
        _shared_update(change)  # leaves _shared_mtime alone: the send loop re-reads it

    # -- thread ---------------------------------------------------------
    def _run(self) -> None:
        try:
            while not self.stop_event.is_set():
                try:
                    self._run_once()
                except Exception:
                    logger.exception("Radio %s: sender error; retrying", self.robot)
                    self.state = "error, reintentando"
                    self.idle.set()
                    self.stop_event.wait(BUSY_RETRY_S)
        finally:
            self.idle.set()
            self.state = "apagada"
            self._publish()  # only writes if the entry is still ours
            self.on_exit(self)

    def _run_once(self) -> None:
        self._poll_shared()
        if time.monotonic() - self._last_publish > 2.0:
            self._publish()
        if self.paused.is_set():
            self.state = "en pausa (habla o escucha)"
            if not self._wait_quiet():
                return
            self.paused.clear()
            if time.time() - self.last_yield < RESUME_QUIET_S:
                self.paused.set()  # a new pause request arrived meanwhile
                return
            self.queue.clear()  # do not play the seconds buffered during the pause
        self.idle.clear()  # from here a yield waits until our session is closed
        try:
            try:
                session = self.client.start_audio_session()
            except (requests.RequestException, ValueError) as exc:
                self.state = f"sin conexión con el robot ({exc.__class__.__name__})"
                self.idle.set()
                self.stop_event.wait(BUSY_RETRY_S)
                return
            if not session.get("success"):
                self.state = f"robot ocupado ({session.get('error', '?')})"
                self.idle.set()
                self.stop_event.wait(BUSY_RETRY_S)
                return
            self.sessions += 1
            lost = self._stream(session)
        finally:
            self.idle.set()
        if lost and not self.stop_event.is_set():
            # The robot closed the session by itself: do not reopen in a tight loop.
            self.state = "reconectando"
            self.stop_event.wait(RECONNECT_WAIT_S)

    def _wait_quiet(self) -> bool:
        """True once the robot has been idle for RESUME_QUIET_S since the last pause request."""
        quiet_since = None
        while not self.stop_event.is_set():
            self._poll_shared()
            if time.monotonic() - self._last_publish > 2.0:
                self._publish()
            if time.time() - self.last_yield < RESUME_QUIET_S:
                quiet_since = None
                self.stop_event.wait(0.3)
                continue
            try:
                status = self.client.playback_status()
            except (requests.RequestException, ValueError):
                self.stop_event.wait(1.0)
                continue
            mic = str(status.get("mic_state", "")).lower()
            busy = (bool(status.get("playing")) or int(status.get("audio_queue_depth") or 0) > 0
                    or "record" in mic or "captur" in mic or "send" in mic)
            if busy:
                quiet_since = None
            elif quiet_since is None:
                quiet_since = time.monotonic()
            elif time.monotonic() - quiet_since >= 1.0:
                return True
            self.stop_event.wait(0.5)
        return False

    def _stream(self, session: dict) -> bool:
        """Streams until stopped or paused. Returns True if the robot lost the session."""
        session_id = str(session.get("session", ""))
        token = int(session.get("token", 0))
        port = int(session.get("udp_port") or PCM_UDP_PORT_DEFAULT)
        self.session_id = session_id
        address = (self.ip, port)
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        seq = 0
        # Send nothing until the station has a little audio buffered: once the
        # first packet arrives the firmware ends the session after 0.5 s
        # without packets, and before it, after 5 s (preroll timeout). Past
        # 4 s the loop below sends paced silence until the station answers.
        waited = time.monotonic()
        while (len(self.queue) < START_BURST_FRAMES and time.monotonic() - waited < 4.0
               and not self.stop_event.is_set() and not self.paused.is_set()):
            time.sleep(0.02)
        self.state = "sonando"
        next_at = time.perf_counter()
        lost = False
        send_errors = 0
        recent: collections.deque = collections.deque(maxlen=max(RESEND_LAGS))
        # HTTP checks and file writes run in another thread: a slow answer
        # from the robot must never hold the 10 ms send loop (the firmware
        # ends the session after 0.5 s without packets).
        lost_event = threading.Event()
        done_event = threading.Event()
        threading.Thread(target=self._watch, args=(session_id, lost_event, done_event),
                         name=f"radio-watch-{self.robot}", daemon=True).start()
        try:
            while not self.stop_event.is_set() and not self.paused.is_set():
                burst = seq < START_BURST_FRAMES
                if len(self.queue) > QUEUE_TARGET_FRAMES and seq % 50 == 0:
                    self.queue.popleft()  # the station runs a bit faster than the robot
                    self.dropped_frames += 1
                try:
                    frame = self.queue.popleft()
                except IndexError:
                    frame = SILENCE
                    self.silence_frames += 1
                try:
                    payload = scale_frame(frame, self.volume)
                    self._send(sock, address, token, seq, payload)
                    for lag in RESEND_LAGS:
                        if len(recent) >= lag:
                            old_seq, old_payload = recent[-lag]
                            self._send(sock, address, token, old_seq, old_payload)
                    recent.append((seq, payload))
                    send_errors = 0
                except OSError as exc:  # Wi-Fi drop, no buffers...
                    send_errors += 1
                    if send_errors >= SEND_ERRORS_LOST:
                        logger.warning("Radio %s: UDP send keeps failing (%s)", self.robot, exc)
                        lost = True
                        return True
                seq += 1
                self.frames_sent += 1
                if seq % 10 == 0:
                    self._poll_shared()
                if not burst:
                    next_at += FRAME_S
                    delay = next_at - time.perf_counter()
                    if delay > 0:
                        time.sleep(delay)
                    elif delay < -1.0:
                        next_at = time.perf_counter()  # PC stalled for a long time: rebase
                else:
                    time.sleep(BURST_GAP_S)
                    next_at = time.perf_counter()
                if lost_event.is_set():
                    logger.info("Radio %s: robot closed session %s; reopening", self.robot, session_id)
                    lost = True
                    return True
            return False
        finally:
            done_event.set()
            # Never DELETE /audio/session: on firmware b3e8588 the HTTP stop races
            # with the pcmStream task closing the session itself and panics in
            # i2s_write. END packets make that task close it on its own.
            if not lost:
                if seq == 0:
                    # The firmware ignores END until it has a first frame (it
                    # would wait for its 5 s preroll timeout): send one silent
                    # frame first so it closes the session at once.
                    try:
                        self._send(sock, address, token, 0, SILENCE)
                    except OSError:
                        pass
                    seq = 1
                for _ in range(3):
                    try:
                        self._send(sock, address, token, seq, b"", end=True)
                    except OSError:
                        pass
                    time.sleep(0.005)
            sock.close()
            self._wait_session_closed(session_id)
            self.session_id = ""

    def _wait_session_closed(self, session_id: str, limit_s: float = 1.5) -> None:
        """Wait until the robot has closed our session (END or its 0.5 s timeout)."""
        time.sleep(0.1)
        deadline = time.monotonic() + limit_s
        while time.monotonic() < deadline:
            try:
                status = self.client.playback_status()
            except (requests.RequestException, ValueError):
                break
            active = bool(status.get("udp_audio_active") or status.get("udp_audio_playing"))
            if not active or str(status.get("udp_audio_session") or "") != session_id:
                return
            time.sleep(0.1)

    def _watch(self, session_id: str, lost_event: threading.Event, done_event: threading.Event) -> None:
        last_check = time.monotonic()
        while not done_event.wait(1.0):
            if time.monotonic() - self._last_publish > 2.0:
                self._publish()
            if time.monotonic() - last_check > STATUS_CHECK_S:
                last_check = time.monotonic()
                if not done_event.is_set() and not self._session_alive(session_id):
                    lost_event.set()
                    return

    def _session_alive(self, session_id: str) -> bool:
        try:
            status = self.client.playback_status()
        except (requests.RequestException, ValueError):
            return True  # cannot tell; keep sending
        current = str(status.get("udp_audio_session") or "")
        active = bool(status.get("udp_audio_active") or status.get("udp_audio_playing"))
        return active and current == session_id

    @staticmethod
    def _send(sock: socket.socket, address, token: int, seq: int, payload: bytes, *, end: bool = False) -> None:
        header = _HEADER.pack(b"SCP1", 1, 1 if end else 0, 24, token, seq & 0xFFFFFFFF,
                              (seq * FRAME_SAMPLES) & 0xFFFFFFFF, len(payload), 0)
        sock.sendto(header + payload, address)


class Radio:
    def __init__(self, client_a: StackchanClient, config: StackchanConfig):
        self.config = config
        self.clients: dict[str, StackchanClient | None] = {"A": client_a, "B": None}
        ip_b = os.environ.get("STACKCHAN_IP_B", "").strip()
        if ip_b:
            port_b = int(os.environ.get("STACKCHAN_PORT_B", config.stackchan_port))
            self.clients["B"] = StackchanClient(replace(config, stackchan_ip=ip_b, stackchan_port=port_b))
        self.lock = threading.RLock()
        self.senders: dict[str, _Sender] = {}
        self.stations: dict[str, _Station] = {}
        self.messages: dict[str, str] = {}     # last line for the /status card, per robot
        self.state_dirty: set[str] = set()     # robots whose card must be refreshed now

    def robots(self, robot: str) -> list[str]:
        r = (robot or "A").strip().lower()
        if r in {"a", "david", "claudio", "claude"}:
            wanted = ["A"]
        elif r in {"b", "leti", "claudia"}:
            wanted = ["B"]
        elif r in {"ambos", "los dos", "both", "ab", "todos"}:
            wanted = ["A", "B"]
        else:
            raise ValueError("robot debe ser A (David), B (Leti) o ambos")
        if any(self.clients[x] is None for x in wanted):
            raise ValueError("no hay robot B configurado (STACKCHAN_IP_B)")
        return wanted

    def play(self, station: str, robot: str, volume: int, display: str = "") -> str:
        key, name, url = resolve_station(station)
        if key == "url" and _clean_name(display):
            name = _clean_name(display)
        volume = max(5, min(100, int(volume)))
        robots = self.robots(robot)
        if not shutil.which("ffmpeg"):
            raise ValueError("ffmpeg no está en el PATH del PC")
        for r in robots:
            self._stop_local(r)
        with self.lock:
            gens: dict[str, int] = {}

            def change(data):
                for r in robots:
                    old = data["robots"].get(r) or {}
                    gens[r] = int(old.get("gen") or 0) + 1
                    data["robots"][r] = {"gen": gens[r], "pid": os.getpid(), "ip": self.clients[r].config.stackchan_ip,
                                         "station": name, "key": key, "url": url, "volume": volume, "state": "arrancando",
                                         "updated": time.time()}
            if not _shared_update(change):
                raise ValueError("no pude guardar el estado de la radio (archivo ocupado); prueba otra vez")
            st = self.stations.get(url)
            if st is None or st.stop_event.is_set():
                st = _Station(key, name, url)
                self.stations[url] = st
                st.start()
            for r in robots:
                sender = _Sender(r, self.clients[r], st, volume, gens[r], self._sender_exited)
                self.senders[r] = sender
                sender.start()
        return f"📻 {name} en {', '.join(robots)} (volumen {volume})"

    def stop(self, robot: str) -> str:
        robots = self.robots(robot) if robot else ["A", "B"]
        stopped: list[str] = []

        def change(data):
            for r in robots:
                entry = data["robots"].get(r)
                if entry and entry.get("state") != "apagada":
                    if _pid_alive(int(entry.get("pid") or 0)):
                        stopped.append(r)
                    entry.update(gen=int(entry.get("gen") or 0) + 1, state="apagada", updated=time.time())
        saved = _shared_update(change)
        for r in robots:
            if self._stop_local(r) and r not in stopped:
                stopped.append(r)
        if not saved:
            return "❌ No pude guardar la parada (archivo ocupado); prueba otra vez."
        return "⏹️ Radio parada en " + ", ".join(sorted(stopped)) if stopped else "La radio no estaba sonando."

    def _stop_local(self, robot: str) -> bool:
        """Stops this process's sender for the robot. Never call it holding self.lock
        (the sender's exit callback takes it, so the join would wait 3 s)."""
        with self.lock:
            sender = self.senders.pop(robot, None)
        if sender is None:
            return False
        sender.stop()
        self._sender_exited(sender)
        return True

    def _sender_exited(self, sender: _Sender) -> None:
        with self.lock:
            if sender.exited:
                return
            sender.exited = True
            if self.senders.get(sender.robot) is sender:
                del self.senders[sender.robot]
            st = sender.station
            if st.remove_listener(sender.robot, sender.queue):
                st.stop()
                if self.stations.get(st.url) is st:
                    del self.stations[st.url]

    def set_volume(self, robot: str, volume: int) -> str:
        volume = max(5, min(100, int(volume)))
        robots = self.robots(robot)
        changed: list[str] = []

        def change(data):
            for r in robots:
                entry = data["robots"].get(r)
                if entry and entry.get("state") != "apagada" and _pid_alive(int(entry.get("pid") or 0)):
                    entry["volume"] = volume
                    changed.append(r)
        if not _shared_update(change):
            return "❌ No pude guardar el volumen (archivo ocupado); prueba otra vez."
        with self.lock:
            for r in robots:
                if r in self.senders:
                    self.senders[r].volume = volume
        return f"🔊 Volumen de la radio {volume} en {', '.join(changed)}" if changed else "La radio no estaba sonando."

    def yield_for(self, client: Any) -> None:
        """Pause the radio on this client's robot while it speaks or listens."""
        ip = getattr(getattr(client, "config", None), "stackchan_ip", None)
        if not ip:
            return
        data = _shared_read() or {}
        playing_elsewhere = any(
            e.get("ip") == ip and e.get("state") != "apagada" and e.get("pid") != os.getpid()
            and _pid_alive(int(e.get("pid") or 0))
            for e in (data.get("robots") or {}).values()
        )
        with self.lock:
            local = [s for s in self.senders.values() if s.ip == ip]
        if not local and not playing_elsewhere:
            return
        now = time.time()
        _shared_update(lambda d: d["yield"].__setitem__(ip, now))
        for sender in local:
            sender.yield_speaker()
        if playing_elsewhere:
            # The other server's sender sees the request within ~0.1 s; wait
            # until the robot has closed that UDP session (at most 2 s).
            deadline = time.monotonic() + 2.0
            while time.monotonic() < deadline:
                try:
                    st = client.playback_status()
                    if not (st.get("udp_audio_active") or st.get("udp_audio_playing")):
                        break
                except (requests.RequestException, ValueError):
                    break
                time.sleep(0.1)
        time.sleep(0.15)  # let the firmware free the speaker

    # -- buttons on the robot's /status page ------------------------------
    # The firmware keeps the last button pressed (POST /radio/cmd from the
    # page) until the PC takes it with GET /radio/cmd?take=1, and shows what
    # the PC reports with POST /radio/state. Any stackchan server polls; take
    # is atomic, so only one of them runs each press.
    def robot_state(self, robot: str) -> dict[str, Any]:
        refresh_custom_stations()
        entry = ((_shared_read() or {}).get("robots") or {}).get(robot) or {}
        on = entry.get("state") not in (None, "apagada") and _pid_alive(int(entry.get("pid") or 0))
        key = entry.get("key") if entry.get("key") in STATIONS else ("url" if entry.get("key") == "url" else next(iter(STATIONS)))
        return {
            "on": bool(on),
            "key": key,
            "station": entry.get("station") or STATIONS[next(iter(STATIONS))][0],
            "url": entry.get("url") or "",
            "volume": int(entry.get("volume") or DEFAULT_VOLUME),
            "state": entry.get("state") if on else "apagada",
            "stations": [[k, n] for k, (n, _u) in STATIONS.items()],
            "custom": [k for k in STATIONS if k not in BUILTIN_STATIONS],
            "message": self.messages.get(robot, ""),
            # Dance buttons (23-dic): the page enables them when this key is there.
            **({"dance": current_state()} if _DANCES is not None else {}),
        }

    def _say_card(self, robot: str, text: str) -> None:
        """A short line for the Radio card in /status (result of add/remove/errors)."""
        self.messages[robot] = text[:120]
        self.state_dirty.add(robot)

    def _add_in_background(self, robot: str, name: str, url: str, then_play: bool, volume: int) -> None:
        def work():
            self._say_card(robot, f"Probando {_clean_name(name) or url[:40]}…")
            ok, msg = add_custom_station(name, url)
            self._say_card(robot, ("✅ " if ok else "❌ ") + msg)
            if ok and then_play:
                try:
                    self.play(url, robot, volume)
                except ValueError as exc:
                    self._say_card(robot, f"❌ {exc}")
        threading.Thread(target=work, name="radio-add", daemon=True).start()

    def handle_button(self, robot: str, cmd: dict[str, Any]) -> str:
        action = str(cmd.get("action") or "").lower()
        if action == "dance":  # not radio, but it comes in the same queue
            return _DANCES.press(str(cmd.get("station") or "")) if _DANCES is not None else "sin bailes"
        st = self.robot_state(robot)
        keys = list(STATIONS)
        key = st["key"] if st["key"] in STATIONS else keys[0]
        volume = st["volume"]
        url = str(cmd.get("url") or "").strip()
        if action == "play" and url:
            if not _valid_url(url):
                self._say_card(robot, "❌ dirección no válida (http:// o https://)")
                return "url no válida"
            self._say_card(robot, "")
            return self.play(url, robot, volume, display=str(cmd.get("name") or "A mano"))  # without saving
        if action == "add":
            self._add_in_background(robot, str(cmd.get("name") or ""), url, True, volume)
            return "añadiendo"
        if action == "remove":
            ok, msg = remove_custom_station(str(cmd.get("station") or ""))
            self._say_card(robot, ("✅ " if ok else "❌ ") + msg)
            return msg
        if action == "play":
            wanted = str(cmd.get("station") or "")
            if wanted in STATIONS:
                return self.play(wanted, robot, volume)
            if st["key"] == "url" and st["url"]:
                return self.play(st["url"], robot, volume)  # resume the pasted stream
            return self.play(key, robot, volume)
        if action == "stop":
            return self.stop(robot)
        if action in {"next", "prev"}:
            i = keys.index(key) if key in keys else 0
            i = (i + (1 if action == "next" else -1)) % len(keys)
            return self.play(keys[i], robot, volume)
        if action in {"vol_up", "vol_down", "volume"}:
            if action == "volume":  # slider in /status (19-dic)
                try:
                    volume = max(5, min(100, int(cmd.get("volume"))))
                except (TypeError, ValueError):
                    return "volumen no válido"
            else:
                volume = max(5, min(100, volume + (10 if action == "vol_up" else -10)))
            if st["on"]:
                return self.set_volume(robot, volume)

            def change(data):
                entry = data["robots"].setdefault(robot, {"gen": 0, "state": "apagada"})
                entry["volume"] = volume
            _shared_update(change)
            return f"volumen guardado {volume}"
        return f"botón desconocido {action!r}"

    def buttons_loop(self) -> None:
        unsupported_until: dict[str, float] = {}
        last_state: dict[str, float] = {}
        dance_shown: dict[str, str] = {}
        heard = HeardSender()
        while True:
            for robot, client in self.clients.items():
                if client is None or time.monotonic() < unsupported_until.get(robot, 0.0):
                    continue
                base = client.base_url
                try:
                    resp = client.request("get", f"{base}/radio/cmd?take=1", timeout=1.5)
                    if resp.status_code == 404:
                        unsupported_until[robot] = time.monotonic() + 60.0  # firmware without buttons
                        continue
                    cmd = resp.json() if resp.status_code == 200 else {}
                    if cmd.get("action"):
                        note_activity()
                        logger.info("Radio button on %s: %s -> %s", robot, cmd,
                                    self.handle_button(robot, cmd))
                        last_state[robot] = 0.0
                    if robot in self.state_dirty:
                        self.state_dirty.discard(robot)
                        last_state[robot] = 0.0
                    dance = current_state()
                    if dance_shown.get(robot, "") != dance:  # a dance starts or ends: show it now
                        dance_shown[robot] = dance
                        last_state[robot] = 0.0
                    if time.monotonic() - last_state.get(robot, 0.0) > 4.0:
                        last_state[robot] = time.monotonic()
                        client.request("post", f"{base}/radio/state", json_body={k: v for k, v in self.robot_state(robot).items() if k != "url"},
                                       timeout=1.5)
                    heard.run(robot, client)  # what they heard, for /status
                except (requests.RequestException, ValueError):
                    pass
                except Exception:
                    logger.exception("Radio buttons on %s failed", robot)
            time.sleep(1.0)

    def status(self) -> str:
        data = _shared_read() or {}
        lines = []
        for r, e in sorted((data.get("robots") or {}).items()):
            if e.get("state") == "apagada" or not _pid_alive(int(e.get("pid") or 0)):
                continue
            extra = f", la emisora se reabrió {e['restarts']} veces" if e.get("restarts") else ""
            err = f" (último error: {e['error']})" if e.get("error") else ""
            lines.append(f"{r}: {e.get('station')} — {e.get('state')}, volumen {e.get('volume')}, "
                         f"{e.get('sent_s', 0)} s enviados, {e.get('silence_s', 0)} s de silencio{extra}{err}")
        if not lines:
            return "📻 Radio apagada. Emisoras: " + ", ".join(f"{k} ({v[0]})" for k, v in STATIONS.items())
        return "📻 " + "\n".join(lines)


_RADIO: Radio | None = None
_DANCES: DanceButtons | None = None


def set_dance_buttons(buttons: DanceButtons) -> None:
    """Called by the duo tools: the dance buttons in /status share this queue."""
    global _DANCES
    _DANCES = buttons


def radio_yield(client: Any) -> None:
    """Called before speaking or listening; does nothing when no radio plays."""
    if _RADIO is not None:
        try:
            _RADIO.yield_for(client)
        except Exception:  # never break speech because of the radio
            logger.exception("radio_yield failed")


def register_radio_tools(mcp, client: StackchanClient, config: StackchanConfig) -> Radio:
    global _RADIO
    radio = Radio(client, config)
    _RADIO = radio
    threading.Thread(target=radio.buttons_loop, name="radio-buttons", daemon=True).start()

    @mcp.tool()
    def stackchan_radio(action: str = "play", station: str = "", robot: str = "A",
                        volume: int = DEFAULT_VOLUME, name: str = "") -> str:
        """Web radio on the Stack-chans, decoded on the PC and streamed to the robots.

        action: "play" (station required), "stop", "volume", "status", "list",
            "test" (decodes each station for a few seconds to check it works),
            "add" (station = stream URL, name = name shown; it is tested first
            and kept in the list, max 8) or "remove" (station = its key or name).
        station: kiss, rockfm, zeno, los40, los40classic, radio3, a station
            added by hand (key u1..u8 or its name), or any http(s) stream URL
            (MP3, AAC or HLS .m3u8).
        robot: "A" (David), "B" (Leti) or "ambos". "stop" with robot="ambos"
            stops both.
        volume: 5-100 (radio only; speech keeps its own level). Default 60.

        While the radio plays, speaking or listening on that robot pauses it and
        it comes back by itself a few seconds after the robot is quiet. The
        microphone does not hear while the radio plays, so voice orders wait too.
        """
        note_activity()
        logger.info("Stack-chan MCP tool call: tool=stackchan_radio action=%r station=%r robot=%r volume=%r",
                    action, station, robot, volume)
        act = (action or "play").strip().lower()
        try:
            if act in {"play", "on", "poner", "pon"}:
                if not station:
                    return "❌ Falta la emisora. " + radio.status()
                return radio.play(station, robot, volume)
            if act in {"stop", "off", "parar", "quitar"}:
                return radio.stop(robot)
            if act in {"volume", "volumen"}:
                return radio.set_volume(robot, volume)
            if act in {"status", "estado"}:
                return radio.status()
            if act in {"add", "añadir", "anadir", "guardar"}:
                ok, msg = add_custom_station(name, station)
                return ("✅ " if ok else "❌ ") + msg
            if act in {"remove", "borrar", "eliminar"}:
                key = resolve_station(station)[0] if station and not station.startswith("http") else station
                ok, msg = remove_custom_station(key)
                return ("✅ " if ok else "❌ ") + msg
            if act in {"list", "lista"}:
                return "📻 " + "\n".join(f"{k}: {n} — {u}" for k, (n, u) in STATIONS.items())
            if act in {"test", "probar"}:
                keys = [resolve_station(station)[0]] if station and not station.startswith("http") else list(STATIONS)
                urls = [(station, station)] if station.startswith("http") else [(k, STATIONS[k][1]) for k in keys]
                lines = []
                for label, url in urls:
                    res = probe_station(url)
                    mark = "✅" if res["ok"] else "❌"
                    lines.append(f"{mark} {label}: {res.get('audio_s')} s de audio, primer audio a {res.get('first_audio_s')} s"
                                 + ("" if res["ok"] else f" — {res.get('error')}"))
                return "\n".join(lines)
            return "❌ action debe ser play, stop, volume, status, list, test, add o remove"
        except ValueError as exc:
            return f"❌ {exc}"

    return radio
