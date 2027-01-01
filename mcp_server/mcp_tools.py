import json
import logging
import os
import shutil
import threading
import time
from pathlib import Path
from typing import Any

import requests
from pydantic import StrictBool

from . import audio_processing
from .audio_publish import publish_wav
from .activity import note_activity
from .audio_server import AUDIO_DIR, audio_url, start_audio_server
from .face_tracking import signal_face_tracking
from .listening import capture_ready_recording, format_listen_result
from .radio import radio_yield
from .stackchan_client import (
    PcmPlaybackError,
    StackchanClient,
    post_pcm_stream,
    post_pcm_tcp_stream,
    post_pcm_udp_stream,
)
from .stackchan_config import VALID_FACES, StackchanConfig, config_summary, env_float
from .telemetry import emit_event, new_request_id
from .voice_inbox import clear_events, format_events, read_events

logger = logging.getLogger(__name__)


def _booth_mode_report(enabled: bool | None, status: Any, error: str | None = None) -> str:
    fields = ("success", "booth_mode", "persisted", "capture_allowed", "mic_running")
    problems = []
    valid = isinstance(status, dict) and all(type(status.get(key)) is bool for key in fields)
    if error:
        problems.append(error)
    if not valid or status.get("success") is not True:
        problems.append("Device did not return a complete successful boolean outing status")
    else:
        if enabled is not None and status["booth_mode"] is not enabled:
            problems.append("Reported outing mode does not match the requested state")
        if not status["persisted"]:
            problems.append("Persistence across reboot is not confirmed")
        if status["booth_mode"] and (status["capture_allowed"] or status["mic_running"]):
            problems.append("Device microphone capture is not confirmed blocked")
        if not status["booth_mode"] and not status["capture_allowed"]:
            problems.append("Normal microphone capture is not confirmed allowed")
    report = {
        "success": not problems,
        "operation": "query" if enabled is None else "set",
        "requested": enabled,
        "outcome": "confirmed" if not problems else ("partial" if valid else "unknown"),
        "status": status,
    }
    if problems:
        report["error"] = "; ".join(problems)
        report["note"] = (
            "State may have changed or only partially applied. Query to verify; no write was retried."
            if enabled is not None else "Current durable outing state is unconfirmed."
        )
    return json.dumps(report, ensure_ascii=False)


def can_stream_pcm(config: StackchanConfig) -> bool:
    return (
        config.audio_mode != "wav"
        and (
            (config.tts_engine == "fish-audio" and bool(config.fish_audio_key))
            or (config.tts_engine == "elevenlabs" and bool(
                (config.elevenlabs_api_key and config.elevenlabs_voice_id) or config.fish_audio_key
            ))
        )
    )


def timing_ms(start: float) -> int:
    return round((time.perf_counter() - start) * 1000)


def format_timing_ms(timings: dict[str, object]) -> str:
    parts = []
    for key, value in timings.items():
        if value is not None:
            parts.append(f"{key}={value}ms")
    return " timing[" + " ".join(parts) + "]" if parts else ""


def format_speech_confirmation(text: str) -> str:
    preview = text[:60]
    suffix = "…" if len(text) > 60 else ""
    return f"🗣️ Stack-chan is saying: \"{preview}{suffix}\""


SUBTITLE_LINES = 3  # the robot draws up to three (1-ene; the PC only filled two)


def _subtitle_pieces(text: str, per_line: int = 38) -> list[str]:
    """Split a sentence into pieces that fill at most the robot's three subtitle
    lines, wrapped by whole words as it does (firmware/src/text_wrap.h)."""
    pieces: list[str] = []
    cur: list[str] = []
    lines, used = 1, 0
    for word in text.split():
        # Letters outside ASCII may be drawn twice as wide in the robot's font:
        # counting them as two never makes a fourth line, which would be lost.
        width = sum(1 if ch.isascii() else 2 for ch in word)
        if used and used + 1 + width > per_line:
            lines, used = lines + 1, 0
        if cur and lines > SUBTITLE_LINES:
            pieces.append(" ".join(cur))
            cur, lines, used = [], 1, 0
        cur.append(word)
        used += width + (1 if used else 0)
    if cur:
        pieces.append(" ".join(cur))
    return pieces


def _subtitle_line(size_pct: int) -> int:
    """Letters per subtitle line at this letter size (16 px font, 8 px per
    letter at 100 %, 308 px usable; the size is set from /status)."""
    return int(308 / (8 * max(50, size_pct) / 100))


# 24-dic: subtitles came out before the voice (both robots). The robot first
# downloads the whole WAV, stops the mic (200 ms) and starts the speaker, so
# a fixed delay after /play was too short. Now, for WAV speech, the subtitle
# waits until the robot reports that playback started, then this much more
# (the lines start with ~200 ms of silence).
SUBTITLE_LEAD_S = max(0.0, env_float("STACKCHAN_SUBTITLE_LEAD_MS", 100.0) / 1000.0)
SUBTITLE_START_WAIT_S = 10.0   # give up waiting for the start after this
SUBTITLE_POLL_S = 0.1


def _wav_seconds(wav_path: Any) -> float | None:
    """Length of a WAV in seconds (None if it can't be read)."""
    try:
        import wave
        with wave.open(str(wav_path), "rb") as w:
            rate = w.getframerate()
            return w.getnframes() / rate if rate else None
    except Exception:
        return None


