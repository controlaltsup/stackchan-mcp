#include <Arduino.h>
#include "guide_page.h"

// Spanish usage guide served at GET /ayuda (see guide_page.h). Same look as
// /status (light/dark). Keep it in step with the Claude Doc "Guía de uso de
// los Stack-chan" when tools or gestures change.
const char GUIDE_PAGE_HTML[] PROGMEM = R"HTML(<!doctype html>
<html lang="es"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Stack-chan: guía de uso</title>
<style>
:root{--bg:#f6f7f9;--card:#fff;--fg:#1d2228;--mute:#6a7380;--line:#e3e6ea;--acc:#2f6fdf}
@media (prefers-color-scheme:dark){:root{--bg:#121417;--card:#1c1f24;--fg:#e7e9ec;--mute:#9aa3ae;--line:#2c3138;--acc:#7aa7ff}}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font:14px/1.5 system-ui,-apple-system,Segoe UI,Roboto,sans-serif}
header{display:flex;flex-wrap:wrap;gap:8px;align-items:center;justify-content:space-between;padding:14px 16px}
h1{font-size:18px;margin:0}
nav{display:flex;flex-wrap:wrap;gap:6px;padding:0 16px 12px}
a{color:var(--acc)}nav a,.btn{background:var(--card);border:1px solid var(--line);border-radius:8px;padding:5px 10px;text-decoration:none;font-size:13px}
.btn{background:var(--acc);color:#fff;border:0}
main{padding:0 16px 24px;max-width:980px}
section{background:var(--card);border:1px solid var(--line);border-radius:10px;padding:12px 14px;margin-bottom:12px}
h2{font-size:15px;margin:0 0 8px}h3{font-size:13px;margin:14px 0 6px;color:var(--mute);text-transform:uppercase;letter-spacing:.04em}
p{margin:6px 0}
table{width:100%;border-collapse:collapse;margin:4px 0}
th,td{padding:5px 6px;vertical-align:top;text-align:left;border-top:1px solid var(--line)}
th{color:var(--mute);font-weight:600;font-size:12px;border-top:0}
code,pre{font:12px/1.4 ui-monospace,Consolas,monospace}
code{background:var(--bg);border-radius:4px;padding:1px 4px}
pre{background:var(--bg);border:1px solid var(--line);border-radius:8px;padding:8px 10px;overflow-x:auto;margin:6px 0}
tr.me td{font-weight:600}
small{color:var(--mute)}
</style></head><body>
<header><h1>Stack-chan: guía de uso</h1><a class="btn" href="/status">Volver a /status</a></header>
<nav><a href="#robots">Robots</a><a href="#toques">Toques</a><a href="#botones">Botones</a><a href="#noche">Noche</a><a href="#alarmas">Alarmas</a><a href="#botones-status">Botones en /status</a><a href="#voz">Voz</a><a href="#web">Páginas web</a><a href="#ps">PowerShell</a><a href="#uno">Claude: un robot</a><a href="#duo">Claude: los dos</a><a href="#radio">Radio</a></nav>
<main>

<section id="robots"><h2>Los dos robots</h2>
<table><tr><th>Robot</th><th>Letra</th><th>IP</th><th>Voz</th></tr>
<tr data-ip="192.168.1.235"><td>Claude</td><td>A</td><td><a href="http://192.168.1.235/status">192.168.1.235</a></td><td>Hombre (Álvaro)</td></tr>
<tr data-ip="192.168.1.243"><td>Claudia</td><td>B</td><td><a href="http://192.168.1.243/status">192.168.1.243</a></td><td>Mujer (Elvira)</td></tr></table>
<p id="yo"></p>
<p>Las herramientas de un solo robot (<code>stackchan_…</code> sin <code>duo</code>) van siempre a Claude (A). Para Claudia o para los dos, las de <code>stackchan_duo_…</code>. Al pedir cosas vale decir «Claude» o «A», «Claudia» o «B», o «los dos».</p>
</section>

<section><h2>Parte 1. Lo que haces tú, sin pedírselo a Claude</h2>

<h3 id="toques">Tocar y mover el robot</h3>
<p>Funciona siempre, aunque el PC esté apagado.</p>
<table><tr><th>Qué haces</th><th>Qué hace el robot</th></tr>
<tr><td>Toque corto en la parte de delante de la cabeza</td><td>Cara feliz un momento</td></tr>
<tr><td>Toque corto en el centro</td><td>Cara tímida</td></tr>
<tr><td>Toque corto en la parte de atrás</td><td>Cara pícara</td></tr>
<tr><td>Toque corto mientras suena música de la SD</td><td>Para la música</td></tr>
<tr><td>Doble toque o pulsación larga en la cabeza</td><td>Empieza a grabar lo que dices (para las órdenes de voz sin decir el nombre)</td></tr>
<tr><td>Acariciar: deslizar el dedo adelante y atrás varias veces</td><td>Cara feliz, mueve la cabeza y avisa al PC</td></tr>
<tr><td>Levantar el robot</td><td>Cara feliz unos 2,5 s</td></tr>
<tr><td>Inclinarlo más de 30°</td><td>Cara de mareo hasta que lo pongas recto</td></tr>
<tr><td>Agitar el robot</td><td>Cara de enfado unos 3 s (si suena una alarma, la para)</td></tr>
<tr><td>Tocar la cabeza o la pantalla mientras suena una alarma</td><td>Para la alarma (ese toque no cuenta como toque normal)</td></tr>
<tr><td>30 s sin usarlo</td><td>Mueve la cabeza solo, despacito. Cuánto y cada cuánto se ajusta con <code>stackchan_duo_standby</code> (quieto, tranquilo, normal, animado)</td></tr>
<tr><td>1 min sin usarlo</td><td>Cara dormida; los LEDs se apagan y vuelven al hablar o tocar</td></tr>
<tr><td>5 min sin usarlo</td><td>Mira al frente y se queda quieto. Un toque o una orden lo despierta</td></tr>
<tr><td>Modo dormir (se lo pides a Claude)</td><td>Pantalla y LEDs apagados. Un toque en la cabeza lo despierta</td></tr>
<tr><td>Mano delante del sensor de gestos, o tarjeta NFC</td><td>No cambia la pantalla; queda en /status («Avisos») y Claude lo puede leer</td></tr>
</table>
<p><small>En diálogos y en el modo automático hace como mucho un gesto de cabeza cada 20 s. Al arrancar saluda con un sonido corto y un arcoíris de LEDs (sin sonido de 23 a 8).</small></p>

<h3 id="noche">De noche (23:00 a 8:00)</h3>
<p>Con la hora de internet (NTP, hora de España). Tras 1 min sin usarlo entra en <b>modo noche</b>: cara dormida, pantalla muy tenue, no mueve la cabeza solo y los LEDs solo avisan de batería baja o de un error. No suena el saludo al arrancar ni los pitidos de las alarmas (la tarjeta sí sale). Si lo tocas o le pides algo se despierta como siempre y vuelve al modo noche al rato.</p>
<p>De día, si el <b>brillo automático</b> está encendido, la pantalla baja sola cuando hay poca luz (sensor de luz de la CoreS3). Nunca sube por encima del brillo que hayas guardado.</p>

<h3 id="alarmas">Recordatorios y pomodoro</h3>
<p>Se crean pidiéndoselo a Claude y se guardan en el robot, así que suenan aunque el PC esté apagado (al reiniciar el robot se borran). Cuando toca sale una tarjeta con el texto, pita cada pocos segundos y los LEDs se ponen naranjas, hasta 2 min. Para pararla: toca la cabeza o la pantalla, o agita el robot. Si suena estando dormido, vuelve a dormirse al pararla. De 23 a 8 no pita: solo la tarjeta y una luz tenue.</p>
<p>El pomodoro alterna trabajo y descanso (25 y 5 min si no dices otra cosa). Debajo de la cara se ve la cuenta atrás, por ejemplo «Trabajo 1/4  24:59», y suena una alarma en cada cambio.</p>
<p>Si los <b>subtítulos</b> están encendidos, debajo de la cara aparece escrito lo que dice, en trozos cortos. Vienen apagados.</p>

<h3 id="botones">Botones</h3>
<table><tr><th>Botón</th><th>Para qué</th></tr>
<tr><td>RST (junto a la microSD), pulsación corta</td><td>Reinicia el robot</td></tr>
<tr><td>RST mantenido 3 s, hasta el LED verde</td><td>Modo descarga, por si pio no consigue grabar</td></tr></table>
<p>Si no encuentra el Wi-Fi, crea la red abierta <b>StackChan-Setup</b>: conéctate con el móvil y abre <code>http://192.168.4.1</code>.</p>

<h3 id="botones-status">Botones en /status (sin pedírselo a Claude)</h3>
<p>En <a href="/status">/status</a> hay una sección <b>Acciones</b> que funciona solo con el robot, sin Claude: cabeza, caras, luces, dormir y despertar, mensaje en pantalla, recordatorio y parar alarma, pomodoro, reposo, brillo automático o fijo (con deslizador), subtítulos, música de la SD y hacer una foto.</p>
<p>La tarjeta <b>Radio</b> muestra la emisora y el volumen, o «apagada». Cada robot controla su propia radio. Botones: ▶ encender (vuelve a la última emisora), ⏹ apagar, ⏮ / ⏭ emisora anterior o siguiente, − / + volumen (de 10 en 10, entre 5 y 100) y un desplegable para elegir emisora. Necesita Claude Desktop abierto en el PC, que recoge el botón en 1 s; si no lo está, pone «PC desconectado (abre Claude Desktop)» y el botón pulsado se descarta a los 10 s.</p>
<p><b>Emisoras propias:</b> en la misma tarjeta escribe un nombre y una dirección http(s) (MP3, AAC o .m3u8). «▶ Probar» la pone sin guardarla. «➕ Guardar» la prueba unos 6 a 10 s y, si suena, la añade a la lista y la pone (máximo 8 propias). «🗑 Quitar» aparece al elegir una emisora propia en el desplegable. Debajo sale el resultado («añadida», «no suena: …»). Se guardan en el PC (<code>%USERPROFILE%\.stackchan\radio_emisoras.json</code>) y valen para los dos robots.</p>

<h3 id="voz">Órdenes de voz (las entiende el PC)</h3>
<p>Solo con Claude Desktop abierto y el modo automático encendido, y nunca de 23:00 a 8:00. Dos formas:</p>
<p>1. El nombre al principio: «Oye Claude, baila», «Claudia, cuéntame un chiste», «Chicos, hablad entre vosotros». Empezar con «Oye» ayuda, porque el micro a veces se come la primera palabra.<br>
2. Doble toque o pulsación larga en la cabeza y luego la orden, sin nombre.</p>
<p>Si solo dices el nombre, contesta «¿Sí? Dime.» y tienes unos 12 s. Una frase corta que es solo una orden («¡Baila!») también vale.</p>
<table><tr><th>Orden</th><th>Ejemplo</th><th>Qué pasa</th></tr>
<tr><td>Bailar</td><td>«Oye Claude, baila»</td><td>Baile</td></tr>
<tr><td>Foto</td><td>«Claudia, hazme una foto»</td><td>Foto guardada en <code>stackchan-mcp\fotos</code></td></tr>
<tr><td>Chiste</td><td>«Claude, cuéntame un chiste»</td><td>Chiste friki</td></tr>
<tr><td>Noticia</td><td>«Chicos, ¿alguna noticia?»</td><td>Titular de El País</td></tr>
<tr><td>Charla</td><td>«Chicos, hablad entre vosotros»</td><td>Diálogo entre los dos</td></tr>
<tr><td>Mirarse</td><td>«Chicos, miraos»</td><td>Se miran</td></tr>
<tr><td>Mírame</td><td>«Claude, mírame»</td><td>Gira hacia ti</td></tr>
<tr><td>Hora</td><td>«Claudia, ¿qué hora es?»</td><td>Dice la hora</td></tr>
<tr><td>Temperatura</td><td>«Claude, ¿qué temperatura hace?»</td><td>Temperatura y humedad</td></tr>
<tr><td>Luz</td><td>«Claudia, luz azul» / «Claude, apaga la luz»</td><td>LEDs: rojo, verde, azul, amarillo, naranja, morado, rosa, cian, blanco, cálido</td></tr>
<tr><td>Volumen</td><td>«Claude, sube el volumen» / «baja el volumen»</td><td>De 20 % en 20 %</td></tr>
<tr><td>Silencio</td><td>«Chicos, silencio»</td><td>Pausa el modo automático 60 min</td></tr>
<tr><td>Despertar</td><td>«Chicos, despertad»</td><td>Quita la pausa</td></tr>
<tr><td>Saludo</td><td>«Hola, Claudia»</td><td>Te saluda</td></tr></table>
<p><small>Lo que han oído queda en <code>C:\Users\David\stackchan-mcp\voz.log</code>.</small></p>

<h3 id="web">Páginas web del robot</h3>
<p>Cambia la IP según el robot (.235 Claude, .243 Claudia). Los enlaces abren las de este robot.</p>
<table><tr><th>Dirección</th><th>Qué muestra</th></tr>
<tr><td><a href="/status">/status</a></td><td>Estado: ambiente, avisos, gráfica de 24 h, modos (noche, reposo, brillo, recordatorios, pomodoro), servos, batería, Wi-Fi, última foto</td></tr>
<tr><td><a href="/status.json">/status.json</a></td><td>Lo mismo en datos</td></tr>
<tr><td><a href="/env">/env</a> y <a href="/env/history">/env/history</a></td><td>Temperatura, humedad y presión, ahora y en 24 h</td></tr>
<tr><td><a href="/brightness">/brightness</a></td><td>Brillo de pantalla y LEDs, brillo automático, luz que ve el sensor y si está en modo noche</td></tr>
<tr><td><a href="/standby">/standby</a></td><td>Cómo se mueve en reposo</td></tr>
<tr><td><a href="/reminders">/reminders</a> y <a href="/pomodoro">/pomodoro</a></td><td>Recordatorios pendientes y pomodoro</td></tr>
<tr><td><a href="/subtitles">/subtitles</a></td><td>Si los subtítulos están encendidos</td></tr>
<tr><td><a href="/camera/tune">/camera/tune</a></td><td>Contraste y exposición de la cámara</td></tr>
<tr><td><a href="/radio/state">/radio/state</a></td><td>Qué emisora suena y a qué volumen</td></tr>
<tr><td><a href="/sleep">/sleep</a></td><td>Si está dormido</td></tr>
<tr><td><a href="/face">/face</a></td><td>Cara puesta</td></tr>
<tr><td><a href="/sd/list">/sd/list</a> y <a href="/sd/status">/sd/status</a></td><td>Archivos y estado de la microSD</td></tr>
<tr><td><a href="/servo/status">/servo/status</a>, <a href="/touch/status">/touch/status</a>, <a href="/playback/status">/playback/status</a></td><td>Cabeza, sensor de toque y audio</td></tr>
<tr><td><a href="/units/events">/units/events</a></td><td>Últimos gestos y tarjetas NFC</td></tr>
<tr><td><a href="/ayuda">/ayuda</a></td><td>Esta guía</td></tr></table>

<h3 id="ps">Comandos de PowerShell en el PC</h3>
<p>Grabar el firmware «Claude» (rama dos-robots). Con los dos robots por USB, pon el puerto de cada uno:</p>
<pre>cd C:\Users\David\stackchan-mcp\firmware
pio run -e m5stack-cores3 -t upload --upload-port COM5</pre>
<p>Solo compilar:</p><pre>pio run -e m5stack-cores3</pre>
<p>Ver los mensajes del robot por USB (salir con Ctrl+C):</p><pre>pio device monitor -b 115200</pre>
<p>Seguir en directo lo que oyen los robots:</p><pre>Get-Content C:\Users\David\stackchan-mcp\voz.log -Tail 30 -Wait</pre>
<p>Comprobar si un robot responde y abrir su página:</p>
<pre>Invoke-RestMethod http://192.168.1.235/status.json
Start-Process http://192.168.1.243/status</pre>
<p>Escribir un mensaje en la pantalla sin pasar por Claude:</p>
<pre>Invoke-RestMethod -Method Post http://192.168.1.235/message -ContentType 'application/json; charset=utf-8' -Body '{"title":"Aviso","text":"La cena está lista","seconds":10}'</pre>
<p>Parar una alarma desde el PC:</p><pre>Invoke-RestMethod -Method Post http://192.168.1.235/reminders/stop</pre>
<p><small>El firmware «voz» (ESP-SR, «Hi ESP», órdenes en inglés) está en la rama esp-sr; mira <code>docs/esp-sr-voice-commands.md</code> en esa rama. Los cambios se suben con GitHub Desktop.</small></p>
</section>

<section id="uno"><h2>Parte 2. Pidiéndoselo a Claude: un solo robot (Claude, el A)</h2>
<p>Escribe en Claude Desktop con frases normales. Para que hable en castellano, añade «en español».</p>
<table><tr><th>Herramienta</th><th>Para qué</th><th>Frase de ejemplo</th></tr>
<tr><td><code>stackchan_say</code></td><td>Hablar</td><td>«Haz que Stack-chan diga en español: buenos días»</td></tr>
<tr><td><code>stackchan_listen</code></td><td>Escuchar y pasarlo a texto</td><td>«Escucha lo que te digo por el robot, en español»</td></tr>
<tr><td><code>stackchan_move</code></td><td>Mover la cabeza (giro -128 a 128, inclinación 10 a 80)</td><td>«Gira la cabeza de Stack-chan 40 grados a la derecha»</td></tr>
<tr><td><code>stackchan_nod</code></td><td>Asentir</td><td>«Que Stack-chan diga que sí con la cabeza»</td></tr>
<tr><td><code>stackchan_shake</code></td><td>Negar</td><td>«Que Stack-chan niegue con la cabeza»</td></tr>
<tr><td><code>stackchan_home</code></td><td>Cabeza al centro</td><td>«Pon la cabeza de Stack-chan recta»</td></tr>
<tr><td><code>stackchan_face</code></td><td>Cara: calm, thinking, happy, sleepy, shy, smug, pouty, sad, dizzy</td><td>«Ponle a Stack-chan cara de vergüenza»</td></tr>
<tr><td><code>stackchan_led</code></td><td>Color de los 12 LEDs (todos o uno, 0 a 11)</td><td>«Pon los LEDs de Stack-chan en morado»</td></tr>
<tr><td><code>stackchan_sleep</code></td><td>Dormir o despertar</td><td>«Duerme a Stack-chan» / «Despiértalo»</td></tr>
<tr><td><code>stackchan_see</code></td><td>Foto que Claude ve</td><td>«¿Qué ve Stack-chan ahora?»</td></tr>
<tr><td><code>stackchan_sense</code></td><td>Temperatura, humedad, presión y aire</td><td>«¿Qué temperatura hace junto al robot?»</td></tr>
<tr><td><code>stackchan_unit_events</code></td><td>Gestos y tarjetas NFC vistos</td><td>«¿Qué gestos o tarjetas ha detectado Stack-chan?»</td></tr>
<tr><td><code>stackchan_sd_list</code></td><td>Archivos de la microSD</td><td>«¿Qué hay en la tarjeta SD del robot?»</td></tr>
<tr><td><code>stackchan_sd_show</code></td><td>Mostrar la SD en pantalla 10 s</td><td>«Enseña en la pantalla lo que hay en la SD»</td></tr>
<tr><td><code>stackchan_sd_play</code></td><td>Poner un MP3, una grabación o una carpeta</td><td>«Pon la música de la carpeta /music»</td></tr>
<tr><td><code>stackchan_sd_next</code></td><td>Siguiente canción</td><td>«Pasa a la siguiente canción»</td></tr>
<tr><td><code>stackchan_sd_stop</code></td><td>Parar la música</td><td>«Para la música»</td></tr>
<tr><td><code>stackchan_sd_volume</code></td><td>Volumen de la música (0 a 255)</td><td>«Sube un poco la música»</td></tr>
<tr><td><code>stackchan_voice_inbox</code></td><td>Mensajes de voz que le has dejado</td><td>«¿Tengo mensajes de voz en el robot?»</td></tr>
<tr><td><code>stackchan_voice_inbox_clear</code></td><td>Borrarlos</td><td>«Borra los mensajes de voz del robot»</td></tr>
<tr><td><code>stackchan_status</code></td><td>Estado del robot</td><td>«¿Cómo está Stack-chan?»</td></tr>
<tr><td><code>stackchan_playback_status</code></td><td>Si suena algo</td><td>«¿Está hablando o sonando algo el robot?»</td></tr>
<tr><td><code>stackchan_health</code></td><td>Revisión de configuración y conexión</td><td>«Haz una revisión de salud del robot»</td></tr>
<tr><td><code>stackchan_config_summary</code></td><td>Configuración (sin claves)</td><td>«Enséñame la configuración del servidor del robot»</td></tr>
<tr><td><code>stackchan_booth_mode</code></td><td>Modo salida: apaga del todo el micro</td><td>«Activa el modo salida» / «¿Está en modo salida?»</td></tr>
</table></section>

<section id="duo"><h2>Parte 2. Pidiéndoselo a Claude: los dos robots</h2>
<p>Hablan siempre en castellano, cada uno con su voz.</p>
<table><tr><th>Herramienta</th><th>Para qué</th><th>Frase de ejemplo</th></tr>
<tr><td><code>stackchan_duo_status</code></td><td>Ver si los dos responden</td><td>«¿Están conectados Claude y Claudia?»</td></tr>
<tr><td><code>stackchan_duo_say</code></td><td>Que hable uno, con un tono (contento, enfadado, pensativo, vergüenza, triste, chulo, aburrido, mareado, tranquilo, sorprendido…)</td><td>«Que Claudia diga, contenta, que hoy es viernes»</td></tr>
<tr><td><code>stackchan_duo_dialogue</code></td><td>Diálogo por turnos (hasta 30 frases); se miran y la cara sigue el tono</td><td>«Haz que Claude y Claudia discutan si la pizza lleva piña»</td></tr>
<tr><td><code>stackchan_duo_look</code></td><td>Mirarse, al frente, darse la espalda, mismo lado, arriba, abajo</td><td>«Que se den la espalda, como ofendidos»</td></tr>
<tr><td><code>stackchan_duo_move</code></td><td>Mover la cabeza de uno o de los dos</td><td>«Inclina la cabeza de Claudia hacia arriba»</td></tr>
<tr><td><code>stackchan_duo_pose</code></td><td>Caras y LEDs de los dos a la vez</td><td>«Pon a Claude cara de chulo en verde y a Claudia tímida en rosa»</td></tr>
<tr><td><code>stackchan_duo_gesture</code></td><td>Asentir, negar o centro, a la vez o en eco</td><td>«Que asientan, primero Claude y luego Claudia»</td></tr>
<tr><td><code>stackchan_duo_dance</code></td><td>Baile: espejo, igual, ola, turnos, o largas: vals, disco, canon, duelo, marea</td><td>«Que bailen el vals»</td></tr>
<tr><td><code>stackchan_duo_photo</code></td><td>Uno hace una foto y el otro reacciona</td><td>«Que Claudia haga una foto y Claude la comente»</td></tr>
<tr><td><code>stackchan_duo_chain</code></td><td>Efectos en cadena: pingpong, luces, contagio, susto, eco</td><td>«Haz el efecto susto empezando por Claudia»</td></tr>
<tr><td><code>stackchan_duo_sound</code></td><td>Pitidos: ping, pong, subida, bajada, susto, flash, ta-da</td><td>«Que los dos hagan ta-da»</td></tr>
<tr><td><code>stackchan_duo_brightness</code></td><td>Brillo de pantalla (0 a 255) y LEDs (0 a 100 %); brillo automático con el sensor de luz; se guarda</td><td>«Baja un 20 % el brillo de los dos» / «Apaga el brillo automático de Claudia»</td></tr>
<tr><td><code>stackchan_duo_message</code></td><td>Mensaje escrito en la pantalla, sin hablar (1 a 60 s)</td><td>«Pon en la pantalla de Claude: la cena está lista»</td></tr>
<tr><td><code>stackchan_duo_subtitles</code></td><td>Subtítulos de lo que dicen; se guarda (vienen apagados)</td><td>«Enciende los subtítulos de los dos»</td></tr>
<tr><td><code>stackchan_duo_standby</code></td><td>Movimiento en reposo: quieto, tranquilo, normal, animado; ritmo lento, normal, rápido; se guarda</td><td>«Pon a Claudia tranquila y lenta en reposo»</td></tr>
<tr><td><code>stackchan_duo_reminder</code></td><td>Recordatorios: crear (en N minutos o a una hora), ver, borrar, parar la alarma</td><td>«Recuérdame en 20 minutos sacar la ropa» / «Recuérdame a las 18:30 regar las plantas»</td></tr>
<tr><td><code>stackchan_duo_pomodoro</code></td><td>Pomodoro: empezar (trabajo, descanso, ciclos), parar, ver cómo va</td><td>«Empieza un pomodoro de 25 y 5 en Claude» / «¿Cuánto queda del pomodoro?»</td></tr>
<tr><td><code>stackchan_duo_camera</code></td><td>Contraste y exposición de la cámara, de -2 a 2 (0 = normal); se guarda</td><td>«Sube un poco el contraste de la cámara de Claudia»</td></tr>
<tr><td><code>stackchan_duo_follow</code></td><td>Seguir tu cara con la cabeza, suave (5 a 270 s); para sola tras 30 s sin verte. Necesita OpenCV en el PC</td><td>«Claude, sígueme con la mirada un minuto»</td></tr>
<tr><td><code>stackchan_duo_volume</code></td><td>Volumen de su voz (20 a 200 %, 100 = normal)</td><td>«Sube el volumen de Claudia a 140»</td></tr>
<tr><td><code>stackchan_duo_sleep</code></td><td>Dormir o despertar uno o los dos</td><td>«Duerme a los dos robots» / «Despierta a Claudia»</td></tr>
<tr><td><code>stackchan_duo_autopilot</code></td><td>Modo automático: escenas solas cada 1 a 3 min si nadie los usa (en silencio de 23 a 8)</td><td>«Apaga el modo automático» / «¿Cómo va el modo automático?»</td></tr>
<tr><td><code>stackchan_duo_ir_test</code></td><td>Prueba de infrarrojos (ahora no funciona: IR apagado)</td><td>«Haz la prueba de infrarrojos»</td></tr>
<tr><td><code>stackchan_duo_find</code></td><td>Buscarse con infrarrojos (ahora no funciona: IR apagado)</td><td>«Que Claude y Claudia se busquen»</td></tr>
</table></section>

<section id="radio"><h2>Radio web (pidiéndoselo a Claude)</h2>
<p>La descodifica el PC y la manda al robot, así que necesita Claude Desktop abierto. Herramienta <code>stackchan_radio</code>: poner, parar, volumen, qué suena, lista de emisoras y prueba de emisoras.</p>
<table><tr><th>Emisora</th><th>Nombre para pedirla</th></tr>
<tr><td>Kiss FM</td><td>kiss</td></tr>
<tr><td>Rock FM</td><td>rockfm</td></tr>
<tr><td>FM Radio (Zeno)</td><td>zeno</td></tr>
<tr><td>LOS40</td><td>los40</td></tr>
<tr><td>LOS40 Classic</td><td>los40classic</td></tr>
<tr><td>Radio 3 (RNE)</td><td>radio3</td></tr></table>
<p>También vale cualquier dirección http(s) de una emisora (MP3, AAC o .m3u8). Robot: Claude, Claudia o los dos. Volumen 5 a 100 (60 si no dices nada); solo cambia la radio, la voz va aparte.</p>
<p>Ejemplos: «Pon Rock FM en Claude», «Pon Radio 3 en los dos robots a volumen 40», «Baja la radio a 30», «¿Qué suena?», «Para la radio», «Comprueba las emisoras». Para emisoras propias: «Añade a la radio esta emisora: &lt;dirección&gt;, se llama X» y «Quita la emisora X». También se maneja con la fila <b>Radio</b> de <a href="/status">/status</a>.</p>
<p><small>Si el robot habla o escucha, la radio se pausa sola y vuelve unos 6 s después. Mientras suena, el micro no oye (las órdenes de voz esperan), el modo automático no hace escenas y las fotos pueden dar «ocupado». Altavoz mono y pequeño (24 kHz). Kiss FM tarda unos 5 s en empezar y suena peor (56 kbps).</small></p>
</section>

</main>
<script>
(function(){
  var h=location.hostname, rows=document.querySelectorAll('tr[data-ip]');
  for(var i=0;i<rows.length;i++){
    if(rows[i].getAttribute('data-ip')===h){
      rows[i].className='me';
      document.getElementById('yo').textContent='Estás viendo la guía desde '+rows[i].cells[0].textContent+'.';
    }
  }
})();
</script>
</body></html>)HTML";
