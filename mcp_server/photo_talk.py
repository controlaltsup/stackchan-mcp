"""One robot takes a photo and the other one comments on it (person asked 26-dic:
"que Leti haga una foto y David la comente", now and then, by themselves).

An autopilot scene: the photographer turns its head slowly to a corner of the
room and takes the photo (it shows on its screen), after fitting the camera to the light
there is (31-dic, the robot does it: camera_light.h); the other robot says something
about what is in it. What is in it is found on this PC by the cat watch's
detector (YOLOX-tiny, 80 everyday things): no photo leaves the house, and this
module does not save any.

Setting in .env:
  STACKCHAN_PHOTO_EVERY_MIN="60"   at most one of these photos in this many minutes; 0 = never

Owner's rules: no fast turns (slow glides), pitch 10-80.
"""

from __future__ import annotations

import logging
import random
import time
from collections import deque
from collections.abc import Callable
from typing import Any

from .cats import CatWatch
from .duo_seek import SEEK_DPS
from .stackchan_config import env_float

logger = logging.getLogger(__name__)

YAWS = (-60.0, -35.0, 35.0, 60.0)  # not straight ahead: there is the other robot
PITCHES = (20.0, 30.0)
RETRY_S = 300.0          # they were busy: not again before this
MIN_SCORE = 0.5          # the comment names the thing, so it had better be there
MIN_AREA = 0.004         # of the photo; smaller things are guesses
DARK = 40.0              # mean brightness (0-255) of a photo with nothing to see
RECENT = 4               # things commented lately are left for later

# COCO class -> how to say it. Only what can be in a house: a "giraffe" is a mistake.
THINGS = {
    0: "una persona", 15: "un gato", 16: "un perro", 24: "una mochila", 25: "un paraguas",
    26: "un bolso", 28: "una maleta", 39: "una botella", 40: "una copa", 41: "una taza",
    45: "un cuenco", 46: "un plátano", 47: "una manzana", 49: "una naranja", 53: "una pizza",
    55: "una tarta", 56: "una silla", 57: "un sofá", 58: "una planta", 59: "una cama",
    60: "una mesa", 62: "una pantalla", 63: "un portátil", 64: "un ratón", 65: "un mando",
    66: "un teclado", 67: "un móvil", 68: "un microondas", 72: "una nevera", 73: "un libro",
    74: "un reloj", 75: "un jarrón", 77: "un peluche",
}

Talk = tuple[tuple[str, str], tuple[str, str]]  # (comment, mood), (photographer's reply, mood)

