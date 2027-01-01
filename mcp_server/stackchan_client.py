import json
import os
import socket
import struct
import subprocess
import time
from contextlib import suppress
from typing import Any
from urllib.parse import quote, urlsplit

import requests

from .stackchan_config import (
    PCM_CONTENT_TYPE,
    PCM_SAMPLE_RATE,
    PCM_SAMPLE_WIDTH,
    PCM_UDP_FRAME_BYTES,
    PCM_UDP_FRAME_MS,
    StackchanConfig,
)


class PcmPlaybackError(RuntimeError):
    def __init__(self, message: str, *, started: bool = False):
        super().__init__(message)
        self.started = started


# base_url -> (subtitles on, time.monotonic() when checked); see subtitles_on_cached
_SUBTITLES_ON: dict[str, tuple[bool, float]] = {}
# base_url -> subtitle letter size in % (19-dic, set from /status); 100 if unknown
_SUBTITLES_SIZE: dict[str, int] = {}


class CurlResponse:
    """Small requests-compatible response for macOS system-curl transport."""

    def __init__(self, status_code: int, content: bytes):
        self.status_code = status_code
        self.content = content

    @property
    def text(self) -> str:
        return self.content.decode("utf-8", errors="replace")

    def json(self) -> dict:
        return json.loads(self.content)

    def raise_for_status(self) -> None:
        if self.status_code >= 400:
            raise requests.HTTPError(
                f"{self.status_code} Client Error",
                response=self,
            )


def curl_request(
    method: str,
    url: str,
    *,
    timeout: float,
    json_body: dict | None = None,
    data: bytes | None = None,
    headers: dict[str, str] | None = None,
    disable_config: bool = False,
) -> CurlResponse:
    """Call a local-network device through Apple's system curl.

    On recent macOS releases, a launchd-owned Python interpreter can receive
    ``Errno 65`` for LAN sockets even while ``/usr/bin/curl`` is allowed.
    Keeping this transport explicit avoids changing normal requests behavior.
    """

    command = [
        "/usr/bin/curl",
        "--silent",
        "--show-error",
        "--max-time",
        str(timeout),
        "--request",
        method.upper(),
        "--write-out",
        "\n%{http_code}",
    ]
    if disable_config:
        # Must be curl's first option to prevent config-defined redirects/retries.
        command.insert(1, "--disable")
    request_headers = dict(headers or {})
    payload = data
    if json_body is not None:
        payload = json.dumps(json_body, ensure_ascii=False).encode("utf-8")
        request_headers.setdefault("Content-Type", "application/json")
    for key, value in request_headers.items():
        command.extend(["--header", f"{key}: {value}"])
    if payload is not None:
        command.extend(["--data-binary", "@-"])
    command.append(url)

    try:
        completed = subprocess.run(  # noqa: S603 - fixed /usr/bin/curl path, no shell
            command,
            input=payload,
            capture_output=True,
            check=False,
            timeout=max(1.0, timeout + 2.0),
        )
    except subprocess.TimeoutExpired as exc:
        raise requests.Timeout("system curl exceeded its request deadline") from exc
    except OSError as exc:
        raise requests.ConnectionError(f"system curl failed: {exc}") from exc
    if completed.returncode != 0:
        error = completed.stderr.decode("utf-8", errors="replace").strip()
        if completed.returncode == 28:
            raise requests.Timeout(error or "system curl request timed out")
        raise requests.ConnectionError(error or f"system curl exited {completed.returncode}")

    body, separator, status = completed.stdout.rpartition(b"\n")
    if not separator or not status.isdigit():
        raise requests.ConnectionError("system curl returned no HTTP status")
    return CurlResponse(int(status), body)


