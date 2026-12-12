"""Keep logging from ever blocking a tool or the duo autopilot.

The stdio MCP client reads the server's stderr. If it stops reading, the
pipe fills and every logging call blocks forever inside the handler, holding
the handler lock: a scene that logs freezes until the server is shut down.
Here every record goes into a bounded queue and one background thread does
the writing; when that thread is stuck, new records are dropped instead.
"""

import contextlib
import logging
import queue
from logging.handlers import QueueHandler, QueueListener

_listener: QueueListener | None = None


class _DroppingQueueHandler(QueueHandler):
    def enqueue(self, record: logging.LogRecord) -> None:
        with contextlib.suppress(queue.Full):  # writer stuck: drop the line, never freeze
            self.queue.put_nowait(record)


def make_logging_nonblocking(maxsize: int = 2000) -> None:
    """Move the root logger's handlers behind a queue (idempotent)."""
    global _listener
    root = logging.getLogger()
    handlers = [h for h in root.handlers if not isinstance(h, _DroppingQueueHandler)]
    if _listener is not None or not handlers:
        return
    records: queue.Queue = queue.Queue(maxsize)
    _listener = QueueListener(records, *handlers, respect_handler_level=True)
    root.handlers = [_DroppingQueueHandler(records)]
    _listener.start()