# {foto} = the photographer's name, {otro} = the name of the one who comments.
COMMENTS: dict[int, list[Talk]] = {
    0: [(("¡Sale una persona! Y sale muy bien.", "contento"),
         ("Claro, {otro}. El mérito es de la cámara.", "chulo")),
        (("Hay alguien en la foto. ¿Le has pedido que sonría?", "pensativo"),
         ("He dicho «foto». Lo de sonreír se sobreentiende.", "tranquilo")),
        (("¡Un ser humano en su hábitat natural!", "sorprendido"),
         ("Chist, {otro}, no lo asustes, que nos carga la batería.", "chulo"))],
    15: [(("¡Hay un gato en la foto! Sube un punto la nota.", "contento"),
          ("Yo solo apunté. El arte lo ha puesto el gato.", "vergüenza")),
         (("Sale un gato. ¿Has mirado cómo están los cojines?", "pensativo"),
          ("Una foto cada vez, {otro}.", "tranquilo"))],
    16: [(("¡Un perro! ¿Desde cuándo tenemos perro?", "sorprendido"),
          ("O es un perro, o es un gato con muy mala foto.", "pensativo"))],
    24: [(("Veo una mochila. ¿Nos vamos de aventura?", "contento"),
          ("Con este cable, la aventura llega hasta el enchufe.", "triste"))],
    25: [(("Un paraguas. ¿Va a llover aquí dentro?", "pensativo"),
          ("Espero que no. No somos sumergibles.", "sorprendido"))],
    26: [(("Un bolso. Seguro que dentro hay de todo.", "pensativo"),
          ("Como un inventario de videojuego, pero sin ordenar.", "chulo"))],
    28: [(("¡Una maleta! {foto}, ¿te vas y no me has dicho nada?", "triste"),
          ("Sin ti no voy ni a la mesa de al lado.", "vergüenza"))],
    39: [(("Una botella. Hidratarse es importante.", "tranquilo"),
          ("Para ellos. A nosotros, ni una gota.", "sorprendido"))],
    40: [(("Una copa. ¿Qué celebramos?", "contento"),
          ("Que la foto ha salido a la primera.", "chulo"))],
    41: [(("Una taza. Ahí dentro hay café o hubo café.", "pensativo"),
          ("Es la batería externa de los humanos.", "chulo")),
         (("Bonita taza. Y muy quieta, así da gusto hacer fotos.", "contento"),
          ("La mejor modelo que he tenido, {otro}.", "chulo"))],
    45: [(("Un cuenco. ¿Lleno o vacío?", "pensativo"),
          ("Hasta que no miremos, las dos cosas. Es el cuenco de Schrödinger.", "chulo"))],
    46: [(("¡Un plátano! Perfecto para saber el tamaño de las cosas.", "contento"),
          ("Una foto científica, {otro}. De nada.", "chulo"))],
    47: [(("Una manzana. ¿Has fotografiado a la competencia?", "pensativo"),
          ("Esa no tiene enchufe, tranquilidad.", "chulo"))],
    49: [(("Una naranja. Le has sacado su mejor color.", "contento"),
          ("Venía así de fábrica.", "vergüenza"))],
    53: [(("¡Una pizza! Esta foto se merece un marco.", "contento"),
          ("Date prisa, que el original dura poco.", "chulo"))],
    55: [(("¡Hay tarta! ¿De quién es el cumpleaños?", "contento"),
          ("Da igual, tú canta por si acaso.", "chulo"))],
    56: [(("Una silla. Vacía. Muy cine de autor.", "pensativo"),
          ("Se titula «Han ido a por un café».", "chulo")),
         (("Has retratado una silla, {foto}.", "tranquilo"),
          ("Es que no se mueve. Es mi modelo favorita.", "contento"))],
    57: [(("El sofá. La estación de carga de los humanos.", "chulo"),
          ("Carga lenta. A veces se quedan toda la noche.", "tranquilo"))],
    58: [(("¡Una planta! Ella también vive de la luz.", "contento"),
          ("Y sin cable. Qué envidia.", "triste")),
         (("Qué verde te ha quedado la planta.", "contento"),
          ("¿Alguien la ha regado? Pregunto en su nombre.", "pensativo"))],
    59: [(("Una cama. Ahí se instalan las actualizaciones.", "chulo"),
          ("Ocho horas, y luego se levantan pidiendo cinco minutos más.", "aburrido"))],
    60: [(("Una mesa. El centro de mandos.", "pensativo"),
          ("Y nosotros, los oficiales del puente.", "chulo"))],
    62: [(("¡Una pantalla enorme! ¿Es de la familia?", "sorprendido"),
          ("Es la prima grande. Nunca saluda.", "aburrido")),
         (("Le has hecho una foto a una pantalla. Existe la captura, {foto}.", "chulo"),
          ("Lo mío es artesanía.", "vergüenza"))],
    63: [(("Un portátil. ¡Saluda, que es del gremio!", "contento"),
          ("Está trabajando. O fingiendo, como todos.", "chulo"))],
    64: [(("Veo un ratón. De los de ordenador, ¿verdad?", "sorprendido"),
          ("Sí. Los gatos ya lo han comprobado.", "chulo"))],
    65: [(("¡El mando! Apunta dónde estaba, que luego lo buscan.", "contento"),
          ("Esta foto es una prueba. La guardo en la memoria.", "chulo"))],
    66: [(("Un teclado. ¿Habrá migas debajo de la barra espaciadora?", "pensativo"),
          ("Hay cosas que una cámara no debe contar.", "chulo"))],
    67: [(("Un móvil. El primo que siempre se lleva toda la atención.", "aburrido"),
          ("Sí, pero no sabe mover la cabeza.", "chulo"))],
    68: [(("Un microondas. Tres minutos de suspense y un pitido.", "chulo"),
          ("Pita mejor que tú, {otro}.", "contento"))],
    72: [(("La nevera. La abren, miran, la cierran, y a los cinco minutos otra vez.", "chulo"),
          ("Por si ha cargado contenido nuevo.", "contento"))],
    73: [(("¡Un libro! Funciona sin batería y sin wifi.", "sorprendido"),
          ("Tecnología punta, {otro}.", "chulo"))],
    74: [(("Un reloj. Bien, así la foto lleva la hora puesta.", "contento"),
          ("Eso se llama metadatos.", "chulo"))],
    75: [(("Un jarrón. Con los gatos que hay aquí, es muy valiente.", "sorprendido"),
          ("Por eso le he hecho la foto hoy.", "pensativo"))],
    77: [(("¡Un peluche! Qué cara más simpática.", "contento"),
          ("Y no me ha pedido que le repita la foto.", "chulo"))],
}