class StackchanClient:
    def __init__(self, config: StackchanConfig):
        self.config = config
        if config.transport not in {"direct", "relay"}:
            raise ValueError("STACKCHAN_TRANSPORT must be direct or relay")
        if config.transport == "relay":
            relay = urlsplit(config.relay_url)
            if (
                relay.scheme != "http"
                or relay.hostname not in {"127.0.0.1", "localhost", "::1"}
                or relay.username is not None
                or relay.password is not None
                or relay.path not in {"", "/"}
                or relay.query
                or relay.fragment
            ):
                raise ValueError("STACKCHAN_RELAY_URL must be a loopback HTTP origin without credentials")
            if not config.relay_token.strip():
                raise ValueError("STACKCHAN_RELAY_TOKEN is required in relay mode")

    @property
    def base_url(self) -> str:
        if self.config.transport == "relay":
            return f"{self.config.relay_url.rstrip('/')}/device"
        return f"http://{self.config.stackchan_ip}:{self.config.stackchan_port}"

    def relay_status(self, *, timeout: float | None = None) -> dict:
        result = self._relay_request(
            "get",
            f"{self.config.relay_url.rstrip('/')}/relay/status",
            timeout=self.config.http_probe_timeout if timeout is None else timeout,
        ).json()
        if not isinstance(result, dict) or not isinstance(result.get("online"), bool):
            raise ValueError("Relay returned invalid online status; availability unconfirmed")
        return result

    def _relay_request(self, method: str, url: str, *, timeout: float, **kwargs):
        headers = dict(kwargs.pop("headers", None) or {})
        headers["Authorization"] = f"Bearer {self.config.relay_token}"
        # A redirect, proxy, or retry could leak credentials or replay a device action.
        with requests.Session() as session:
            session.trust_env = False
            response = session.request(
                method, url, timeout=timeout, headers=headers, allow_redirects=False, **kwargs
            )
        if 300 <= response.status_code < 400:
            raise requests.HTTPError("Relay redirects are not allowed", response=response)
        response.raise_for_status()
        return response

    def request(
        self,
        method: str,
        url: str,
        *,
        timeout: float,
        json_body: dict | None = None,
        data: bytes | None = None,
        headers: dict[str, str] | None = None,
        allow_redirects: bool = True,
    ):
        if self.config.transport == "relay":
            if not url.startswith(f"{self.base_url}/"):
                raise ValueError("Relay requests must target the configured /device/ path")
            if method.lower() not in {"get", "post"}:
                raise ValueError("Relay protocol currently supports only GET and POST")
            return self._relay_request(
                # Let the relay's 20s command deadline resolve before giving up locally.
                method, url, timeout=max(timeout, 22.0), json=json_body, data=data, headers=headers
            )
        if os.environ.get("STACKCHAN_HTTP_TRANSPORT", "requests").lower() == "curl":
            return curl_request(
                method,
                url,
                timeout=timeout,
                json_body=json_body,
                data=data,
                headers=headers,
                disable_config=not allow_redirects,
            )
        request_method = getattr(requests, method.lower())
        kwargs: dict[str, Any] = {"timeout": timeout}
        if not allow_redirects:
            kwargs["allow_redirects"] = False
        if json_body is not None:
            kwargs["json"] = json_body
        if data is not None:
            kwargs["data"] = data
        if headers is not None:
            kwargs["headers"] = headers
        return request_method(url, **kwargs)

    def play(self, wav_url: str) -> dict:
        if self.config.transport == "relay":
            raise ValueError("Relay playback requires PCM upload, not a device-fetched WAV URL")
        return self.request(
            "post",
            f"{self.base_url}/play",
            json_body={"voice_url": wav_url},
            timeout=self.config.http_play_timeout,
        ).json()

    def wait_for_playback_start(
        self,
        *,
        baseline_started_ms: int | None = None,
        timeout: float | None = None,
        interval: float | None = None,
    ) -> dict:
        timeout = self.config.playback_start_timeout if timeout is None else timeout
        interval = self.config.playback_poll_interval if interval is None else interval
        deadline = time.monotonic() + timeout
        last_status: dict = {}
        last_error: str | None = None
        while time.monotonic() < deadline:
            try:
                last_status = self.playback_status()
                last_error = None
            except requests.RequestException as exc:
                last_error = str(exc)
                time.sleep(interval)
                continue
            if last_status.get("playing"):
                return {"started": True, "status": last_status}
            started_ms = last_status.get("started_ms")
            if baseline_started_ms is not None and started_ms != baseline_started_ms:
                return {"started": True, "status": last_status}
            # 基线读取失败(None)时的兜底：只要观察到非零started_ms就视为已开始。
            # 短句在高延迟链路上可能在两次轮询之间开始并结束，只认playing会漏判。
            if baseline_started_ms is None and started_ms:
                return {"started": True, "status": last_status, "unconfirmed_baseline": True}
            time.sleep(interval)
        result = {"started": False, "status": last_status}
        if last_error:
            result["error"] = last_error
        return result

    def get_audio(self) -> bytes | None:
        try:
            resp = self.request("get", f"{self.base_url}/audio", timeout=self.config.http_audio_timeout)
        except requests.HTTPError as exc:
            if exc.response is not None and exc.response.status_code == 404:
                return None
            raise
        if resp.status_code == 200:
            return resp.content
        return None

    def audio_status(self, *, timeout: float | None = None) -> dict:
        return self.request(
            "get",
            f"{self.base_url}/audio/status",
            timeout=self.config.http_status_timeout if timeout is None else timeout,
        ).json()

    def listen_now(self, *, timeout: float = 3.0) -> bool | None:
        """Start recording at once, as if the head had been touched. False = the
        mic is not ready yet (try again); None = this firmware cannot (before 25-dic)."""
        response = self.request("post", f"{self.base_url}/listen", timeout=timeout)
        if response.status_code == 404:
            return None
        return bool(response.json().get("success"))

    def get_booth_mode(self) -> dict:
        """Read booth status without changing capture or consuming recorded audio."""
        return self._booth_mode_request("get")

    def set_booth_mode(self, enabled: bool) -> dict:
        """Explicitly set durable outing mode once; never toggle or retry a write."""
        if type(enabled) is not bool:
            raise ValueError("enabled must be a JSON boolean")
        return self._booth_mode_request("post", {"enabled": enabled})

    def _booth_mode_request(self, method: str, body: dict | None = None) -> dict:
        response = self.request(
            method,
            f"{self.base_url}/booth",
            json_body=body,
            timeout=(self.config.http_status_timeout if method == "get"
                     else self.config.http_command_timeout),
            allow_redirects=False,
        )
        if not 200 <= response.status_code < 300:
            raise requests.HTTPError(
                f"Outing mode HTTP {response.status_code}; status unconfirmed",
                response=response,
            )
        return response.json()

    def playback_status(self, *, timeout: float | None = None) -> dict:
        return self.request(
            "get",
            f"{self.base_url}/playback/status",
            timeout=self.config.http_status_timeout if timeout is None else timeout,
        ).json()

    def start_audio_session(self) -> dict:
        return self.request(
            "post",
            f"{self.base_url}/audio/session",
            json_body={
                "codec": "pcm_s16le",
                "sample_rate": PCM_SAMPLE_RATE,
                "channels": 1,
                "sample_width": PCM_SAMPLE_WIDTH,
                "frame_ms": PCM_UDP_FRAME_MS,
            },
            timeout=self.config.http_command_timeout,
        ).json()

    def stop_audio_session(self, session_id: str) -> dict:
        return self.request(
            "delete",
            f"{self.base_url}/audio/session/{session_id}",
            timeout=self.config.http_command_timeout,
        ).json()

    def move(
        self,
        x: float,
        y: float,
        speed: int,
        *,
        interrupt_gesture: bool = True,
    ) -> dict:
        body: dict[str, float | int | bool] = {"x": x, "y": y, "speed": speed}
        if not interrupt_gesture:
            body["interrupt_gesture"] = False
        return self.request(
            "post",
            f"{self.base_url}/move",
            json_body=body,
            timeout=self.config.http_command_timeout,
        ).json()

    def gesture(self, gesture: str, limited: bool = False) -> dict:
        """limited=True: "calm head" gesture, skipped (ack false) by the
        firmware if any gesture started less than 20 s ago."""
        suffix = "?limit=1" if limited else ""
        return self.request(
            "post",
            f"{self.base_url}/{gesture}{suffix}",
            timeout=self.config.http_command_timeout,
        ).json()

    def set_sleep(self, sleep: bool) -> dict:
        return self.request(
            "post",
            f"{self.base_url}/sleep",
            json_body={"sleep": bool(sleep)},
            timeout=self.config.http_command_timeout,
        ).json()

    # ---- tanda 2 (17-dic): screen message, subtitles, standby, reminders ----

    def _json(self, method: str, path: str, body: dict | None = None, timeout: float | None = None) -> dict:
        kwargs = {"timeout": timeout or self.config.http_command_timeout}
        if body is not None:
            kwargs["json_body"] = body
        return self.request(method, f"{self.base_url}{path}", **kwargs).json()

    def show_message(self, text: str, title: str = "Aviso", seconds: int = 5, retro: bool = False) -> dict:
        """retro: black screen and green letters, like the boot greeting (firmware
        before 26-dic ignores it and shows the usual blue card)."""
        body: dict = {"text": text, "title": title, "seconds": int(seconds)}
        if retro:
            body["style"] = "retro"
        return self._json("post", "/message", body)

    def subtitles(self, enabled: bool | None = None, size_pct: int | None = None) -> dict:
        if enabled is None and size_pct is None:
            res = self._json("get", "/subtitles", timeout=3.0)
        else:
            body: dict = {}
            if enabled is not None:
                body["enabled"] = bool(enabled)
            if size_pct is not None:
                body["size_pct"] = int(size_pct)
            res = self._json("post", "/subtitles", body)
        if res.get("success"):
            _SUBTITLES_ON[self.base_url] = (bool(res.get("enabled")), time.monotonic())
            if isinstance(res.get("size_pct"), int):
                _SUBTITLES_SIZE[self.base_url] = res["size_pct"]
        return res

    def subtitle_size_cached(self) -> int:
        """Letter size in % last reported by the robot (read with the on/off
        check); 100 for old firmware."""
        return _SUBTITLES_SIZE.get(self.base_url, 100)

    def subtitles_on_cached(self, max_age: float = 120.0) -> bool:
        """Whether this robot shows subtitles, asked at most every max_age s.
        Old firmware or an offline robot counts as off."""
        cached = _SUBTITLES_ON.get(self.base_url)
        if cached and time.monotonic() - cached[1] < max_age:
            return cached[0]
        try:
            return bool(self.subtitles().get("enabled"))
        except Exception:
            _SUBTITLES_ON[self.base_url] = (False, time.monotonic())
            return False

    def subtitle(self, text: str, ms: int, timeout: float = 2.0) -> dict:
        return self._json("post", "/subtitle", {"text": text, "ms": int(ms)}, timeout=timeout)

    def standby(self, level: str | None = None, pace: str | None = None) -> dict:
        body = {k: v for k, v in (("level", level), ("pace", pace)) if v}
        return self._json("post", "/standby", body) if body else self._json("get", "/standby")

    def reminders(self) -> dict:
        return self._json("get", "/reminders")

    def add_reminder(self, text: str, minutes: int | None = None, at: str | None = None) -> dict:
        body: dict = {"text": text}
        if minutes is not None:
            body["minutes"] = int(minutes)
        if at:
            body["at"] = at
        return self._json("post", "/reminders", body)

    def cancel_reminder(self, reminder_id: int = 0) -> dict:
        return self._json("post", "/reminders/cancel", {"id": int(reminder_id)})

    def camera_tune(self, contrast: int | None = None, exposure: int | None = None) -> dict:
        body = {k: int(v) for k, v in (("contrast", contrast), ("exposure", exposure)) if v is not None}
        return self._json("post", "/camera/tune", body) if body else self._json("get", "/camera/tune")

    def stop_alarm(self) -> dict:
        return self._json("post", "/reminders/stop", {})

    def pomodoro(self, action: str = "status", work: int = 25, rest: int = 5, cycles: int = 4) -> dict:
        if action == "start":
            return self._json("post", "/pomodoro", {"work": int(work), "break": int(rest), "cycles": int(cycles)})
        if action == "stop":
            return self._json("post", "/pomodoro", {"stop": True})
        return self._json("get", "/pomodoro")

    def claude_state(self, body: dict) -> dict:
        """Claude works on the PC, or somebody used the robot (firmware 30-dic)."""
        res = self.request("post", f"{self.base_url}/claude", json_body=body, timeout=3.0)
        res.raise_for_status()  # 404: older firmware
        return res.json()

    def phone_info(self, after: int = 0) -> dict:
        """GET /phone (firmware 31-dic): what to say out loud and the last notice, or
        the one that came after number `after`. Empty with older firmware."""
        url = f"{self.base_url}/phone" + (f"?after={int(after)}" if after else "")
        res = self.request("get", url, timeout=3.0)
        if res.status_code in (404, 405):
            return {}
        res.raise_for_status()
        return res.json()

    def phone_notice(self, text: str) -> dict:
        """Two lines on the screen, with their icon and lights. said=1: whoever sends
        it also says it."""
        res = self.request("post", f"{self.base_url}/phone?said=1", data=text.encode("utf-8"),
                           headers={"Content-Type": "text/plain; charset=utf-8"}, timeout=3.0)
        res.raise_for_status()
        return res.json()

    def pet(self, churu: bool = False, wear: str = "") -> dict:
        """The robot as a pet (firmware 30-dic): state, a churu, clothes."""
        body: dict = {**({"churu": True} if churu else {}), **({"wear": wear} if wear else {})}
        res = self.request("post" if body else "get", f"{self.base_url}/pet", json_body=body or None,
                           timeout=self.config.http_command_timeout)
        if res.status_code == 404:
            return {"success": False, "error": "le falta el firmware nuevo"}
        return res.json()  # {"success": false, "error": ...} if it has not earned that yet

    def get_face(self) -> dict:
        """{"face": name, "style": official, owl, cat, otter or squirrel}"""
        return self._json("get", "/face", timeout=3.0)

    def set_face(self, face: str) -> dict:
        return self.request(
            "post",
            f"{self.base_url}/face",
            json_body={"face": face},
            timeout=self.config.http_command_timeout,
        ).json()

    def set_led(self, r: int, g: int, b: int, index: int = -1) -> dict:
        return self.request(
            "post",
            f"{self.base_url}/led",
            json_body={"r": r, "g": g, "b": b, "index": index},
            timeout=self.config.http_command_timeout,
        ).json()

    def set_led_own(self, r: int, g: int, b: int, name: str = "") -> dict:
        """This robot's own colour and name (firmware 24-dic): stored, nothing shown.
        Older firmware takes it as "LEDs off", so set a colour right after."""
        return self.request(
            "post",
            f"{self.base_url}/led",
            json_body={"own": {"r": int(r), "g": int(g), "b": int(b), **({"name": name} if name else {})}},
            timeout=self.config.http_probe_timeout,
        ).json()

    def set_led_effect(self, effect: str, rgb: tuple[int, int, int] | None = None,
                       period_ms: int = 0, duration_ms: int = 0) -> dict:
        """Animated LEDs (firmware 19-dic): breathe, wave, rainbow, random or none.
        rgb None: breathe/wave use the colour already showing. duration_ms 0 =
        until another /led; otherwise it goes back to the previous colour."""
        body: dict = {"effect": effect, "period_ms": int(period_ms), "duration_ms": int(duration_ms)}
        if rgb is not None:
            body.update(r=int(rgb[0]), g=int(rgb[1]), b=int(rgb[2]))
        return self.request(
            "post",
            f"{self.base_url}/led",
            json_body=body,
            timeout=self.config.http_command_timeout,
        ).json()

    def morse(self, text: str, code: str, rgb: tuple[int, int, int], dot_ms: int = 120) -> dict:
        """The LEDs key `code` in this colour, and the text goes on the screen unless that
        is off in /status (firmware 1-ene). An empty code stops it. "ms": how long it takes."""
        res = self.request(
            "post",
            f"{self.base_url}/morse",
            json_body={"text": text, "code": code, "dot_ms": int(dot_ms),
                       "r": int(rgb[0]), "g": int(rgb[1]), "b": int(rgb[2])},
            timeout=self.config.http_command_timeout,
        )
        if res.status_code == 404:
            return {"success": False, "error": "su firmware todavía no tiene el morse"}
        return res.json()

    def unit_events(self, since: int = 0) -> dict:
        return self.request(
            "get",
            f"{self.base_url}/units/events?since={int(since)}",
            timeout=self.config.http_status_timeout,
        ).json()

    def sd_list(self, directory: str = "/"):
        """GET /sd/list (firmware with SD support); returns the raw response."""
        return self.request(
            "get",
            f"{self.base_url}/sd/list?dir={quote(directory, safe='/')}",
            timeout=self.config.http_status_timeout,
        )

    def sd_show(self):
        """POST /sd/show (firmware with SD support); returns the raw response."""
        return self.request(
            "post",
            f"{self.base_url}/sd/show",
            json_body={},
            timeout=self.config.http_command_timeout,
        )

    def sd_play(self, path: str = ""):
        """POST /sd/play {"path"}: .mp3/.wav file or folder ending in "/"; raw response."""
        return self.request(
            "post",
            f"{self.base_url}/sd/play",
            json_body={"path": path} if path else {},
            # A 2 MB WAV is read from SD and resampled before the answer.
            timeout=max(self.config.http_command_timeout, 15.0),
        )

    def sd_stop(self):
        """POST /sd/stop; returns the raw response."""
        return self.request(
            "post",
            f"{self.base_url}/sd/stop",
            json_body={},
            timeout=self.config.http_command_timeout,
        )

    def sd_next(self):
        """POST /sd/next; returns the raw response."""
        return self.request(
            "post",
            f"{self.base_url}/sd/next",
            json_body={},
            timeout=self.config.http_command_timeout,
        )

    def sd_volume(self, volume: int | None = None, step: int | None = None):
        """POST /sd/volume with {"volume": 0-255} or {"step": 1|-1}; raw response."""
        body = {"volume": int(volume)} if volume is not None else {"step": int(step or 0)}
        return self.request(
            "post",
            f"{self.base_url}/sd/volume",
            json_body=body,
            timeout=self.config.http_command_timeout,
        )

    def read_env(self) -> dict:
        return self.request(
            "get",
            f"{self.base_url}/env",
            timeout=self.config.http_status_timeout,
        ).json()

    def servo_status(self) -> dict:
        return self.request(
            "get",
            f"{self.base_url}/servo/status",
            timeout=self.config.http_status_timeout,
        ).json()

    def start_camera_session(self, idle_timeout_ms: int = 5000) -> dict:
        return self.request(
            "post",
            f"{self.base_url}/camera/session",
            json_body={"idle_timeout_ms": idle_timeout_ms},
            timeout=self.config.http_snapshot_timeout,
        ).json()

    def stop_camera_session(self) -> dict:
        return self.request(
            "delete",
            f"{self.base_url}/camera/session",
            timeout=self.config.http_snapshot_timeout,
        ).json()

    def camera_status(self) -> dict:
        return self.request(
            "get",
            f"{self.base_url}/camera/status",
            timeout=self.config.http_status_timeout,
        ).json()

    def snapshot_once(
        self,
        *,
        preview: bool = True,
        camera_session: bool = False,
        fit_light: bool = False,
        timeout: float | None = None,
    ) -> tuple[bytes | None, int]:
        """fit_light: the robot first watches the light for up to 4 s and adjusts
        the exposure for this photo (firmware 31-dic; older ones ignore it)."""
        query = f"preview={1 if preview else 0}"
        if fit_light:
            query += "&light=1"
        if camera_session:
            query += "&session=1"
        resp = self.request(
            "get",
            f"{self.base_url}/snapshot?{query}",
            timeout=self.config.http_snapshot_timeout if timeout is None else timeout,
        )
        if resp.status_code == 200:
            return resp.content, len(resp.content)
        return None, 0

    def snapshot(self, fit_light: bool = False) -> tuple[bytes | None, int]:
        if fit_light:  # it already discards the first frames
            return self.snapshot_once(preview=True, fit_light=True,
                                      timeout=self.config.http_snapshot_timeout + 5.0)
        with suppress(Exception):
            self.snapshot_once(
                preview=False,
                timeout=self.config.http_snapshot_warmup_timeout,
            )
        return self.snapshot_once(preview=True)