def _wait_robot_playback_start(client: Any, baseline_started_ms: Any) -> bool:
    """Poll the robot until a NEW playback has started (started_ms differs
    from the one read before /play; without a baseline, until it plays)."""
    deadline = time.monotonic() + SUBTITLE_START_WAIT_S
    while time.monotonic() < deadline:
        try:
            st = client.playback_status(timeout=1.5)
            started = st.get("started_ms")
            if baseline_started_ms is not None:
                if started and started != baseline_started_ms:
                    return True
            elif st.get("playing"):
                return True
        except Exception:
            pass
        time.sleep(SUBTITLE_POLL_S)
    return False


def _start_subtitles(client: Any, text: str, delay: float = 1.0, *,
                     wait_start: bool = False, baseline_started_ms: Any = None,
                     audio_seconds: float | None = None) -> None:
    """Subtitles (tanda 2): show what the robot says, piece by piece, from a
    background thread so speech never waits for it. Only in direct transport
    and only when the robot has them switched on (cached check).
    wait_start: first wait until the robot starts playing (WAV speech), then
    `delay`. audio_seconds: the voice's length, to pace the pieces with it."""
    if getattr(getattr(client, "config", None), "transport", "direct") != "direct":
        return

    def run() -> None:
        try:
            if not client.subtitles_on_cached():
                return
            if wait_start and not _wait_robot_playback_start(client, baseline_started_ms):
                return  # never started (or already over): no subtitle
            time.sleep(delay)  # roughly when the voice is heard
            size = client.subtitle_size_cached() if hasattr(client, "subtitle_size_cached") else 100
            pieces = _subtitle_pieces(text, _subtitle_line(size))
            chars = max(1, sum(len(p) for p in pieces))
            per_char_ms = 75.0
            if audio_seconds and audio_seconds > 0.3:
                per_char_ms = max(40.0, min(120.0, audio_seconds * 1000.0 / chars))
            for i, piece in enumerate(pieces):
                ms = int(per_char_ms * len(piece))
                if len(pieces) == 1 or i == len(pieces) - 1:
                    ms = max(1500, ms)  # the last piece stays a bit longer
                client.subtitle(piece, ms + 400)
                time.sleep(ms / 1000)
        except Exception:
            pass

    threading.Thread(target=run, name="stackchan-subtitles", daemon=True).start()


def speech_tracking_duration(text: str) -> float:
    # Start looking while TTS is generated, then stay engaged for the estimated
    # spoken duration. Slow remote camera links can set a larger deployment
    # minimum through the same lease-duration setting used by voice triggers.
    configured_minimum = max(
        1.0,
        min(env_float("STACKCHAN_FACE_TRACK_DURATION_SEC", 8.0), 30.0),
    )
    return max(configured_minimum, min(30.0, 3.0 + len(text) / 4.0))


def audit_tool_call(name: str, **attributes: object) -> None:
    note_activity()  # any tool call counts as "someone is using the robots"
    parts = []
    for key, value in attributes.items():
        if value is not None:
            parts.append(f"{key}={value!r}")
    suffix = " " + " ".join(parts) if parts else ""
    logger.info("Stack-chan MCP tool call: tool=%s%s", name, suffix)


def check_audio_dir() -> dict[str, object]:
    return {
        "path": str(AUDIO_DIR),
        "exists": AUDIO_DIR.exists(),
        "is_dir": AUDIO_DIR.is_dir(),
        "writable": os.access(AUDIO_DIR, os.W_OK),
    }


def format_device_request_error(exc: requests.RequestException) -> str:
    if isinstance(exc, requests.Timeout):
        return "Stack-chan request timed out; it may be busy or the link may be slow. Availability unconfirmed."
    if isinstance(exc, requests.ConnectionError):
        return "Stack-chan is unreachable from MCP right now (connection failed). Availability unconfirmed."
    return f"Device request failed: {exc}"


def build_health_report(client: Any, config: StackchanConfig) -> dict[str, object]:
    device: dict[str, object] = {
        "base_url": client.base_url,
        "ok": False,
    }
    if config.transport == "relay":
        try:
            relay = client.relay_status(timeout=config.http_probe_timeout)
            device["relay"] = relay
            device["ok"] = relay.get("online") is True
        except requests.RequestException as exc:
            device["relay_error"] = format_device_request_error(exc)
        except Exception as exc:
            device["relay_error"] = str(exc)
        device["reachability"] = "responding" if device["ok"] else "unconfirmed"
        device["all_checks_ok"] = device["ok"]
    else:
        _probe_direct_device(client, config, device)

    return {
        "ok": bool(device.get("ok")),
        "config": config_summary(config),
        "dependencies": {
            "ffmpeg": bool(shutil.which("ffmpeg")),
            "edge_tts": bool(shutil.which(config.edge_tts_bin)),
            "fish_audio_key": bool(config.fish_audio_key),
        },
        "audio_dir": check_audio_dir(),
        "device": device,
    }


def _probe_direct_device(client: Any, config: StackchanConfig, device: dict[str, object]) -> None:
    try:
        device["audio_status"] = client.audio_status(timeout=config.http_probe_timeout)
        device["ok"] = True
    except requests.RequestException as exc:
        device["audio_status_error"] = format_device_request_error(exc)
    except Exception as exc:
        device["audio_status_error"] = str(exc)
    try:
        device["playback_status"] = client.playback_status(timeout=config.http_probe_timeout)
        device["ok"] = True
    except requests.RequestException as exc:
        device["playback_status_error"] = format_device_request_error(exc)
    except Exception as exc:
        device["playback_status_error"] = str(exc)
    device["reachability"] = "responding" if device["ok"] else "unconfirmed"
    device["all_checks_ok"] = "audio_status" in device and "playback_status" in device


