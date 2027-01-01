import pytest

from mcp_server.mcp_tools import SUBTITLE_LINES, _subtitle_line, _subtitle_pieces

QUESTION = "¿Quieres saber qué tiempo va a hacer hoy y mañana en Logroño? Dime: sí, sí. O: no, no."


def rows(piece, per_line):
    """What the robot draws with letters of one width (text_wrap.h)."""
    out = [""]
    for word in piece.split():
        if out[-1] and len(out[-1]) + 1 + len(word) > per_line:
            out.append("")
        out[-1] = f"{out[-1]} {word}".strip()
    return out


def test_the_question_fits_at_once_in_three_lines():
    per_line = _subtitle_line(105)
    assert _subtitle_pieces(QUESTION, per_line) == [QUESTION]
    assert len(rows(QUESTION, per_line)) == 3


@pytest.mark.parametrize("size", [80, 105, 130, 150])
def test_nothing_is_lost_and_never_a_fourth_line(size):
    text = " ".join([QUESTION, "Mañana, chubascos, entre diez y catorce grados. Llévate el paraguas."] * 3)
    pieces = _subtitle_pieces(text, _subtitle_line(size))
    assert " ".join(pieces) == text
    assert all(len(rows(p, _subtitle_line(size))) <= SUBTITLE_LINES for p in pieces)
    assert max(len(rows(p, _subtitle_line(size))) for p in pieces) == SUBTITLE_LINES
    assert all(len(p.encode()) < 192 for p in pieces)  # the robot's buffer


def test_short_and_empty():
    assert _subtitle_pieces("Hola", 36) == ["Hola"]
    assert _subtitle_pieces("  ", 36) == []
