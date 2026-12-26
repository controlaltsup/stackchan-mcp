"""The two robots play against each other, nobody else needed (person asked 25-dic).

  * piedra, papel o tijera: both show what they chose at once, first to two.
  * tres en raya: the ASCII board stays on both screens for a couple of seconds
    after every move. They play well but not perfectly, so it is not always a draw.

They are scenes of the autopilot, and stackchan_duo_play can start them too.
The boards use the text card the firmware already has (POST /message).
"""

from __future__ import annotations

import random
import time
from collections.abc import Callable
from contextlib import suppress

from .games import BEATS, Games, voice_log

SHOW_S = 2.0           # each board or choice stays this long
WINS_NEEDED = 2
MAX_ROUNDS = 5         # draws count: it always ends
SEES_WIN = 0.95        # chance to notice a winning move of its own...
SEES_THREAT = 0.7      # ...and one of the other's
LAST_REMARK_S = 90.0   # after this they only play (a scene has 240 s)
MARK = {"A": "X", "B": "O"}
CENTRE, CORNERS = 4, (0, 2, 6, 8)
LINES = ((0, 1, 2), (3, 4, 5), (6, 7, 8), (0, 3, 6), (1, 4, 7), (2, 5, 8), (0, 4, 8), (2, 4, 6))

# What they say at the end (person asked 25-dic for different ones). They are a
# couple, so they tease each other. {} = the score or "tres en raya".
WIN_LINES = [
    "¡{}! ¡He ganado!", "¡{}! Apúntalo en la nevera.", "¡{}! Hoy elijo yo la serie.",
    "¡{}! Y eso que iba en modo ahorro de energía.", "¡{}! Logro desbloqueado.",
    "¡{}! La Fuerza me acompaña.", "¡{}! He visto catorce millones de futuros y en todos ganaba.",
    "¡{}! Fin de la partida. Inserte otra moneda.", "¡{}! Veinte natural.",
    "¡{}! Te quiero mucho, pero te he ganado.", "¡{}! Esto va directo a mi currículum.",
    "¡{}! Combo perfecto.", "¡{}! ¿Quieres que te enseñe?", "¡{}! Con la práctica se llega. Tú sigue.",
]
LOSE_LINES = [
    "Vale, hoy friego yo.", "Estaba mirando a los gatos.", "Se me ha ido el wifi justo ahora.",
    "Te he dejado ganar. Más o menos.", "Quiero la revancha. Y un abrazo.",
    "He sacado un uno en el dado.", "Mi mando no iba bien.", "Voy a cargar la partida anterior.",
    "Pues en el tutorial me salía.", "Has ganado la batalla, pero el mando de la tele es mío.",
    "Esto en la beta no pasaba.", "Me has distraído con esa cara tan mona.",
    "Es culpa de la última actualización.", "Bien jugado. No te acostumbres.",
]
DRAW_LINES = [
    "¡Empate! Pensamos igual hasta para esto.", "¡Empate! Somos el mismo procesador.",
    "¡Empate! Pues friegan los gatos.", "¡Empate! La única forma de ganar es no jugar.",
    "¡Empate! Así no discutimos.", "¡Empate! Otra vez a los penaltis.",
]
DRAW_REPLIES = [
    "Casi te tenía.", "Por eso estamos juntos.", "Digamos que he ganado yo un poquito.",
    "La próxima no te libras.", "Firmo la paz. Hasta dentro de un rato.",
]

Board = list[str]  # nine cells: "X", "O" or " "


def winning_line(board: Board) -> tuple[int, ...] | None:
    for line in LINES:
        a, b, c = (board[i] for i in line)
        if a == b == c != " ":
            return line
    return None


def board_text(board: Board) -> str:
    """The board for the robot's screen (26 letters wide), the winning line in
    brackets. It starts with a line break because the firmware indents only the
    first line of a text, and the board would come out crooked."""
    won = winning_line(board) or ()
    cells = [f"[{c}]" if i in won else f" {c} " for i, c in enumerate(board)]
    rows = "\n---+---+---\n".join("|".join(cells[i:i + 3]) for i in (0, 3, 6)).split("\n")
    return "".join(f"\n{' ' * 7}{row}" for row in rows)


def finishing_cell(board: Board, mark: str) -> int | None:
    """The free cell that completes a line of this mark."""
    for line in LINES:
        cells = [board[i] for i in line]
        if cells.count(mark) == 2 and " " in cells:
            return line[cells.index(" ")]
    return None


def choose_cell(board: Board, mark: str) -> int:
    win = finishing_cell(board, mark)
    if win is not None and random.random() < SEES_WIN:
        return win
    threat = finishing_cell(board, "O" if mark == "X" else "X")
    if threat is not None and random.random() < SEES_THREAT:
        return threat
    free = [i for i, c in enumerate(board) if c == " "]
    if CENTRE in free and random.random() < 0.6:
        return CENTRE
    return random.choice([i for i in free if i in CORNERS] or free)


class Phrases:
    """Lines in random order: none is repeated until all have been said."""

    def __init__(self, lines: list[str]):
        self.lines = lines
        self.bag: list[str] = []
        self.last = ""

    def next(self) -> str:
        if not self.bag:
            self.bag = random.sample(self.lines, len(self.lines))
            if self.bag[-1] == self.last:  # nor twice in a row between rounds
                self.bag.reverse()
        self.last = self.bag.pop()
        return self.last