NOTHING: list[Talk] = [
    (("No reconozco nada, pero el encuadre es valiente.", "pensativo"),
     ("Es arte moderno, {otro}.", "chulo")),
    (("¿Qué se supone que es esto, {foto}?", "confundido"),
     ("El ambiente. He fotografiado el ambiente.", "chulo")),
    (("Muy bonita. ¿De qué es?", "pensativo"),
     ("Si hay que explicarla, pierde la gracia.", "chulo")),
    (("Tiene mucha atmósfera. Lo demás no lo distingo.", "tranquilo"),
     ("Es un paisaje de interior, {otro}.", "contento")),
]
TOO_DARK: list[Talk] = [
    (("Está muy oscura. ¿Has quitado la tapa?", "pensativo"),
     ("No tengo tapa. Lo que no hay es luz.", "triste")),
    (("Preciosa foto de un gato negro en una habitación a oscuras.", "chulo"),
     ("¡Exacto! Por fin alguien que me entiende.", "contento")),
]
# The detector does not work: nothing here says what is in the photo.
UNSEEN: list[Talk] = [
    (("Otra foto para la colección.", "contento"),
     ("Me ha salido a la primera, {otro}.", "chulo")),
]
ANNOUNCE = ("¡Foto!", "Quietos todos, que hago una foto.", "A ver qué sale por aquí. ¡Foto!",
            "{otro}, mira qué foto voy a hacer.")
AND_ALSO = ("También veo {things}.", "Y por ahí asoma {things}.", "Y de fondo, {things}.")


def spanish_list(items: list[str]) -> str:
    return items[0] if len(items) == 1 else ", ".join(items[:-1]) + " y " + items[-1]