def post_preferred_pcm_stream(
    client: StackchanClient, text: str, lang: str, config: StackchanConfig
) -> dict:
    prepared_pcm = None
    engine = config.tts_engine
    synthesis_started = time.perf_counter()
    if engine == "elevenlabs":
        prepared_pcm, engine = audio_processing.prepare_elevenlabs_pcm(text, lang, config)
    synthesis_ms = timing_ms(synthesis_started)

    def pcm_chunks():
        if prepared_pcm is not None:
            return (prepared_pcm[offset:offset + 4096] for offset in range(0, len(prepared_pcm), 4096))
        return audio_processing.iter_fish_pcm_stream(text, lang, config)

    def report(result: dict) -> dict:
        result["tts_engine"] = engine
        if prepared_pcm is not None:
            result.setdefault("timing_ms", {})["tts_prepare"] = synthesis_ms
        return result

    if config.transport == "relay" or config.pcm_transport == "staged":
        result = post_pcm_stream(client, pcm_chunks(), AUDIO_DIR, audio_processing)
        result.setdefault("transport", "relay" if config.transport == "relay" else "staged")
        return report(result)

    if config.pcm_transport in {"auto", "tcp"}:
        try:
            return report(post_pcm_tcp_stream(client, pcm_chunks(), AUDIO_DIR, audio_processing))
        except PcmPlaybackError as exc:
            if exc.started or config.pcm_transport == "tcp":
                raise
            logger.warning("Falling back from TCP PCM to staged PCM: %s", exc)

    if config.pcm_transport == "udp":
        return report(post_pcm_udp_stream(client, pcm_chunks(), AUDIO_DIR, audio_processing))

    result = post_pcm_stream(client, pcm_chunks(), AUDIO_DIR, audio_processing)
    result.setdefault("transport", "staged")
    return report(result)