def post_pcm_stream(client: StackchanClient, pcm_chunks, audio_dir, audio_processing) -> dict:
    import struct
    import uuid

    started_at = time.perf_counter()
    buffer = bytearray()
    total_size = 0
    last_result = None
    session_id = uuid.uuid4().hex
    segment_index = 0
    started = False
    first_chunk_ms = None
    first_segment_ms = None
    pending_segment = None
    pending_sample_bytes = b""
    limited_samples = 0
    declicked_samples = 0
    last_segment_tail_sample = None
    saved_pcm_path = audio_dir / f"diag_{session_id}.pcm" if client.config.save_pcm else None
    saved_pcm_file = saved_pcm_path.open("wb") if saved_pcm_path is not None else None
    relay = client.config.transport == "relay"
    segment_bytes = min(client.config.pcm_segment_bytes, 48 * 1024) if relay else client.config.pcm_segment_bytes

    def post_segment(segment: bytes, *, final: bool) -> dict:
        nonlocal declicked_samples, first_segment_ms, last_segment_tail_sample, segment_index, started
        if not segment or len(segment) % PCM_SAMPLE_WIDTH != 0:
            raise ValueError(f"invalid PCM payload size: {len(segment)}")
        segment, declicked = audio_processing.declick_pcm_segment(
            segment,
            last_segment_tail_sample,
            client.config.pcm_declick_samples,
        )
        declicked_samples += declicked
        last_segment_tail_sample = struct.unpack_from("<h", segment, len(segment) - PCM_SAMPLE_WIDTH)[0]
        url = (
            f"{client.base_url}/play/pcm?session={session_id}&seq={segment_index}"
            f"&final={1 if final else 0}&mode=staged"
        )
        try:
            resp = client.request(
                "post",
                url,
                data=segment,
                headers={
                    "Content-Type": PCM_CONTENT_TYPE,
                    "X-Stackchan-Pcm-Session": session_id,
                    "X-Stackchan-Pcm-Seq": str(segment_index),
                    "X-Stackchan-Pcm-Final": "1" if final else "0",
                    "X-Stackchan-Pcm-Mode": "staged",
                },
                timeout=client.config.pcm_segment_post_timeout,
            )
            resp.raise_for_status()
            result = resp.json()
        except requests.HTTPError as exc:
            body = getattr(exc.response, "text", "") if exc.response is not None else ""
            raise PcmPlaybackError(
                f"PCM segment HTTP failed: {exc} body={body[:200]}",
                started=started,
            ) from exc
        except ValueError as exc:
            raise PcmPlaybackError(f"PCM segment returned invalid JSON: {exc}", started=started) from exc
        except requests.RequestException as exc:
            raise PcmPlaybackError(f"PCM segment request failed: {exc}", started=started) from exc

        if not result.get("success"):
            raise PcmPlaybackError(f"PCM segment play failed: {result}", started=started)
        if not result.get("staged"):
            started = True
        if first_segment_ms is None:
            first_segment_ms = round((time.perf_counter() - started_at) * 1000)
        segment_index += 1
        return result

    try:
        for chunk in pcm_chunks:
            if not chunk:
                continue
            if first_chunk_ms is None:
                first_chunk_ms = round((time.perf_counter() - started_at) * 1000)
            total_size += len(chunk)
            if total_size > client.config.max_pcm_payload_bytes:
                message = (
                    f"PCM payload too large: {total_size} bytes exceeds "
                    f"{client.config.max_pcm_payload_bytes} byte limit"
                )
                if started:
                    raise PcmPlaybackError(message, started=True)
                raise ValueError(message)
            if saved_pcm_file is not None:
                saved_pcm_file.write(chunk)
            if pending_sample_bytes:
                chunk = pending_sample_bytes + chunk
                pending_sample_bytes = b""
            if len(chunk) % PCM_SAMPLE_WIDTH != 0:
                pending_sample_bytes = chunk[-(len(chunk) % PCM_SAMPLE_WIDTH) :]
                chunk = chunk[: -(len(chunk) % PCM_SAMPLE_WIDTH)]
            if not chunk:
                continue
            elapsed = time.perf_counter() - started_at
            if (
                (segment_index == 0 if relay else not started)
                and client.config.pcm_first_segment_timeout > 0
                and elapsed > client.config.pcm_first_segment_timeout
            ):
                raise ValueError(
                    "PCM first segment timeout: "
                    f"{len(buffer) + len(chunk)} bytes buffered in {elapsed:.1f}s"
                )
            conditioned_chunk, limited = audio_processing.condition_pcm_chunk(
                chunk,
                gain=client.config.pcm_gain,
                limit=client.config.pcm_limit,
            )
            limited_samples += limited
            buffer.extend(conditioned_chunk)
            while len(buffer) >= segment_bytes:
                segment_size = segment_bytes - (segment_bytes % PCM_SAMPLE_WIDTH)
                segment_size = audio_processing.choose_pcm_segment_cut(
                    buffer,
                    segment_size,
                    client.config.pcm_zero_cross_window,
                )
                if pending_segment is not None:
                    last_result = post_segment(pending_segment, final=False)
                pending_segment = bytes(buffer[:segment_size])
                del buffer[:segment_size]

        if not buffer and pending_segment is None and last_result is None:
            raise ValueError("invalid PCM payload size: 0")
        if pending_sample_bytes:
            message = f"invalid PCM payload size: trailing {len(pending_sample_bytes)} byte partial sample"
            if started:
                raise PcmPlaybackError(message, started=True)
            raise ValueError(message)
        if len(buffer) % PCM_SAMPLE_WIDTH != 0:
            message = f"invalid PCM payload size: {len(buffer)}"
            if started:
                raise PcmPlaybackError(message, started=True)
            raise ValueError(message)
        if buffer:
            if pending_segment is not None:
                last_result = post_segment(pending_segment, final=False)
            last_result = post_segment(bytes(buffer), final=True)
        elif pending_segment is not None:
            last_result = post_segment(pending_segment, final=True)
    finally:
        if saved_pcm_file is not None:
            saved_pcm_file.close()

    result = last_result or {"success": False, "error": "no pcm"}
    result.setdefault("session", session_id)
    result.setdefault("segments", segment_index)
    result.setdefault("total_bytes", total_size)
    result.setdefault("pcm_gain", client.config.pcm_gain)
    result.setdefault("pcm_limit", client.config.pcm_limit)
    result.setdefault("limited_samples", limited_samples)
    result.setdefault("declick_samples", client.config.pcm_declick_samples)
    result.setdefault("declicked_samples", declicked_samples)
    result.setdefault(
        "timing_ms",
        {
            "pcm_total": round((time.perf_counter() - started_at) * 1000),
            "fish_first_chunk": first_chunk_ms,
            "first_segment_posted": first_segment_ms,
        },
    )
    if saved_pcm_path is not None:
        result.setdefault("saved_pcm", str(saved_pcm_path))
    return result


