"""SD card MCP tools (stackchan_sd_*) and their relay routes.

Kept apart from test_mcp_server.py so it runs without the voice-bridge
scripts (they need fcntl). No live-device calls: the client is faked.
"""

from mcp_server.mcp_tools import register_tools
from mcp_server.stackchan_config import PCM_SEGMENT_BYTES, StackchanConfig


class FakeFastMCP:
    def __init__(self, *args, **kwargs):
        self.tools = {}

    def tool(self, **kwargs):
        def decorator(func):
            self.tools[func.__name__] = func
            return func

        return decorator


def make_config(**overrides):
    values = {
        "stackchan_ip": "192.0.2.20",
        "stackchan_port": 80,
        "mac_ip": "192.0.2.10",
        "audio_serve_port": 5099,
        "tts_engine": "fish-audio",
        "audio_mode": "auto",
        "pcm_transport": "tcp",
        "save_pcm": False,
        "pcm_gain": 1.0,
        "pcm_limit": 0.90,
        "pcm_segment_bytes": PCM_SEGMENT_BYTES,
        "pcm_stream_port": 9090,
        "pcm_stream_initial_buffer_bytes": 96 * 1024,
        "pcm_stream_connect_timeout": 3.0,
        "pcm_stream_io_timeout": 30.0,
        "udp_pace_factor": 1.0,
        "max_pcm_payload_bytes": 2 * 1024 * 1024,
        "pcm_declick_samples": 64,
        "pcm_zero_cross_window": 256,
        "http_play_timeout": 5.0,
        "http_audio_timeout": 10.0,
        "http_status_timeout": 3.0,
        "http_command_timeout": 5.0,
        "http_snapshot_warmup_timeout": 5.0,
        "http_snapshot_timeout": 10.0,
        "playback_start_timeout": 5.0,
        "playback_poll_interval": 0.2,
        "pcm_segment_post_timeout": 30.0,
        "pcm_first_segment_timeout": 3.0,
        "fish_tts_timeout": 30.0,
        "fish_asr_timeout": 15.0,
        "fish_stream_chunk_bytes": 4096,
        "edge_tts_bin": "edge-tts",
        "fish_audio_key": "test-key",
        "fish_audio_model_zh": "zh-model",
        "fish_audio_model_en": "en-model",
        "mcp_auth_token": "",
    }
    values.update(overrides)
    return StackchanConfig(**values)


class FakeSdResponse:
    def __init__(self, status_code, payload):
        self.status_code = status_code
        self._payload = payload

    def json(self):
        if self._payload is None:
            raise ValueError("not json")
        return self._payload


def make_sd_tools(**responses):
    calls = []

    class FakeClient:
        def __getattr__(self, name):
            def call(*args, **kwargs):
                calls.append((name, args, kwargs))
                return responses[name]

            return call

    mcp = FakeFastMCP()
    register_tools(mcp, FakeClient(), make_config(), lambda data, format: {"data": data, "format": format})
    return mcp, calls


def test_stackchan_sd_play_formats_playlist_and_passes_path():
    mcp, calls = make_sd_tools(
        sd_play=FakeSdResponse(
            200,
            {"success": True, "playing": True, "path": "/music/a.mp3", "playlist_size": 3, "index": 0, "volume": 128},
        )
    )

    result = mcp.tools["stackchan_sd_play"]("/music/")

    assert calls == [("sd_play", ("/music/",), {})]
    assert result == "🎵 Playing /music/a.mp3 (1/3), volume 128/255"


def test_stackchan_sd_play_reports_wav_and_device_errors():
    mcp, _ = make_sd_tools(sd_play=FakeSdResponse(200, {"success": True, "kind": "wav", "path": "/r.wav"}))
    assert mcp.tools["stackchan_sd_play"]("/r.wav") == "🔊 Playing /r.wav"

    mcp, _ = make_sd_tools(sd_play=FakeSdResponse(409, {"success": False, "error": "speaker busy"}))
    assert mcp.tools["stackchan_sd_play"]("/r.wav") == "❌ speaker busy"


def test_stackchan_sd_tools_explain_old_firmware_on_bare_404():
    mcp, _ = make_sd_tools(
        sd_stop=FakeSdResponse(404, None),
        sd_list=FakeSdResponse(404, {"success": False, "error": "directory not found"}),
    )

    assert "no SD card support" in mcp.tools["stackchan_sd_stop"]()
    assert mcp.tools["stackchan_sd_list"]("/nope") == "❌ directory not found"

    mcp, _ = make_sd_tools(sd_stop=FakeSdResponse(404, {"success": False, "error": "unsupported outbound route"}))
    assert "no SD card support" in mcp.tools["stackchan_sd_stop"]()


def test_stackchan_sd_volume_validates_arguments():
    mcp, calls = make_sd_tools(
        sd_volume=FakeSdResponse(200, {"success": True, "playing": False, "volume": 64}),
    )

    assert mcp.tools["stackchan_sd_volume"]() == "❌ Give volume (0-255) or step (1 or -1)"
    assert mcp.tools["stackchan_sd_volume"](volume=64) == "⏹️ Music stopped (volume 64/255)"
    assert mcp.tools["stackchan_sd_volume"](step=-1) == "⏹️ Music stopped (volume 64/255)"
    assert calls == [("sd_volume", (), {"volume": 64}), ("sd_volume", (), {"step": -1})]


def test_outbound_relay_allows_sd_routes():
    from mcp_server.outbound_relay import ALLOWED

    for route in [("GET", "/sd/list"), ("GET", "/sd/status"), ("POST", "/sd/play"), ("POST", "/sd/stop"),
                  ("POST", "/sd/next"), ("POST", "/sd/volume"), ("POST", "/sd/show")]:
        assert route in ALLOWED