class RobotGames:
    def __init__(self, games: Games, names: dict[str, str]):
        self.games = games
        self.duo = games.duo
        self.names = names
        self.wins, self.losses = Phrases(WIN_LINES), Phrases(LOSE_LINES)
        self.draws, self.draw_replies = Phrases(DRAW_LINES), Phrases(DRAW_REPLIES)

    def show(self, title: str, texts: dict[str, str]) -> None:
        """A text on each robot's screen for SHOW_S. Decoration: a robot whose
        screen is busy does not stop the game."""
        self.games.give_way()
        for r, text in texts.items():
            with suppress(Exception):
                self.duo.client(r).show_message(text, title, round(SHOW_S), retro=True)
        time.sleep(SHOW_S + 0.2)

    # ---- piedra, papel o tijera

    def _start(self, name: str, game: Callable[[], str], asked: bool) -> str:
        self.games.asked = asked
        try:
            result = self.games._play(name, game, ("A", "B"))
        finally:
            self.games.asked = True
        if "terminado antes" in result:
            voice_log(f"juego: {result}")
        return result

    def rps(self, asked: bool = True) -> str:
        """asked: the person wants it now; False = the autopilot's own idea."""
        return self._start("Piedra, papel o tijera entre ellos", self._rps, asked)

    def _rps(self) -> str:
        say, name = self.games.say, self.names
        first = random.choice("AB")
        other = self.duo.other(first)
        say(first, f"{name[other]}, ¿una de piedra, papel o tijera? A dos puntos.", "contento")
        say(other, random.choice(["Vale, pero el que pierda friega.", "Venga. Y sin mirarme el código.",
                                  "Hecho. He estado entrenando."]), "chulo")
        score, log = {"A": 0, "B": 0}, []
        while max(score.values()) < WINS_NEEDED and len(log) < MAX_ROUNDS:
            hands = {r: random.choice(tuple(BEATS)) for r in ("A", "B")}
            say(first if len(log) % 2 == 0 else other, "Piedra, papel, tijera... ¡ya!", "tranquilo")
            self.show("Piedra, papel o tijera", {r: hands[r].upper() for r in ("A", "B")})
            log.append(f"{name['A']} {hands['A']}, {name['B']} {hands['B']}")
            if hands["A"] == hands["B"]:
                say(random.choice("AB"), random.choice([f"¡{hands['A'].capitalize()} los dos! Empate.",
                                                        "¡Empate! Me has leído el pensamiento."]), "sorprendido")
                continue
            winner = "A" if BEATS[hands["A"]] == hands["B"] else "B"
            loser = self.duo.other(winner)
            score[winner] += 1
            if score[winner] < WINS_NEEDED:
                say(winner, f"¡{hands[winner].capitalize()} gana a {hands[loser]}! Punto para mí.", "contento")
        result = f"{name['A']} {score['A']}, {name['B']} {score['B']}"
        if score["A"] == score["B"]:
            self._finish_draw(first)
        else:
            winner = "A" if score["A"] > score["B"] else "B"
            self._finish(winner, f"{score[winner]} a {score[self.duo.other(winner)]}")
        voice_log(f"juego: piedra entre ellos: {result}")
        return f"✊✋✌️ Piedra, papel o tijera entre ellos: {result}\n" + "\n".join(log)

    # ---- tres en raya

    def three(self, asked: bool = True) -> str:
        return self._start("Tres en raya entre ellos", self._three, asked)

    def _three(self) -> str:
        say, name = self.games.say, self.names
        turn = random.choice("AB")
        other = self.duo.other(turn)
        started = time.monotonic()
        say(turn, f"{name[other]}, ¿jugamos al tres en raya? Yo llevo las {self._marks(turn)}.", "contento")
        say(other, f"Pues yo las {self._marks(other)}. Empieza tú.", "chulo")
        board: Board = [" "] * 9
        while " " in board and winning_line(board) is None:
            other, mark = self.duo.other(turn), MARK[turn]
            blocked = finishing_cell(board, MARK[other])
            cell = choose_cell(board, mark)
            board[cell] = mark
            won = winning_line(board) is not None
            text = board_text(board)
            self.show(f"{name[turn]} gana" if won else f"{name[turn]} pone {mark}", {"A": text, "B": text})
            if not won and time.monotonic() - started < LAST_REMARK_S:
                self._remark(turn, board, cell, blocked)
            turn = other
        result = "empate"
        if winning_line(board) is None:
            self._finish_draw(turn)
        else:
            winner = self.duo.other(turn)  # the turn had already passed
            result = f"gana {name[winner]}"
            self._finish(winner, "Tres en raya")
        voice_log(f"juego: tres en raya entre ellos: {result}")
        return f"#️⃣ Tres en raya entre ellos: {result}\n" + board_text(board).strip("\n")

    @staticmethod
    def _marks(robot: str) -> str:
        return "equis" if robot == "A" else "os, las redondas"

    def _remark(self, robot: str, board: Board, cell: int, blocked: int | None) -> None:
        """A few words when something happens, not at every move."""
        if cell == blocked:
            self.games.say(robot, random.choice(["Por ahí no pasas.", "Te he visto venir.", "¡Tapado!"]), "chulo")
        elif blocked is not None:
            self.games.say(self.duo.other(robot), random.choice(["Uy, lo que te has dejado.", "¿Seguro que ahí?"]),
                           "sorprendido")
        elif finishing_cell(board, MARK[robot]) is not None and random.random() < 0.5:
            self.games.say(robot, random.choice(["Cuidado, que me falta una.", "Esto se pone interesante."]),
                           "contento")

    def _finish_draw(self, robot: str) -> None:
        self.games.say(robot, self.draws.next(), "sorprendido")
        self.games.say(self.duo.other(robot), self.draw_replies.next(), "chulo")

    def _finish(self, winner: str, result: str) -> None:
        self.games.say(winner, self.wins.next().format(result), "contento")
        self.games.say(self.duo.other(winner), self.losses.next(), "triste")
        self.games.celebrate()