def post_pcm_tcp_stream(client: StackchanClient, pcm_chunks, audio_dir, audio_processing) -> dict:
    import uuid

    if client.config.transport == "relay":
        raise PcmPlaybackError("Direct TCP PCM is disabled in relay mode", started=False)

    started_at = time.perf_counter()
    session_id = uuid.uuid4().hex
    first_chunk_ms = None
    first_send_ms = None
    total_input_size = 0
    total_sent_size = 0
    limited_samples = 0
    pending_sample_bytes = b""
    saved_pcm_path = audio_dir / f"diag_{session_id}.pcm" if client.config.save_pcm else None
    saved_pcm_file = saved_pcm_path.open("wb") if saved_pcm_path is not None else None
    initial_buffer = bytearray()
    chunks_iter = iter(pcm_chunks)
    accepted = False
    exhausted = False

    def condition_chunk(chunk: bytes) -> bytes:
        nonlocal first_chunk_ms, limited_samples, pending_sample_bytes, total_input_size
        if not chunk:
            return b""
        if first_chunk_ms is None:
            first_chunk_ms = round((time.perf_counter() - started_at) * 1000)
        total_input_size += len(chunk)
        if total_input_size > client.config.max_pcm_payload_bytes:
            raise ValueError(
                f"PCM payload too large: {total_input_size} bytes exceeds "
                f"{client.config.max_pcm_payload_bytes} byte limit"
            )
        if saved_pcm_file is not None:
            saved_pcm_file.write(chunk)
        if pending_sample_bytes:
            chunk = pending_sample_bytes + chunk
            pending_sample_bytes = b""
        if len(chunk) % PCM_SAMPLE_WIDTH != 0:
            pending_sample_bytes = chunk[-(len(chunk) % PCM_SAMPLE_WIDTH) :]
            chunk = chunk[: -(len(chunk) % PCM_SAMPLE_WIDTH)]
        if not chunk:
            return b""
        conditioned_chunk, limited = audio_processing.condition_pcm_chunk(
            chunk,
            gain=client.config.pcm_gain,
            limit=client.config.pcm_limit,
        )
        limited_samples += limited
        return conditioned_chunk

    def next_conditioned_chunk() -> bytes | None:
        nonlocal exhausted
        for chunk in chunks_iter:
            conditioned = condition_chunk(chunk)
            if conditioned:
                return conditioned
        exhausted = True
        return None

    try:
        while len(initial_buffer) < client.config.pcm_stream_initial_buffer_bytes:
            chunk = next_conditioned_chunk()
            if chunk is None:
                break
            initial_buffer.extend(chunk)
            elapsed = time.perf_counter() - started_at
            if client.config.pcm_first_segment_timeout > 0 and elapsed > client.config.pcm_first_segment_timeout:
                raise ValueError(
                    "PCM stream initial buffer timeout: "
                    f"{len(initial_buffer)} bytes buffered in {elapsed:.1f}s"
                )
        if exhausted and pending_sample_bytes:
            raise ValueError(f"invalid PCM payload size: trailing {len(pending_sample_bytes)} byte partial sample")
        if not initial_buffer:
            raise ValueError("invalid PCM payload size: 0")

        address = (client.config.stackchan_ip, client.config.pcm_stream_port)
        header = (
            f"STACKCHAN_PCM_STREAM/1 session={session_id} rate={PCM_SAMPLE_RATE} "
            "channels=1 width=2\n"
        ).encode("ascii")
        try:
            with socket.create_connection(address, timeout=client.config.pcm_stream_connect_timeout) as sock:
                sock.settimeout(client.config.pcm_stream_io_timeout)
                sock.sendall(header)
                response = bytearray()
                while not response.endswith(b"\n") and len(response) < 80:
                    chunk = sock.recv(1)
                    if not chunk:
                        break
                    response.extend(chunk)
                if response != b"OK\n":
                    message = response.decode("ascii", errors="replace").strip() or "no response"
                    raise PcmPlaybackError(f"PCM TCP stream rejected: {message}", started=False)
                accepted = True

                sock.sendall(initial_buffer)
                total_sent_size += len(initial_buffer)
                first_send_ms = round((time.perf_counter() - started_at) * 1000)

                while True:
                    chunk = next_conditioned_chunk()
                    if chunk is None:
                        break
                    sock.sendall(chunk)
                    total_sent_size += len(chunk)
                if pending_sample_bytes:
                    raise PcmPlaybackError(
                        f"invalid PCM payload size: trailing {len(pending_sample_bytes)} byte partial sample",
                        started=True,
                    )
        except PcmPlaybackError:
            raise
        except OSError as exc:
            raise PcmPlaybackError(f"PCM TCP stream failed: {exc}", started=accepted) from exc
    finally:
        if saved_pcm_file is not None:
            saved_pcm_file.close()

    result = {
        "success": True,
        "session": session_id,
        "transport": "tcp",
        "total_bytes": total_input_size,
        "sent_bytes": total_sent_size,
        "pcm_gain": client.config.pcm_gain,
        "pcm_limit": client.config.pcm_limit,
        "limited_samples": limited_samples,
        "timing_ms": {
            "pcm_total": round((time.perf_counter() - started_at) * 1000),
            "fish_first_chunk": first_chunk_ms,
            "first_stream_send": first_send_ms,
        },
    }
    if saved_pcm_path is not None:
        result["saved_pcm"] = str(saved_pcm_path)
    return result


