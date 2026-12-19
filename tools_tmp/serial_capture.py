"""Capture Stack-chan serial logs without resetting the boards.

Usage: python serial_capture.py COM5 COM10
Writes every line, prefixed with PC local time and port, to serial_robot.log.
Stops by itself after 20 minutes.
"""

import sys
import threading
import time
from datetime import datetime
from pathlib import Path

import serial

LOG = Path(__file__).resolve().parent.parent / "serial_robot.log"
DURATION_S = 20 * 60
lock = threading.Lock()
deadline = time.monotonic() + DURATION_S


def write(out, port, text):
    stamp = datetime.now().strftime("%H:%M:%S.%f")[:-3]
    with lock:
        out.write(f"{stamp} [{port}] {text}\n")
        out.flush()


def reader(port, out):
    s = serial.Serial()
    s.port = port
    s.baudrate = 115200
    s.timeout = 0.5
    s.dtr = False
    s.rts = False
    try:
        s.open()
    except Exception as e:  # noqa: BLE001
        write(out, port, f"!! cannot open: {e}")
        return
    write(out, port, "== capture started")
    buf = b""
    while time.monotonic() < deadline:
        try:
            chunk = s.read(s.in_waiting or 1)
        except Exception as e:  # noqa: BLE001
            write(out, port, f"!! read error: {e}")
            time.sleep(1)
            continue
        if not chunk:
            continue
        buf += chunk
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            write(out, port, line.rstrip(b"\r").decode("utf-8", "replace"))
    s.close()
    write(out, port, "== capture finished")


def main():
    ports = sys.argv[1:] or ["COM5", "COM10"]
    with LOG.open("a", encoding="utf-8") as out:
        threads = [threading.Thread(target=reader, args=(p, out)) for p in ports]
        for t in threads:
            t.start()
        for t in threads:
            t.join()


if __name__ == "__main__":
    main()