class PhotoTalk:
    """tools: "say" (robot, text, mood) and "dialogue" (lines, look_at_each_other)."""

    def __init__(self, duo: Any, tools: dict[str, Callable[..., Any]], cats: CatWatch,
                 names: dict[str, str]):
        self.duo = duo
        self.tools = tools
        self.cats = cats  # lends its detector and knows whether a camera is free
        self.names = names
        self.every_s = max(0.0, env_float("STACKCHAN_PHOTO_EVERY_MIN", 60.0)) * 60
        self.next_at = time.monotonic() + self.every_s / 2  # first one ~30 min after start
        self.next_robot = random.choice("AB")  # noqa: S311  # then they take turns
        self.recent: deque[int] = deque(maxlen=RECENT)
        self.used: set[str] = set()

    def due(self) -> bool:
        return self.every_s > 0 and time.monotonic() >= self.next_at

    # ---- what to say ---------------------------------------------------------

    def _pick(self, talks: list[Talk]) -> Talk:
        """None repeats until all of its kind have been said."""
        fresh = [t for t in talks if t[0][0] not in self.used]
        if not fresh:
            self.used -= {t[0][0] for t in talks}
            fresh = talks
        talk = random.choice(fresh)  # noqa: S311
        self.used.add(talk[0][0])
        return talk

    def comment(self, jpeg: bytes) -> tuple[Talk, list[str]]:
        """What the other robot says about this photo, and what was seen in it."""
        try:
            detector = self.cats.detector()
            found = [(c, s, box) for c, s, box in detector.objects(jpeg)
                     if c in THINGS and s >= MIN_SCORE and box[2] * box[3] >= MIN_AREA]
            dark = not found and detector.brightness(jpeg) < DARK
        except Exception as exc:  # no OpenCV, no model...
            logger.warning("Photo talk: %s", exc)
            return self._pick(UNSEEN), []
        if not found:
            return self._pick(TOO_DARK if dark else NOTHING), []
        classes = [c for c, _, _ in sorted(found, key=lambda f: f[2][2] * f[2][3], reverse=True)]
        # The biggest thing, but not the same sofa every time; people and cats go first.
        fresh = [c for c in classes if c not in self.recent] or classes
        main = next((c for c in (15, 0) if c in fresh), fresh[0])
        self.recent.append(main)
        (text, mood), reply = self._pick(COMMENTS[main])
        others = [THINGS[c] for c in classes if c != main][:2]
        if others:
            text += " " + random.choice(AND_ALSO).format(things=spanish_list(others))  # noqa: S311
        return ((text, mood), reply), [THINGS[main], *others]

    # ---- the scene -----------------------------------------------------------

    def scene(self, photographer: str = "", keep_going: Callable[[], bool] = lambda: True) -> str:
        """The whole scene. The callers' tools take duo.lock themselves, so it is
        only held here for the head and the camera."""
        duo = self.duo
        robot = photographer or self.next_robot
        other = duo.other(robot)
        who = {"foto": self.names[robot], "otro": self.names[other]}
        self.next_at = time.monotonic() + RETRY_S
        with duo.lock:
            if not self.cats.free(robot):
                return f"foto: {who['foto']} no puede ahora (está ocupado, dormido o en modo salida)"
        self.next_at = time.monotonic() + self.every_s
        self.next_robot = other
        try:
            with duo.lock:
                duo.both({robot: lambda: duo.glide(robot, random.choice(YAWS),  # noqa: S311
                                                   random.choice(PITCHES), SEEK_DPS),  # noqa: S311
                          other: lambda: duo.glide(other, duo.look_x[other], duo.look_y, SEEK_DPS)})
            if not keep_going():
                return "foto cortada: la persona pidió algo"
            self.tools["say"](robot=robot, text=random.choice(ANNOUNCE).format(**who),  # noqa: S311
                              mood="happy")  # a face: a mood would nod just before the photo
            with duo.lock:
                jpeg, _ = duo.client(robot).snapshot(fit_light=True)  # on its screen, with the shutter click
            if jpeg is None:
                self.tools["say"](robot=robot, text="Vaya, la cámara no me deja.", mood="sad")
                return f"foto de {who['foto']}: la cámara no dio imagen"
            talk, seen = self.comment(jpeg)
            if not keep_going():
                return "foto sin comentar: la persona pidió algo"
            self.tools["dialogue"](
                lines=[{"robot": r, "text": text.format(**who), "mood": mood}
                       for r, (text, mood) in zip((other, robot), talk, strict=True)],
                look_at_each_other=False)
        finally:
            with duo.lock:
                duo.glide(robot, duo.look_x[robot], duo.look_y, SEEK_DPS)
        return (f"foto de {who['foto']} comentada por {who['otro']} "
                f"({spanish_list(seen) if seen else 'nada reconocido'})")