def status_int(status: dict, *keys: str) -> int:
    for key in keys:
        value = status.get(key)
        if value is None:
            continue
        try:
            return int(value)
        except (TypeError, ValueError):
            return 0
    return 0


def wait_for_udp_completion_status(client: StackchanClient, session_id: str) -> dict:
    # Firmware's preroll-failure timer is PCM_UDP_PREROLL_TIMEOUT_MS (5s); the poll window
    # must outlive it or we give up before the device reports a real completion status.
    timeout = max(client.config.playback_start_timeout, 6.0)
    interval = max(client.config.playback_poll_interval, 0.05)
    deadline = time.monotonic() + timeout
    last_status: dict = {}
    while time.monotonic() < deadline:
        try:
            last_status = client.playback_status()
        except requests.RequestException:
            break
        current_session = str(last_status.get("udp_audio_session") or "")
        udp_active = bool(last_status.get("udp_audio_active") or last_status.get("udp_audio_playing"))
        if not udp_active and current_session in {"", session_id}:
            return last_status
        time.sleep(interval)
    return last_status


def _fade_pcm_tail_to_silence(buffer: bytearray, real_len: int, samples: int) -> int:
    """Ramp the last `samples` samples of the real (pre-padding) audio in `buffer` toward
    silence, mirroring the weighting used by audio_processing.declick_pcm_segment but applied
    at the tail instead of the head (that helper only smooths a segment's leading edge)."""
    if samples <= 0 or real_len <= 0:
        return 0
    sample_count = real_len // PCM_SAMPLE_WIDTH
    ramp = min(samples, sample_count)
    if ramp <= 0:
        return 0
    start_sample = sample_count - ramp
    for offset in range(ramp):
        pos = (start_sample + offset) * PCM_SAMPLE_WIDTH
        current = struct.unpack_from("<h", buffer, pos)[0]
        weight = (ramp - offset) / (ramp + 1)
        struct.pack_into("<h", buffer, pos, round(current * weight))
    return ramp


