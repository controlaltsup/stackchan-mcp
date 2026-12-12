import logging
import os
import socket
import threading
import time
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from .stackchan_config import DEFAULT_AUDIO_DIR

logger = logging.getLogger(__name__)

AUDIO_DIR = Path(os.environ.get("STACKCHAN_AUDIO_DIR", DEFAULT_AUDIO_DIR))
AUDIO_DIR.mkdir(parents=True, exist_ok=True)
AUDIO_DIR.chmod(0o700)
TEMP_AUDIO_DIR = AUDIO_DIR / ".tmp"
TEMP_AUDIO_DIR.mkdir(parents=True, exist_ok=True)
TEMP_AUDIO_DIR.chmod(0o700)

_http_server = None
_http_thread = None
_start_lock = threading.Lock()
_last_bind_warning = 0.0
BIND_WARNING_INTERVAL = 60.0


class ExclusiveThreadingHTTPServer(ThreadingHTTPServer):
    """HTTP server that refuses to share its port.

    Claude Desktop sometimes launches two stackchan-mcp processes. Without
    SO_EXCLUSIVEADDRUSE, Windows lets both bind the same port and the robots'
    downloads can land on the one that never answers. With it, the second bind
    fails cleanly and that process relies on the first one (both serve the same
    AUDIO_DIR).
    """

    # HTTPServer enables SO_REUSEADDR, which on Windows means "allow hijacking
    # the port" and is incompatible with SO_EXCLUSIVEADDRUSE.
    allow_reuse_address = False
    allow_reuse_port = False

    def server_bind(self):
        exclusive = getattr(socket, "SO_EXCLUSIVEADDRUSE", None)
        if exclusive is not None:
            self.socket.setsockopt(socket.SOL_SOCKET, exclusive, 1)
        super().server_bind()


class QuietHandler(SimpleHTTPRequestHandler):
    # Abandoned sockets (firmware reboot / WiFi drop mid-download) self-terminate
    # instead of blocking a handler thread forever.
    timeout = 20

    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=str(AUDIO_DIR), **kwargs)

    def log_message(self, format, *args):
        pass

    def end_headers(self):
        self.send_header("Cache-Control", "no-store")
        self.send_header("Pragma", "no-cache")
        self.send_header("X-Content-Type-Options", "nosniff")
        super().end_headers()


def start_audio_server(port: int) -> bool:
    """Start the audio HTTP server if this process does not own it yet.

    Idempotent and cheap to call before every playback: if the port is held by
    another stackchan-mcp process the bind fails, we keep using that server
    (same AUDIO_DIR) and try again on the next call, so this process takes the
    port over once the other one exits. Returns True if this process serves it.
    """
    global _http_server, _http_thread, _last_bind_warning
    if _http_server is not None:
        return True
    with _start_lock:
        if _http_server is not None:
            return True
        try:
            # ThreadingHTTPServer: one hung client connection must not starve the
            # rest — the single-threaded HTTPServer deadlocked playback whenever a
            # download was interrupted (root cause of the "one bullet" silence bug).
            server = ExclusiveThreadingHTTPServer(("0.0.0.0", port), QuietHandler)  # noqa: S104 - device must fetch host audio over LAN.
        except OSError as exc:
            now = time.monotonic()
            if now - _last_bind_warning >= BIND_WARNING_INTERVAL:
                _last_bind_warning = now
                logger.warning(
                    "Audio server port %d busy (%s); using the server already listening there "
                    "(same folder %s) and retrying later",
                    port,
                    exc,
                    AUDIO_DIR,
                )
            return False
        _http_server = server
        _http_thread = threading.Thread(target=server.serve_forever, daemon=True)
        _http_thread.start()
        logger.info("Audio server listening on port %d (folder %s)", port, AUDIO_DIR)
        return True


def audio_url(host: str, port: int, filename: str) -> str:
    return f"http://{host}:{port}/{filename}"
