"""Clips for the robots' screens: conversion and what the robot is sent."""

import shutil
from pathlib import Path

import pytest

from mcp_server import video


def test_command_fills_the_screen_without_distorting():
    cmd = video.convert_command("ffmpeg", Path("a.mp4"), 12, 5, 2, 8)
    assert cmd[cmd.index("-vf") + 1] == "fps=12,scale=320:240:force_original_aspect_ratio=increase,crop=320:240"
    assert cmd.index("-ss") < cmd.index("-i") < cmd.index("-t")
    assert "-an" in cmd


@pytest.mark.parametrize(
    ("fps", "seconds", "start", "loops"),
    [(0, 5, 0, 1), (31, 5, 0, 1), (15, 0, 0, 1), (15, 61, 0, 1), (15, 5, -1, 1), (15, 5, 0, 21)],
)
def test_limits(fps, seconds, start, loops):
    with pytest.raises(video.VideoError):
        video.check_limits(fps, seconds, start, loops)


class FakeRun:
    def __init__(self, sizes):
        self.sizes = list(sizes)
        self.returncode = 0
        self.stderr = b""

    def __call__(self, *_args, **_kwargs):
        self.stdout = b"x" * self.sizes.pop(0)
        return self


def test_lower_quality_until_it_fits(monkeypatch, tmp_path):
    source = tmp_path / "a.mp4"
    source.write_bytes(b"x")
    monkeypatch.setattr(video.shutil, "which", lambda _name: "ffmpeg")
    monkeypatch.setattr(video.subprocess, "run", FakeRun([500, 300, 90]))
    assert len(video.convert(source, 15, 5, 0, 100)) == 90
    monkeypatch.setattr(video.subprocess, "run", FakeRun([500, 400, 300, 200]))
    with pytest.raises(video.VideoError, match="no cabe"):
        video.convert(source, 15, 5, 0, 100)


def test_describe_a_finished_video():
    text = video.describe({
        "end": "finished", "mode": "sprite", "fps_asked": 15, "shown": 100, "skipped": 50, "failed": 0,
        "fps_shown": 10.04, "decode_ms": 61.2, "push_ms": 32.4, "worst_ms": 101.0,
    })
    assert text.startswith("10.0 imágenes por segundo de 15 pedidas")
    assert "61 ms de decodificar y 32 ms de pintar" in text


@pytest.mark.skipif(not shutil.which("ffmpeg"), reason="needs ffmpeg")
def test_real_conversion_is_whole_jpegs(tmp_path):
    source = tmp_path / "a.mp4"
    video.subprocess.run(
        [shutil.which("ffmpeg"), "-v", "error", "-f", "lavfi", "-i", "testsrc2=s=640x360:r=30:d=2", str(source)],
        check=True,
    )
    clip = video.convert(source, 10, 2, 0, 3_000_000)
    assert clip.startswith(b"\xff\xd8")
    assert clip.endswith(b"\xff\xd9")
    assert clip.count(b"\xff\xd8\xff") == 20