def post_pcm_udp_stream(client: StackchanClient, pcm_chunks, audio_dir, audio_processing) -> dict:
    import uuid

    if client.config.transport == "relay":
        raise PcmPlaybackError("Direct UDP PCM is disabled in relay mode", started=False)

    started_at = time.perf_counter()
    diagnostic_id = uuid.uuid4().hex
    first_chunk_ms = None
    first_send_ms = None
    total_input_size = 0
    total_sent_size = 0
    limited_samples = 0
    declicked_samples = 0
    pending_sample_bytes = b""
    frame_buffer = bytearray()
    seq = 0
    session_id = ""
    accepted = False
    saved_pcm_path = audio_dir / f"diag_{diagnostic_id}.pcm" if client.config.save_pcm else None
    saved_pcm_file = saved_pcm_path.open("wb") if saved_pcm_path is not None else None

    session = client.start_audio_session()
    if not session.get("success"):
        raise PcmPlaybackError(f"PCM UDP session failed: {session}", started=False)
    accepted = True
    session_id = str(session.get("session", ""))
    token = int(session.get("token", 0))
    udp_port = int(session.get("udp_port", 0))
    if not session_id or token == 0 or udp_port <= 0:
        raise PcmPlaybackError(f"PCM UDP session returned invalid metadata: {session}", started=False)

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(client.config.pcm_stream_io_timeout)
    address = (client.config.stackchan_ip, udp_port)
    frame_seconds = (PCM_UDP_FRAME_MS / 1000.0) * client.config.udp_pace_factor
    burst_frames = max(1, int(40 / PCM_UDP_FRAME_MS))
    # Firmware's UDP ring holds 512 frames; never schedule further ahead of wall clock than
    # this, or a post-stall catch-up burst could overwrite slots the device hasn't played yet.
    max_lead_seconds = 256 * frame_seconds
    pacing_started_at: float | None = None
    next_send_at: float | None = None

    def send_frame(frame: bytes, *, end: bool = False) -> None:
        nonlocal first_send_ms, pacing_started_at, next_send_at, seq, total_sent_size
        now = time.perf_counter()
        if not end and pacing_started_at is not None and seq >= burst_frames and next_send_at is not None:
            delay = next_send_at - now
            if delay > 0:
                time.sleep(delay)
                now = time.perf_counter()
        flags = 1 if end else 0
        payload = b"" if end else frame
        header = struct.pack(
            "<4sBBHIIIHH",
            b"SCP1",
            1,
            flags,
            24,
            token,
            seq,
            seq * (PCM_SAMPLE_RATE * PCM_UDP_FRAME_MS // 1000),
            len(payload),
            0,
        )
        packet = header + payload
        sock.sendto(packet, address)
        if not end:
            total_sent_size += len(payload)
            if first_send_ms is None:
                first_send_ms = round((time.perf_counter() - started_at) * 1000)
                pacing_started_at = time.perf_counter()
                next_send_at = pacing_started_at
            seq += 1
            if pacing_started_at is not None and seq >= burst_frames:
                # Cumulative schedule: never rebase to "now". Rebasing after a stall (the old
                # `max(now, ...)` behavior) silently discards the lost time and drains the
                # device's buffer instead of sending a catch-up burst to refill it.
                base = next_send_at if next_send_at is not None else now
                next_send_at = base + frame_seconds
                lead = next_send_at - time.perf_counter()
                if lead > max_lead_seconds:
                    time.sleep(lead - max_lead_seconds)

    def condition_chunk(chunk: bytes) -> bytes:
        nonlocal first_chunk_ms, limited_samples, pending_sample_bytes, total_input_size
        if not chunk:
            return b""
        if first_chunk_ms is None:
            first_chunk_ms = round((time.perf_counter() - started_at) * 1000)
        total_input_size += len(chunk)
        if total_input_size > client.config.max_pcm_payload_bytes:
            raise PcmPlaybackError(
                f"PCM payload too large: {total_input_size} bytes exceeds "
                f"{client.config.max_pcm_payload_bytes} byte limit",
                started=accepted,
            )
        if saved_pcm_file is not None:
            saved_pcm_file.write(chunk)
        if pending_sample_bytes:
            chunk = pending_sample_bytes + chunk
            pending_sample_bytes = b""
        if len(chunk) % PCM_SAMPLE_WIDTH != 0:
            pending_sample_bytes = chunk[-(len(chunk) % PCM_SAMPLE_WIDTH) :]
            chunk = chunk[: -(len(chunk) % PCM_SAMPLE_WIDTH)]
        if not chunk:
            return b""
        conditioned_chunk, limited = audio_processing.condition_pcm_chunk(
            chunk,
            gain=client.config.pcm_gain,
            limit=client.config.pcm_limit,
        )
        limited_samples += limited
        return conditioned_chunk

    try:
        for chunk in pcm_chunks:
            conditioned = condition_chunk(chunk)
            if not conditioned:
                continue
            frame_buffer.extend(conditioned)
            elapsed = time.perf_counter() - started_at
            if first_send_ms is None and client.config.pcm_first_segment_timeout > 0 and elapsed > client.config.pcm_first_segment_timeout:
                raise ValueError(
                    "PCM UDP first frame timeout: "
                    f"{len(frame_buffer)} bytes buffered in {elapsed:.1f}s"
                )
            while len(frame_buffer) >= PCM_UDP_FRAME_BYTES:
                frame = bytes(frame_buffer[:PCM_UDP_FRAME_BYTES])
                del frame_buffer[:PCM_UDP_FRAME_BYTES]
                if seq == 0:
                    frame, faded_in = audio_processing.declick_pcm_segment(
                        frame, 0, client.config.pcm_declick_samples
                    )
                    declicked_samples += faded_in
                send_frame(frame)
        if pending_sample_bytes:
            raise PcmPlaybackError(
                f"invalid PCM payload size: trailing {len(pending_sample_bytes)} byte partial sample",
                started=accepted,
            )
        if frame_buffer:
            real_len = len(frame_buffer)
            frame_buffer.extend(b"\x00" * (PCM_UDP_FRAME_BYTES - real_len))
            if seq == 0:
                padded, faded_in = audio_processing.declick_pcm_segment(
                    bytes(frame_buffer), 0, client.config.pcm_declick_samples
                )
                declicked_samples += faded_in
                frame_buffer[:] = padded
            declicked_samples += _fade_pcm_tail_to_silence(
                frame_buffer, real_len, client.config.pcm_declick_samples
            )
            send_frame(bytes(frame_buffer))
        if seq == 0:
            raise ValueError("invalid PCM payload size: 0")
        for _ in range(3):
            send_frame(b"", end=True)
            time.sleep(0.005)
    except OSError as exc:
        raise PcmPlaybackError(f"PCM UDP stream failed: {exc}", started=accepted) from exc
    finally:
        sock.close()
        if saved_pcm_file is not None:
            saved_pcm_file.close()

    completion_status = wait_for_udp_completion_status(client, session_id)
    frames_received = status_int(completion_status, "udp_last_frames_received", "frames_received")
    frames_lost = status_int(completion_status, "udp_last_frames_lost", "frames_lost")
    underruns = status_int(completion_status, "udp_last_underruns", "underruns")
    end_reason = str(completion_status.get("udp_last_end_reason") or "")

    result = {
        "success": True,
        "session": session_id,
        "transport": "udp",
        "frames": seq,
        "segments": seq,
        "total_bytes": total_input_size,
        "sent_bytes": total_sent_size,
        "pcm_gain": client.config.pcm_gain,
        "pcm_limit": client.config.pcm_limit,
        "limited_samples": limited_samples,
        "declicked_samples": declicked_samples,
        "timing_ms": {
            "pcm_total": round((time.perf_counter() - started_at) * 1000),
            "fish_first_chunk": first_chunk_ms,
            "first_udp_frame": first_send_ms,
        },
        "udp_pace_factor": client.config.udp_pace_factor,
        "udp_frames_received": frames_received,
        "udp_frames_lost": frames_lost,
        "udp_underruns": underruns,
        "udp_end_reason": end_reason,
    }
    if saved_pcm_path is not None:
        result["saved_pcm"] = str(saved_pcm_path)
    # A totally missing status (device unreachable) is distinct from a status that reports
    # zero frames received, so check it first and fail loudly rather than assume success.
    if not completion_status:
        raise PcmPlaybackError(
            "PCM UDP playback could not be verified: no completion status from device "
            f"(sent_frames={seq}, session={session_id})",
            started=True,
        )
    # This dominates whatever else the status reports: a completion status -- even a stale
    # one left over from a previous session -- can never mask the device having received
    # nothing at all for this session.
    if seq > 0 and frames_received == 0:
        raise PcmPlaybackError(
            "PCM UDP playback incomplete: device received no frames "
            f"(sent_frames={seq}, session={session_id})",
            started=True,
        )
    if (
        frames_lost > 0
        or underruns > 0
        or (frames_received > 0 and frames_received < seq)
        or (end_reason and end_reason != "end")
    ):
        raise PcmPlaybackError(
            "PCM UDP playback incomplete: "
            f"sent_frames={seq} received={frames_received} "
            f"lost={frames_lost} underruns={underruns} reason={end_reason or '?'}",
            started=True,
        )
    return result