def register_tools(mcp, client: Any, config: StackchanConfig, image_cls):
    def _prepare_say_wav(text: str, lang: str) -> Path | None:
        """Generate (TTS) and validate the WAV that _say_on would play, without
        playing it, so callers can prefetch the next line. Returns None when
        speech would not go through the served-WAV path (PCM / relay); the
        caller then just uses _say_on normally."""
        if config.transport != "direct" or can_stream_pcm(config) or config.tts_engine == "elevenlabs":
            return None
        wav_path = audio_processing.generate_tts(text, lang, config)
        audio_processing.validate_playback_wav(wav_path)
        return wav_path

    def _say_on(client, text: str, lang: str, track_face: bool = True,
                wav_path: Path | None = None) -> str:
        """Speak on a given robot client (shared by stackchan_say and the duo tools).
        wav_path: a WAV already made by _prepare_say_wav; skips TTS and plays it."""
        request_id = new_request_id()
        say_started = time.perf_counter()
        audit_tool_call(
            "stackchan_say",
            lang=lang,
            text_len=len(text),
        )
        radio_yield(client)  # web radio on this robot pauses while it speaks
        # Subtitles: started below, once we know how this line is played.
        if config.transport == "direct" and track_face:
            signal_face_tracking(
                "stackchan_say",
                duration=speech_tracking_duration(text),
            )
            start_audio_server(config.audio_serve_port)

        try:
            pcm_fallback_reason = None
            if wav_path is not None:
                pass  # prepared WAV: go straight to WAV playback
            elif can_stream_pcm(config):
                pcm_started = time.perf_counter()
                _start_subtitles(client, text, delay=1.0)  # streamed: plays as it arrives
                try:
                    result = post_preferred_pcm_stream(client, text, lang, config)
                    if result.get("success"):
                        diag = (
                            f" transport={result.get('transport', 'staged')}"
                            f" tts={result.get('tts_engine', config.tts_engine)}"
                            f" session={result.get('session', '?')}"
                            f" segments={result.get('segments', '?')}"
                            f" bytes={result.get('total_bytes', '?')}"
                            f" gain={result.get('pcm_gain', '?')}"
                            f" limited={result.get('limited_samples', '?')}"
                            f" declicked={result.get('declicked_samples', '?')}"
                        )
                        timings = dict(result.get("timing_ms", {}))
                        timings["say_total"] = timing_ms(say_started)
                        emit_event(
                            "stackchan.say.completed",
                            body="PCM speech playback accepted",
                            request_id=request_id,
                            attributes={
                                "stackchan.audio.path": "pcm",
                                "stackchan.audio.mode": config.audio_mode,
                                "stackchan.pcm.transport": result.get("transport", "staged"),
                                "stackchan.tts.engine": result.get("tts_engine", config.tts_engine),
                                "stackchan.tts.requested_engine": config.tts_engine,
                                "stackchan.lang": lang,
                                "stackchan.text.length": len(text),
                                "stackchan.pcm.segments": result.get("segments"),
                                "stackchan.pcm.bytes": result.get("total_bytes"),
                                **{f"stackchan.latency.{key}_ms": value for key, value in timings.items()},
                            },
                        )
                        if result.get("saved_pcm"):
                            diag += f" saved={result['saved_pcm']}"
                        logger.info("PCM speech accepted: lang=%s%s%s", lang, diag, format_timing_ms(timings))
                        confirmation = format_speech_confirmation(text)
                        if config.tts_engine == "elevenlabs" and result.get("tts_engine") == "fish-audio":
                            confirmation += " (Fish fallback)"
                        return confirmation
                    pcm_fallback_reason = f"PCM play returned {result}"
                    if config.audio_mode == "pcm" or config.transport == "relay" or config.tts_engine == "elevenlabs":
                        return f"❌ PCM play failed: {result}"
                    logger.warning("Falling back to WAV TTS: %s", pcm_fallback_reason)
                except PcmPlaybackError as exc:
                    if exc.started:
                        logger.error("PCM playback failed after audio started: %s", exc)
                        return f"❌ PCM playback failed after audio started: {exc}"
                    pcm_fallback_reason = str(exc)
                    if config.audio_mode == "pcm" or config.transport == "relay" or config.tts_engine == "elevenlabs":
                        logger.error("PCM playback failed in forced PCM mode: %s", exc)
                        return f"❌ PCM playback failed: {exc}"
                    logger.warning("Falling back to WAV TTS after PCM failure: %s", exc)
                except Exception as exc:
                    pcm_fallback_reason = str(exc)
                    if config.audio_mode == "pcm" or config.transport == "relay" or config.tts_engine == "elevenlabs":
                        logger.error("PCM playback failed in forced PCM mode: %s", exc)
                        return f"❌ PCM playback failed: {exc}"
                    logger.warning("Falling back to WAV TTS after PCM failure: %s", exc)
                logger.info("PCM attempt failed before playback after %sms; using WAV fallback", timing_ms(pcm_started))
                emit_event(
                    "stackchan.say.fallback.wav",
                    body="PCM failed before playback; using WAV fallback",
                    severity_text="WARN",
                    request_id=request_id,
                    attributes={
                        "stackchan.audio.mode": config.audio_mode,
                        "stackchan.tts.engine": config.tts_engine,
                        "stackchan.error": pcm_fallback_reason,
                        "stackchan.latency.pcm_attempt_ms": timing_ms(pcm_started),
                    },
                )
            elif config.audio_mode == "pcm" and config.transport != "relay":
                return "❌ PCM playback unavailable: configure fish-audio or elevenlabs TTS credentials"

            wav_timing = {}
            tts_details: dict[str, str] = {}
            t0 = time.perf_counter()
            if wav_path is not None:
                pass  # TTS already done by _prepare_say_wav
            elif config.tts_engine == "elevenlabs":
                wav_path = audio_processing.generate_tts(text, lang, config, details=tts_details)
            else:
                wav_path = audio_processing.generate_tts(text, lang, config)
            engine = tts_details.get("engine", config.tts_engine)
            provider_fallback = config.tts_engine == "elevenlabs" and engine == "fish-audio"
            confirmation = format_speech_confirmation(text) + (" (Fish fallback)" if provider_fallback else "")
            wav_timing["tts"] = timing_ms(t0)
            t0 = time.perf_counter()
            audio_processing.validate_playback_wav(wav_path)
            wav_timing["validate"] = timing_ms(t0)
            if config.transport == "relay":
                result = post_pcm_stream(
                    client, audio_processing.iter_wav_pcm(wav_path), AUDIO_DIR, audio_processing
                )
                if result.get("success"):
                    logger.info("Relay WAV speech accepted: tts=%s lang=%s", engine, lang)
                    return confirmation
                return f"PCM play failed: {result}"
            if config.audio_publish_target:
                t0 = time.perf_counter()
                publish_wav(
                    wav_path,
                    config.audio_publish_target,
                    config.audio_publish_timeout,
                    config.audio_publish_attempts,
                )
                wav_timing["publish"] = timing_ms(t0)
            baseline_started_ms = None
            baseline_playing = False
            try:
                t0 = time.perf_counter()
                baseline_status = client.playback_status()
                wav_timing["status"] = timing_ms(t0)
                baseline_started_ms = baseline_status.get("started_ms")
                baseline_playing = bool(baseline_status.get("playing"))
            except Exception as exc:
                logger.warning("Could not read playback status before /play: %s", exc)

            # Idempotent; also takes the port over if another process held it.
            start_audio_server(config.audio_serve_port)
            # Subtitles wait for the robot to really start this line (24-dic).
            _start_subtitles(client, text, delay=SUBTITLE_LEAD_S, wait_start=True,
                             baseline_started_ms=baseline_started_ms,
                             audio_seconds=_wav_seconds(wav_path))
            t0 = time.perf_counter()
            result = client.play(audio_url(config.mac_ip, config.audio_serve_port, wav_path.name))
            wav_timing["play_post"] = timing_ms(t0)

            if result.get("success"):
                if not baseline_playing:
                    t0 = time.perf_counter()
                    start_result = client.wait_for_playback_start(
                        baseline_started_ms=baseline_started_ms
                    )
                    wav_timing["playback_wait"] = timing_ms(t0)
                    if not start_result.get("started"):
                        status = start_result.get("status", {})
                        # 2026/9/2假红教训：队列ack成功后轮询未确认≠没播。
                        # 高延迟链路(exit node/蜂窝)下短句常在轮询间隙播完。降级为⚠️，不再报❌。
                        return (
                            "⚠️ Play queued OK; start not confirmed within poll window "
                            "(likely latency — clip may have already played): "
                            f"kind={status.get('kind', '?')} "
                            f"playing={status.get('playing', '?')} "
                            f"current_bytes={status.get('current_bytes', '?')} "
                            f"started_ms={status.get('started_ms', '?')} "
                            f"deadline_ms={status.get('deadline_ms', '?')}"
                        )
                fallback_note = " (PCM fallback)" if pcm_fallback_reason else ""
                wav_timing["say_total"] = timing_ms(say_started)
                audio_processing.say_timing = dict(wav_timing)
                emit_event(
                    "stackchan.say.completed",
                    body="WAV speech playback accepted",
                    request_id=request_id,
                    attributes={
                        "stackchan.audio.path": "wav",
                        "stackchan.audio.mode": config.audio_mode,
                        "stackchan.tts.engine": engine,
                        "stackchan.tts.requested_engine": config.tts_engine,
                        "stackchan.lang": lang,
                        "stackchan.text.length": len(text),
                        "stackchan.fallback.used": bool(pcm_fallback_reason),
                        **{f"stackchan.latency.{key}_ms": value for key, value in wav_timing.items()},
                    },
                )
                logger.info(
                    "WAV speech accepted: engine=%s lang=%s mode=%s%s%s",
                    engine,
                    lang,
                    config.audio_mode,
                    fallback_note,
                    format_timing_ms(wav_timing),
                )
                return confirmation
            emit_event(
                "stackchan.say.failed",
                body="Playback request failed",
                severity_text="ERROR",
                request_id=request_id,
                attributes={
                    "stackchan.audio.path": "wav",
                    "stackchan.audio.mode": config.audio_mode,
                    "stackchan.error": str(result),
                    "stackchan.latency.say_total_ms": timing_ms(say_started),
                },
            )
            return f"❌ Play failed: {result}"
        except Exception as exc:
            emit_event(
                "stackchan.say.failed",
                body="Speech tool raised an exception",
                severity_text="ERROR",
                request_id=request_id,
                attributes={
                    "stackchan.audio.mode": config.audio_mode,
                    "stackchan.error": str(exc),
                    "stackchan.latency.say_total_ms": timing_ms(say_started),
                },
            )
            return f"❌ Error: {exc}"

    @mcp.tool()
    def stackchan_say(text: str, lang: str = "zh") -> str:
        return _say_on(client, text, lang)

    @mcp.tool()
    def stackchan_listen(lang: str = "zh") -> str:
        audit_tool_call("stackchan_listen", lang=lang)
        radio_yield(client)  # the mic cannot hear while the radio plays
        try:
            result = capture_ready_recording(client, config, lang=lang, audio_dir=AUDIO_DIR)
            return format_listen_result(result)
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool()
    def stackchan_move(x: float = 0, y: float = 0, speed: int = 50) -> str:
        audit_tool_call("stackchan_move", x=x, y=y, speed=speed)
        try:
            x = max(-128, min(128, x))
            y = max(10, min(80, y))  # tilt 10-80 (docs: 5-85, minus 5 margin); matches firmware
            speed = max(0, min(100, speed))
            result = client.move(x, y, speed)
            if result.get("success"):
                return f"🤖 Head moved to x={x:.0f}° y={y:.0f}° (speed {speed}%)"
            return f"❌ Move failed: {result}"
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool()
    def stackchan_nod() -> str:
        audit_tool_call("stackchan_nod")
        try:
            result = client.gesture("nod")
            return "🤖 *nods yes*" if result.get("success") else f"❌ Nod failed: {result}"
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool()
    def stackchan_shake() -> str:
        audit_tool_call("stackchan_shake")
        try:
            result = client.gesture("shake")
            return "🤖 *shakes head no*" if result.get("success") else f"❌ Shake failed: {result}"
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool()
    def stackchan_sleep(sleep: bool = True) -> str:
        """Sleep mode: sleep=True turns the screen and LEDs off and glides the
        head home (no idle moves). sleep=False wakes it with its previous
        brightness, LEDs and face. A touch or any action command also wakes it."""
        audit_tool_call("stackchan_sleep", sleep=sleep)
        try:
            result = client.set_sleep(sleep)
            if not result.get("success"):
                return f"❌ Sleep failed: {result}"
            return "😴 Asleep" if result.get("sleep") else "🌞 Awake"
        except Exception as exc:
            return f"❌ Error: {exc} (firmware without /sleep?)"

    @mcp.tool()
    def stackchan_face(expression: str = "calm") -> str:
        audit_tool_call("stackchan_face", expression=expression)
        if expression not in VALID_FACES:
            return f"❌ Unknown expression. Choose from: {', '.join(VALID_FACES)}"
        try:
            result = client.set_face(expression)
            if result.get("success"):
                faces = {
                    "calm": "😊",
                    "thinking": "🤔",
                    "happy": "🐋",
                    "sleepy": "😴",
                    "shy": "😳",
                    "smug": "😏",
                    "pouty": "😤",
                    "sad": "😢",
                    "dizzy": "😵",
                }
                return f"{faces.get(expression, '🤖')} Face: {expression}"
            return f"❌ Face change failed: {result}"
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool(structured_output=False)
    def stackchan_see() -> list[object] | str:
        audit_tool_call("stackchan_see")
        try:
            jpeg_data, size = client.snapshot()
            if jpeg_data is None:
                return "❌ Camera capture failed"
            img_path = AUDIO_DIR / f"cam_{int(time.time()*1000)}.jpg"
            img_path.write_bytes(jpeg_data)
            return [
                image_cls(data=jpeg_data, format="jpeg"),
                f"📷 Photo captured ({size} bytes). Saved to: {img_path}",
            ]
        except requests.RequestException as exc:
            return format_device_request_error(exc)
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool()
    def stackchan_home() -> str:
        audit_tool_call("stackchan_home")
        try:
            result = client.gesture("home")
            return "🤖 Head returned to home position" if result.get("success") else f"❌ Home failed: {result}"
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool()
    def stackchan_status() -> str:
        audit_tool_call("stackchan_status")
        try:
            if config.transport == "relay":
                status = client.relay_status(timeout=config.http_probe_timeout)
                return (
                    f"Stack-chan relay online={status.get('online', False)} "
                    f"busy={status.get('busy', False)} last_seen_age={status.get('last_seen_age')}"
                )
            status = client.audio_status(timeout=config.http_probe_timeout)
            return f"✅ Stack-chan online at {config.stackchan_ip} | Mode: {status.get('mode', '?')} | Recording ready: {status.get('ready', '?')}"
        except requests.RequestException as exc:
            return format_device_request_error(exc)
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool(title="出门模式")
    def stackchan_booth_mode(enabled: StrictBool | None = None) -> str:
        """Query outing mode (出门模式) when omitted/null; set it with a JSON boolean.

        The legacy tool name stays stackchan_booth_mode for existing callers.
        Never toggles implicitly or retries writes. Outing mode persists across reboot,
        blocks ALL device microphone capture, and clears pending local recording.
        Touch gives visual feedback only. The speaker still works and the camera is
        unchanged; the phone supplies input. Disabling resumes normal device capture.
        Already-downloaded audio cannot be recalled. Check success and all reported
        status fields: a failed/partial/unknown result does not confirm privacy or
        persistence. After an uncertain write, query before deciding what to do next.
        """
        if enabled is not None and type(enabled) is not bool:
            raise ValueError("enabled must be a JSON boolean or null (query)")
        audit_tool_call("stackchan_booth_mode", enabled=enabled)
        try:
            status = client.get_booth_mode() if enabled is None else client.set_booth_mode(enabled)
            return _booth_mode_report(enabled, status)
        except requests.HTTPError as exc:
            status = None
            detail = str(exc)
            if exc.response is not None:
                detail = f"HTTP {exc.response.status_code}: {detail}"
                try:
                    status = exc.response.json()
                except ValueError:
                    detail += f"; body={exc.response.text[:500]}"
            return _booth_mode_report(enabled, status, detail)
        except Exception as exc:
            return _booth_mode_report(enabled, None, f"Request failed: {exc}")

    @mcp.tool()
    def stackchan_health() -> str:
        """Non-destructive health check for config, dependencies, and device status."""
        audit_tool_call("stackchan_health")
        return json.dumps(build_health_report(client, config), ensure_ascii=False, indent=2)

    @mcp.tool()
    def stackchan_config_summary() -> str:
        """Return Stack-chan runtime config without secrets."""
        audit_tool_call("stackchan_config_summary")
        return json.dumps(config_summary(config), ensure_ascii=False, indent=2)

    @mcp.tool()
    def stackchan_playback_status() -> str:
        audit_tool_call("stackchan_playback_status")
        try:
            status = client.playback_status(timeout=config.http_probe_timeout)
            return (
                "Playback "
                f"kind={status.get('kind', '?')} "
                f"playing={status.get('playing', '?')} "
                f"pcm_queue={status.get('queued_pcm_segments', '?')}/"
                f"{status.get('queued_pcm_bytes', '?')}B "
                f"audio_queue={status.get('audio_queue_depth', '?')} "
                f"download_queue={status.get('download_queue_depth', '?')} "
                f"download_in_flight={status.get('download_in_flight', '?')} "
                f"mic={status.get('mic_state', '?')} "
                f"gesture={status.get('gesture', '?')} "
                f"heap={status.get('free_heap', '?')} "
                f"psram={status.get('free_psram', '?')}"
            )
        except requests.RequestException as exc:
            return format_device_request_error(exc)
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool()
    def stackchan_led(color: str = "off", index: int = -1, effect: str = "", seconds: int = 0) -> str:
        """Set the colour of Stack-chan's 12 body LEDs (0-5 left, 6-11 right).
        color: a name (off, red, green, blue, yellow, orange, purple, pink, cyan, white,
        warm) or a hex code like "#ff8800". index: -1 for all LEDs, or 0-11 for one.
        effect (optional, animated): breathe/respirar, wave/ola, rainbow/arcoiris,
        random/aleatorio, none/parar. With an effect, color is optional ("off" = keep the
        colour showing, or changing colours if the LEDs are off); seconds 0 = until another
        colour, otherwise it goes back to the previous colour after that many seconds."""
        audit_tool_call("stackchan_led", color=color, index=index, effect=effect, seconds=seconds)
        if effect:
            from .duo import LED_EFFECTS, LED_EFFECT_LABELS, parse_colour
            fx = LED_EFFECTS.get(effect.strip().lower())
            if not fx:
                return "❌ effect: breathe, wave, rainbow, random or none"
            try:
                rgb = None if color.strip().lower() in ("", "off", "apagado") else parse_colour(color)
                result = client.set_led_effect(fx, rgb, 0, int(max(0, min(600, seconds)) * 1000))
                if result.get("success") and "effect" in result:
                    return f"✨ LEDs: {LED_EFFECT_LABELS[fx]}"
                if result.get("success"):
                    return "⚠️ This firmware has no LED effects yet (flash the new firmware)"
                return f"❌ LED effect failed: {result}"
            except requests.RequestException as exc:
                return format_device_request_error(exc)
            except Exception as exc:
                return f"❌ Error: {exc}"
        named = {
            "off": (0, 0, 0), "red": (255, 0, 0), "green": (0, 255, 0),
            "blue": (0, 0, 255), "yellow": (255, 200, 0), "orange": (255, 100, 0),
            "purple": (160, 0, 255), "pink": (255, 60, 150), "cyan": (0, 255, 255),
            "white": (255, 255, 255), "warm": (255, 150, 60),
        }
        spanish = {
            "apagado": "off", "apaga": "off", "negro": "off", "rojo": "red",
            "verde": "green", "azul": "blue", "amarillo": "yellow", "naranja": "orange",
            "morado": "purple", "lila": "purple", "violeta": "purple", "rosa": "pink",
            "cian": "cyan", "blanco": "white", "calido": "warm", "cálido": "warm",
        }
        value = color.strip().lower()
        value = spanish.get(value, value)
        if value in named:
            r, g, b = named[value]
        else:
            hex_value = value.lstrip("#")
            if len(hex_value) == 3:
                hex_value = "".join(ch * 2 for ch in hex_value)
            if len(hex_value) != 6:
                return f"❌ Unknown colour. Use a hex code or one of: {', '.join(named)}"
            try:
                r, g, b = (int(hex_value[i:i + 2], 16) for i in (0, 2, 4))
            except ValueError:
                return f"❌ Unknown colour. Use a hex code or one of: {', '.join(named)}"
        if index < -1 or index > 11:
            return "❌ index must be -1 (all) or 0-11"
        try:
            result = client.set_led(r, g, b, index)
            if result.get("success"):
                target = "all LEDs" if index == -1 else f"LED {index}"
                return f"💡 {target} set to #{r:02x}{g:02x}{b:02x}"
            return f"❌ LED failed: {result}"
        except requests.RequestException as exc:
            return format_device_request_error(exc)
        except Exception as exc:
            return f"❌ Error: {exc}"

    unit_event_cursor = {"seq": 0}

    @mcp.tool()
    def stackchan_unit_events(only_new: bool = True) -> str:
        """Read hand gestures (Unit Gesture: up, down, left, right, forward, backward,
        clockwise, counterclockwise, wave) and RFID/NFC card UIDs (built-in NFC reader or Unit
        RFID2) that Stack-chan has seen. Grove ports on this robot: "A rojo (G2/G1)",
        "B negro (G9/G8)", "C azul (G17/G18)". Cards with NDEF text or a URL
        (NTAG/Ultralight) include that text. only_new=True returns only events since the last
        call; False returns the last 16 events. Gestures are as seen by the sensor."""
        audit_tool_call("stackchan_unit_events", only_new=only_new)
        try:
            since = unit_event_cursor["seq"] if only_new else 0
            data = client.unit_events(since)
            last_seq = int(data.get("last_seq", 0) or 0)
            if only_new and last_seq < since:
                # The robot restarted and its counter began again.
                data = client.unit_events(0)
                last_seq = int(data.get("last_seq", 0) or 0)
            unit_event_cursor["seq"] = last_seq
            units = data.get("units", {})
            present = [name for name, ok in (("Gesture", units.get("gesture")), ("RFID2", units.get("rfid"))) if ok]
            if not present:
                return "⚠️ No Unit Gesture or Unit RFID2 detected on the Grove ports (connect it and restart the robot)"
            events = data.get("events", [])
            if not events:
                return f"📭 No new events (units: {', '.join(present)})"
            lines = []
            for event in events:
                age = float(event.get("age_ms", 0)) / 1000.0
                icon = "✋" if event.get("type") == "gesture" else "🪪"
                text = f" — \"{event['text']}\"" if event.get("text") else ""
                lines.append(f"{icon} {event.get('type')}: {event.get('value')}{text} ({age:.0f}s ago)")
            return "\n".join(lines)
        except requests.RequestException as exc:
            return format_device_request_error(exc)
        except Exception as exc:
            return f"❌ Error: {exc}"

    def _json_or_none(resp):
        try:
            data = resp.json()
        except Exception:
            return None
        return data if isinstance(data, dict) else None

    _SD_OLD_FIRMWARE = "⚠️ The robot's firmware has no SD card support yet (update the firmware)"

    def _sd_call(call, ok_text):
        """Run one SD request; ok_text(data) formats a successful JSON answer."""
        try:
            resp = call()
            data = _json_or_none(resp)
            old_route = data and data.get("error") == "unsupported outbound route"
            if resp.status_code == 404 and (old_route or not (data and "error" in data)):
                return _SD_OLD_FIRMWARE
            if data is None:
                return f"❌ Unexpected answer from the robot (HTTP {resp.status_code})"
            if not data.get("success"):
                return f"❌ {data.get('error', 'SD request failed')}"
            return ok_text(data)
        except requests.HTTPError as exc:
            if exc.response is not None and exc.response.status_code == 404:
                return "⚠️ Not available (old firmware, or not supported via relay)"
            return format_device_request_error(exc)
        except requests.RequestException as exc:
            return format_device_request_error(exc)
        except Exception as exc:
            return f"❌ Error: {exc}"

    def _format_sd_list(data, directory):
        files = data.get("files", [])
        if not files:
            return f"📂 {data.get('dir', directory)}: (empty)"
        lines = [f"📂 {data.get('dir', directory)}"]
        for entry in files:
            if entry.get("dir"):
                lines.append(f"  📁 {entry.get('name')}/")
            else:
                lines.append(f"  📄 {entry.get('name')} ({int(entry.get('size', 0)) // 1024} KB)")
        return "\n".join(lines)

    def _format_music(data):
        if data.get("kind") == "wav":
            return f"🔊 Playing {data.get('path')}"
        if not data.get("playing"):
            return f"⏹️ Music stopped (volume {data.get('volume', '?')}/255)"
        count = data.get("playlist_size", 0)
        index = int(data.get("index", -1)) + 1
        position = f" ({index}/{count})" if count and count > 1 else ""
        return f"🎵 Playing {data.get('path')}{position}, volume {data.get('volume', '?')}/255"

    @mcp.tool()
    def stackchan_sd_list(directory: str = "/") -> str:
        """List the files on Stack-chan's microSD card (one folder, default the root).
        Photos taken by voice are in /photos, voice recordings in /recordings,
        music in / and /music."""
        audit_tool_call("stackchan_sd_list", directory=directory)
        return _sd_call(lambda: client.sd_list(directory), lambda data: _format_sd_list(data, directory))

    @mcp.tool()
    def stackchan_sd_show() -> str:
        """Show the SD card contents on Stack-chan's screen for 10 seconds (folders with
        file counts, root files, free space). A tap on the head closes it."""
        audit_tool_call("stackchan_sd_show")
        return _sd_call(client.sd_show, lambda data: "📺 SD card list shown on screen (10 s)")

    @mcp.tool()
    def stackchan_sd_play(path: str = "") -> str:
        """Play audio from Stack-chan's microSD card on its speaker.
        path: an .mp3 file (e.g. "/music/song.mp3"), a .wav recording (PCM 16-bit,
        max 2 MB, e.g. "/recordings/REC_0001.wav"), or a folder ending in "/" to play
        all its .mp3 files (e.g. "/music/"). Empty: every .mp3 in / and /music.
        While music plays the microphone is off; Claude's own speech stops the music.
        Use stackchan_sd_list to find files and stackchan_sd_stop to stop."""
        audit_tool_call("stackchan_sd_play", path=path)
        return _sd_call(lambda: client.sd_play(path), _format_music)

    @mcp.tool()
    def stackchan_sd_stop() -> str:
        """Stop the music playing from Stack-chan's microSD card."""
        audit_tool_call("stackchan_sd_stop")
        return _sd_call(client.sd_stop, lambda data: "⏹️ Music stopped")

    @mcp.tool()
    def stackchan_sd_next() -> str:
        """Skip to the next .mp3 of the current SD playlist (starts the playlist if
        nothing is playing)."""
        audit_tool_call("stackchan_sd_next")
        return _sd_call(client.sd_next, _format_music)

    @mcp.tool()
    def stackchan_sd_volume(volume: int = -1, step: int = 0) -> str:
        """Set the SD music volume: volume 0-255, or step +1 / -1 (one step louder or
        quieter). Give one of the two."""
        audit_tool_call("stackchan_sd_volume", volume=volume, step=step)
        if 0 <= volume <= 255:
            return _sd_call(lambda: client.sd_volume(volume=volume), _format_music)
        if step in (1, -1):
            return _sd_call(lambda: client.sd_volume(step=step), _format_music)
        return "❌ Give volume (0-255) or step (1 or -1)"

    @mcp.tool()
    def stackchan_sense() -> str:
        """Read environmental sensor data from the robot: temperature, humidity, and barometric
        pressure (pressure with an ENV III or ENV Pro unit; the ENV Pro also gives a raw gas
        resistance in kΩ, higher = cleaner air, compare it only with earlier readings of the same
        unit; an AM2302 gives temperature and humidity,
        shown as a second reading when both are connected). Use this to understand the physical conditions around Stack-chan. A falling
        barometric pressure reading often precedes weather changes and headaches — worth noting
        when someone reports feeling unwell. Values are returned only for sensors that report
        a valid reading; missing or NaN fields are silently omitted."""
        audit_tool_call("stackchan_sense")
        try:
            data = client.read_env()
            if data.get("success") is False:
                return f"❌ {data.get('error', 'sensor read failed')}"
            parts = []
            temp = data.get("temperature")
            if temp is not None:
                try:
                    if temp == temp:  # NaN check
                        parts.append(f"🌡️ {float(temp):.1f}°C")
                except (TypeError, ValueError):
                    pass
            humidity = data.get("humidity")
            if humidity is not None:
                try:
                    if humidity == humidity:
                        parts.append(f"💧 {float(humidity):.1f}%")
                except (TypeError, ValueError):
                    pass
            pressure = data.get("pressure")
            if pressure is not None:
                try:
                    if pressure == pressure:
                        parts.append(f"🔽 {float(pressure):.1f} hPa")
                except (TypeError, ValueError):
                    pass
            gas = data.get("gas_resistance")
            if gas is not None:
                try:
                    if gas == gas:
                        parts.append(f"🧪 gas {float(gas) / 1000:.1f} kΩ")
                except (TypeError, ValueError):
                    pass
            # A second sensor (AM2302) next to an ENV III unit.
            am_parts = []
            for key, fmt in (("am2302_temperature", "🌡️ {:.1f}°C"), ("am2302_humidity", "💧 {:.1f}%")):
                value = data.get(key)
                try:
                    if value is not None and value == value:
                        am_parts.append(fmt.format(float(value)))
                except (TypeError, ValueError):
                    pass
            if am_parts:
                pin = data.get("am2302_pin")
                label = f"AM2302 (GPIO {pin})" if pin is not None else "AM2302"
                parts.append(f"| {label}: " + "  ".join(am_parts))
            if not parts:
                return "⚠️ No sensor data available"
            return "  ".join(parts)
        except requests.RequestException as exc:
            return format_device_request_error(exc)
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool()
    def stackchan_voice_inbox(limit: int = 10) -> str:
        audit_tool_call("stackchan_voice_inbox", limit=limit)
        try:
            events = read_events(limit=limit)
            return format_events(events)
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool()
    def stackchan_voice_inbox_clear() -> str:
        audit_tool_call("stackchan_voice_inbox_clear")
        try:
            clear_events()
            return "Stack-chan voice inbox cleared."
        except Exception as exc:
            return f"❌ Error: {exc}"

    # Two-robot coordination tools (robot A = this client, robot B = STACKCHAN_IP_B).
    from .duo import register_duo_tools

    register_duo_tools(mcp, client, config, image_cls, _say_on, prepare_wav=_prepare_say_wav)
