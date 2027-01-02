#include <Arduino.h>
#include "guide_page.h"

// Spanish usage guide served at GET /ayuda (see guide_page.h). Same look as
// /status (light/dark). Keep it in step with the Claude Doc "Guía de uso de
// los Stack-chan" when tools or gestures change.
const char GUIDE_PAGE_HTML[] PROGMEM = R"HTML(<!doctype html>
<html lang="es"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Stack-chan: guía de uso</title>
<script>try{const t=localStorage.getItem('scTheme');if(t)document.documentElement.dataset.theme=t;}catch(e){}</script>
<style>
:root{--bg:#f3f5f8;--card:#fff;--card2:#f8f9fb;--fg:#17202b;--mute:#647081;--line:#e2e6ec;--ok:#1a8a4a;--bad:#c63b2e;--acc:#2563eb;--acc2:#1d4ed8;--btn:#eef2f8;--btnfg:#1f2a37;--r:12px;--sh:0 1px 2px rgba(16,24,40,.05),0 1px 3px rgba(16,24,40,.08);--font:system-ui,-apple-system,"Segoe UI",Roboto,sans-serif;--mono:ui-monospace,"Cascadia Mono",Consolas,monospace}
@media (prefers-color-scheme:dark){:root:not([data-theme=retro]){--bg:#0f1216;--card:#171b21;--card2:#1c2128;--fg:#e8ebef;--mute:#98a2ae;--line:#2a3038;--ok:#3cc47a;--bad:#ef6b5b;--acc:#6d9bff;--acc2:#8cb0ff;--btn:#232a33;--btnfg:#e8ebef;--sh:none}}
*{box-sizing:border-box}html,body{margin:0}body{background:var(--bg);color:var(--fg);font:14px/1.5 var(--font)}
header{position:sticky;top:0;z-index:5;display:flex;flex-wrap:wrap;gap:10px;align-items:center;justify-content:space-between;padding:12px 20px;background:var(--card);border-bottom:1px solid var(--line);box-shadow:var(--sh)}
h1{font-size:17px;margin:0;letter-spacing:.01em}h1:before{content:"";display:inline-block;width:10px;height:10px;border-radius:50%;background:var(--ok);margin-right:8px;vertical-align:1px}
#st{color:var(--mute);font-size:12px;font-family:var(--mono)}.hd{display:flex;gap:10px;align-items:center}.hd a{color:var(--acc);text-decoration:none;font-weight:600}
main{display:grid;gap:14px;padding:0 20px 28px;grid-template-columns:repeat(auto-fill,minmax(290px,1fr))}
section{background:var(--card);border:1px solid var(--line);border-radius:var(--r);padding:14px 16px;box-shadow:var(--sh)}
h2{font-size:11px;margin:0 0 10px;padding-bottom:8px;border-bottom:1px solid var(--line);color:var(--mute);text-transform:uppercase;letter-spacing:.08em;font-weight:700}
table{width:100%;border-collapse:collapse}td{padding:4px 0;vertical-align:top;border-bottom:1px dashed var(--line)}tr:last-child td{border-bottom:0}td:first-child{color:var(--mute);width:42%;padding-right:10px;font-size:13px}
td:last-child{word-break:break-word;font-variant-numeric:tabular-nums}.ok{color:var(--ok);font-weight:600}.bad{color:var(--bad);font-weight:600}
.sw{display:inline-block;width:12px;height:12px;border-radius:3px;border:1px solid var(--line);vertical-align:-1px;margin-right:6px}
button{background:var(--btn);color:var(--btnfg);border:1px solid var(--line);border-radius:8px;padding:6px 11px;font:inherit;font-size:13px;cursor:pointer;transition:background .15s,border-color .15s}button:hover{border-color:var(--acc)}button:disabled{opacity:.45;cursor:default}
#rs,#abrb,#amsgb,#aremb,#rplay,#radd,#aph{background:var(--acc);color:#fff;border-color:transparent}#rs:hover,#abrb:hover,#amsgb:hover,#aremb:hover,#rplay:hover,#radd:hover,#aph:hover{background:var(--acc2)}
button[data-p="/led"]{color:#fff;border-color:transparent;text-shadow:0 1px 1px rgba(0,0,0,.3)}
code{font-size:12px;font-family:var(--mono)}small{color:var(--mute)}
select,input{font:inherit;font-size:13px;padding:5px 8px;border:1px solid var(--line);border-radius:8px;background:var(--card2);color:var(--fg)}input:focus,select:focus{outline:2px solid var(--acc);outline-offset:-1px}
#acc{margin:16px 20px 14px}#acc>h2{font-size:12px}
.ag{display:grid;gap:12px;grid-template-columns:repeat(auto-fill,minmax(330px,1fr))}
.ac{background:var(--card2);border:1px solid var(--line);border-radius:10px;padding:10px 12px}
.ac h3{display:flex;align-items:baseline;gap:8px;font-size:13px;margin:0 0 6px;color:var(--fg);font-weight:700}.ac h3 small{font-weight:400;font-size:12px}
.ab{display:flex;flex-wrap:wrap;gap:6px;align-items:center;padding:6px 0;border-top:1px solid var(--line)}.ac h3+.ab{border-top:0}
.ab b{flex:0 0 92px;color:var(--mute);font-weight:600;font-size:11px;text-transform:uppercase;letter-spacing:.05em}.ab b:empty{visibility:hidden}
.tg{position:relative;display:inline-block;width:40px;height:22px;flex:0 0 auto}.tg input{opacity:0;width:0;height:0}.tg span{position:absolute;inset:0;background:var(--line);border-radius:22px;cursor:pointer;transition:.2s}.tg span:before{content:"";position:absolute;width:16px;height:16px;left:3px;top:3px;background:#fff;border-radius:50%;transition:.2s;box-shadow:0 1px 2px rgba(0,0,0,.25)}.tg input:checked+span{background:var(--acc)}.tg input:checked+span:before{transform:translateX(18px)}.tg input:disabled+span{opacity:.4;cursor:default}
#ares{font-family:var(--mono)}
section.new{animation:hl 1.8s ease-out}@keyframes hl{from{box-shadow:0 0 0 3px var(--acc)}to{box-shadow:var(--sh)}}
/* Retro: 80s green phosphor terminal */
[data-theme=retro]{--bg:#020a02;--card:#041204;--card2:#031003;--fg:#39ff6a;--mute:#1fae45;--line:#145c25;--ok:#7dff9b;--bad:#ff5f3a;--acc:#39ff6a;--acc2:#a8ffbd;--btn:#041204;--btnfg:#39ff6a;--r:0;--sh:none;--font:"Courier New",ui-monospace,Consolas,monospace;--mono:var(--font)}
[data-theme=retro] body{text-shadow:0 0 4px rgba(57,255,106,.55);text-transform:uppercase;letter-spacing:.03em}
[data-theme=retro] body:after{content:"";pointer-events:none;position:fixed;inset:0;z-index:9;background:repeating-linear-gradient(0deg,rgba(0,0,0,.28) 0 1px,transparent 1px 3px)}
[data-theme=retro] *{border-radius:0!important}
[data-theme=retro] h1:before{content:">";width:auto;height:auto;background:none;color:var(--fg)}[data-theme=retro] h1:after{content:"_";animation:bl 1s steps(1) infinite}@keyframes bl{50%{opacity:0}}
[data-theme=retro] section,[data-theme=retro] .ac,[data-theme=retro] header{border:1px solid var(--fg);box-shadow:0 0 6px rgba(57,255,106,.25) inset}
[data-theme=retro] h2:before{content:"[ "}[data-theme=retro] h2:after{content:" ]"}
[data-theme=retro] button,[data-theme=retro] #rs,[data-theme=retro] #abrb,[data-theme=retro] #amsgb,[data-theme=retro] #aremb,[data-theme=retro] #rplay,[data-theme=retro] #radd,[data-theme=retro] #aph{background:var(--card)!important;color:var(--fg)!important;border:1px solid var(--fg)!important;text-shadow:inherit}
[data-theme=retro] button:hover{background:var(--fg)!important;color:var(--bg)!important}
[data-theme=retro] .tg span{border:1px solid var(--fg);background:var(--bg)}[data-theme=retro] .tg span:before{background:var(--fg);box-shadow:none;top:2px}[data-theme=retro] .tg input:checked+span{background:var(--line)}
[data-theme=retro] img{filter:grayscale(1) sepia(1) hue-rotate(60deg) saturate(3) brightness(.9)}

/* Guía: una columna y tablas de contenido (mismas variables que /status) */
nav{display:flex;flex-wrap:wrap;gap:6px;padding:10px 20px}
nav a{background:var(--card);border:1px solid var(--line);border-radius:8px;padding:5px 10px;text-decoration:none;font-size:13px;color:var(--acc)}
main{display:block;max-width:900px;margin:0 auto;padding:10px 20px 28px}
main a{color:var(--acc)}
section{margin-bottom:14px}
h2{font-size:13px}
h3{font-size:12px;margin:16px 0 6px;padding:0;border:0;color:var(--mute);text-transform:uppercase;letter-spacing:.05em}
p{margin:8px 0}
th{color:var(--mute);font-weight:700;font-size:12px;text-transform:uppercase;letter-spacing:.04em;border-bottom:1px solid var(--line)}
main td{border-bottom:1px solid var(--line)}
main td:first-child{width:auto;color:inherit;padding-right:12px;font-size:14px}
main tr:last-child td{border-bottom:0}
tr.me td{font-weight:700;color:var(--ok)}
pre{background:var(--card2);border:1px solid var(--line);border-radius:8px;padding:8px 10px;overflow-x:auto;margin:6px 0;font:12px/1.4 var(--mono)}
.hd a{color:var(--acc);text-decoration:none;font-weight:600}
[data-theme=retro] nav a{border:1px solid var(--fg)}

/* Rediseño guía: cabecera hero, acentos de color por sección e iconos */
.hero{background:linear-gradient(135deg,var(--acc),var(--acc2));color:#fff;padding:24px 20px 20px;margin:0 0 6px;text-align:center}
.hero .bot{font-size:34px;line-height:1;display:block;margin-bottom:4px}
.hero h1{font-size:23px;margin:0;color:#fff;letter-spacing:.01em}
.hero h1:before{display:none}
.hero p{margin:6px auto 0;max-width:640px;color:rgba(255,255,255,.93);font-size:14px}
main section>h2 .ico{margin-right:6px;font-size:16px}
main section{border-left:4px solid var(--sa,var(--acc));transition:box-shadow .15s}
main section:hover{box-shadow:0 5px 16px rgba(16,24,40,.12)}
#robots{--sa:#2563eb}#controlar{--sa:#0891b2}#robot{--sa:#7c3aed}#status{--sa:#0d9488}#voz{--sa:#db2777}#claude-uno{--sa:#4f46e5}#claude-dos{--sa:#9333ea}#musica{--sa:#e11d48}#rutinas{--sa:#f59e0b}#extra{--sa:#16a34a}#web{--sa:#0284c7}#wifi{--sa:#059669}#pc{--sa:#64748b}#otropc{--sa:#c2410c}
nav a{transition:background .15s,border-color .15s,color .15s}nav a:hover{border-color:var(--acc);background:var(--acc);color:#fff}
main ul{margin:8px 0;padding-left:22px}main li{margin:5px 0}
[data-theme=retro] .hero{background:var(--card);color:var(--fg);border-bottom:1px solid var(--fg)}
[data-theme=retro] .hero h1,[data-theme=retro] .hero p{color:var(--fg)}
[data-theme=retro] .hero .bot,[data-theme=retro] main section>h2 .ico{display:none}
[data-theme=retro] main section{border-left:1px solid var(--fg)}
[data-theme=retro] nav a:hover{background:var(--fg);color:var(--bg)}

/* Responsive: móviles y pantallas estrechas */
@media (max-width:600px){
header{padding:10px 14px}
h1{font-size:16px}
.hero{padding:18px 14px 14px}.hero h1{font-size:19px}.hero .bot{font-size:28px}.hero p{font-size:13px}
nav{padding:8px 12px;flex-wrap:nowrap;overflow-x:auto;-webkit-overflow-scrolling:touch}
nav a{white-space:nowrap;flex:0 0 auto}
main{padding:10px 14px 24px}
section{padding:12px 13px}
pre{font-size:11px}
}
@media (max-width:440px){
main table,main tbody,main tr,main td{display:block;width:100%}
main th{display:none}
main tr{border-bottom:1px solid var(--line);padding:6px 0}
main tr:last-child{border-bottom:0}
main td{border-bottom:0;padding:2px 0}
main td:first-child{font-weight:600;color:var(--fg);padding-top:0}
main tr.me td{color:var(--ok)}
}
</style></head><body>
<header><div class="hd"><a href="/status">← /status</a></div><select id="thm" title="Estilo"><option value="">Estilo normal</option><option value="retro">Estilo retro 80s</option></select></header>
<div class="hero"><span class="bot">🤖</span><h1>Guía de uso de los Stack-chan</h1><p>David y Leti, tus dos robots: todo lo que pueden hacer y cómo pedírselo.</p></div>
<nav><a href="#robots">Robots</a><a href="#controlar">Cómo controlarlos</a><a href="#robot">El robot solo</a><a href="#status">Página /status</a><a href="#voz">Órdenes de voz</a><a href="#claude-uno">Claude: un robot</a><a href="#claude-dos">Claude: los dos</a><a href="#musica">Música y radio</a><a href="#rutinas">Rutinas solas</a><a href="#extra">Recuerdos y juegos</a><a href="#web">Páginas web</a><a href="#wifi">Wi-Fi y estado</a><a href="#pc">PC y grabar</a><a href="#otropc">Otro PC</a></nav>
<main>

<section id="robots"><h2><span class="ico">🤖</span>Los dos robots</h2>
<table><tr><th>Robot</th><th>Letra</th><th>IP</th><th>Voz</th></tr>
<tr data-ip="192.168.1.235"><td>David</td><td>A</td><td><a href="http://192.168.1.235/status">192.168.1.235</a></td><td>Hombre (Álvaro)</td></tr>
<tr data-ip="192.168.1.243"><td>Leti</td><td>B</td><td><a href="http://192.168.1.243/status">192.168.1.243</a></td><td>Mujer (Elvira)</td></tr></table>
<p id="yo"></p>
<p>Las herramientas de un solo robot (<code>stackchan_…</code> sin <code>duo</code>) van siempre a David (A). Para Leti o para los dos, las de <code>stackchan_duo_…</code>. Al pedir cosas vale decir «David» o «A», «Leti» o «B», o «los dos». Los nombres de antes (Claudio, Claudia, Claude) se siguen entendiendo por un tiempo.</p>
</section>

<section id="controlar"><h2><span class="ico">🎛️</span>Cómo controlarlos</h2>
<p>Esta guía está ordenada por lo que quieres hacer. Hay cuatro maneras de manejar a David y Leti:</p>
<table><tr><th>Forma</th><th>Para qué</th></tr>
<tr><td>Tocar el robot o sus botones</td><td>Lo básico, aunque el PC esté apagado (ver «El robot solo»)</td></tr>
<tr><td>Su página web <a href="/status">/status</a></td><td>Botones y ajustes desde el móvil o el ordenador, sin escribir a Claude</td></tr>
<tr><td>Hablarle por voz</td><td>Diciéndole el nombre; solo con Claude Desktop abierto (ver «Órdenes de voz»)</td></tr>
<tr><td>Escribir a Claude en Claude Desktop</td><td>Lo más completo: maneja uno o los dos robots (ver «Claude: …»)</td></tr></table>
</section>

<section id="robot"><h2><span class="ico">🙌</span>El robot por sí mismo (sin Claude)</h2>
<p>Funciona siempre, aunque el PC esté apagado.</p>
<h3 id="toques">Tocar y mover</h3>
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
<tr><td>1 min sin usarlo</td><td>Cara dormida. De 8 a 23 los LEDs se quedan en su color (David azul, Leti rosa) a media luz (20 %); de 23 a 8, dormido o con la batería baja se apagan, y si los apagas a mano siguen apagados. Vuelven al color normal al hablar o tocar</td></tr>
<tr><td>5 min sin usarlo</td><td>Mira al frente y se queda quieto. Un toque o una orden lo despierta</td></tr>
<tr><td>Modo dormir (se lo pides a Claude)</td><td>Pantalla y LEDs apagados. Un toque en la cabeza lo despierta</td></tr>
<tr><td>Pasar una tarjeta NFC por el lector</td><td>Sale en la pantalla con el estilo retro del arranque (fondo negro, verde, «&gt; ») mientras la tarjeta está en el lector (al menos 1 s y hasta ~1 s tras quitarla). Muestra «ID» con el identificador de la tarjeta, el tipo de chip (por ejemplo NTAG215) y, debajo, el contenido guardado cuando se puede leer (un texto, una dirección web, el nombre de un contacto, «Datos de Wi-Fi», una app…). Si la primera lectura falla, lo reintenta mientras la tarjeta siga puesta. Las tarjetas sin contenido (como las MIFARE Classic) muestran solo el ID y el tipo. También queda en /status («Tarjetas NFC») y Claude lo puede leer</td></tr>
</table>
<p><small>En diálogos y en el modo automático hace como mucho un gesto de cabeza cada 20 s. Al arrancar saluda con un sonido corto y un arcoíris de LEDs (sin sonido de 23 a 8) y luego se quedan en su color (David azul, Leti rosa) sin esperar al PC (de 23 a 8 no). Al encender, enseña en la pantalla «Hola, soy» y su nombre.</small></p>
<h3>Botones</h3>
<table><tr><th>Botón</th><th>Para qué</th></tr>
<tr><td>RST (junto a la microSD), pulsación corta</td><td>Reinicia el robot</td></tr>
<tr><td>RST mantenido 3 s, hasta el LED verde</td><td>Modo descarga, por si pio no consigue grabar</td></tr></table>
<p>Si no encuentra ninguna Wi-Fi conocida, en la pantalla pone «Configurar Wi-Fi» y crea la red abierta <b>StackChan-Setup</b> para configurarla desde el móvil (ver «<a href="#wifi">Wi-Fi y estado</a>»).</p>
<h3 id="noche">De noche (23:00 a 8:00) y brillo</h3>
<p>Con la hora de internet (NTP, hora de España). Tras 1 min sin usarlo entra en <b>modo noche</b>: cara dormida, pantalla muy tenue, no mueve la cabeza solo y los LEDs solo avisan de batería baja o de un error. No suena el saludo al arrancar ni los pitidos de las alarmas (la tarjeta sí sale). Si lo tocas o le pides algo se despierta como siempre y vuelve al modo noche al rato.</p>
<p>De día, si el <b>brillo automático</b> está encendido, la pantalla baja sola cuando hay poca luz (sensor de luz de la CoreS3). Nunca sube por encima del brillo que hayas guardado.</p>
<h3>Estilo de cara: Oficiales, 🦉 Búho, 🐱 Gato, 🦦 Nutria o 🐿️ Ardilla</h3>
<p>En /status, en la caja <b>Cara y reposo</b>, el selector <b>«Estilo»</b> elige entre <b>Oficiales</b> (las de siempre), <b>🦉 Búho</b>, <b>🐱 Gato</b>, <b>🦦 Nutria</b> y <b>🐿️ Ardilla</b>. El que elijas queda marcado y se recuerda al apagar; cada robot tiene el suyo. Con el estilo Búho salen 23 botones de cara; David sale en azul y Leti en rosa, y al hablar se les mueve el pico.</p>
<p>Con el estilo Búho, por su cuenta ponen estas caras: escuchando, curioso; pensando, concentrado; con música de la SD o la radio, con cascos; bailando solos, juguetón; antes de dormirse, bosteza. Al tocarles la cabeza: delante, feliz; en el centro, enamorado; detrás, de reojo. Al agitarlo, enfado; al inclinarlo, mareado. En reposo guiña un ojo, parpadea dos veces, mira alrededor o pone cara de curioso. Con la batería: al enchufar el cable, cargando; al 20 % y al 10 %, batería baja; al 100 % con el cable puesto, batería llena. Las caras de sorpresa, gruñón y calor de momento solo salen con su botón.</p>
<p>El estilo <b>🐱 Gato</b> tiene las mismas 23 caras que el búho, con los mismos nombres de botón (la fila de /status se llama entonces «Cara de gato»), y salen en los mismos momentos (música, cable, batería, sueño, avisos del móvil). También sale en azul en David y en rosa en Leti; las orejas y las pupilas cambian con el humor, y la ropa de la mascota le vale (los gorros quedan entre las orejas). El ulular es del búho y el ronroneo del gato (ver «Sonidos y reacciones de la mascota»).</p>
<p>El estilo <b>🦦 Nutria</b> tiene las mismas 23 expresiones que el búho y el gato, en azul en David y en rosa en Leti, y lleva también la ropa de la mascota. Es un dibujo sencillo: ojos grandes sobre fondo negro, hocico blanco y orejas pequeñas. Duerme flotando en el agua y juega con una piedra.</p>
<p>El estilo <b>🐿️ Ardilla</b> tiene las mismas 23 expresiones que el búho, con sus ojos grandes sobre fondo negro, orejas rojizas con pinceles, nariz del color del robot (azul en David, rosa en Leti) y dos dientes. Las orejas se mueven con el humor, juega con una bellota y saca otra cuando la batería está llena. Lleva la ropa de la mascota.</p>
<p><small>Las caras de búho vienen de Owly-Bot (licencia Apache 2.0, de Sumit / vilaksh01).</small></p>
<h3>Reloj</h3>
<p>Debajo de la cara puede verse la hora en pequeño; se quita mientras hay un subtítulo. En /status, en la caja <b>Pantalla</b>, la fila <b>«Reloj»</b> lleva el interruptor (viene encendido); se guarda y cada robot tiene el suyo. El tamaño y el estilo de la hora se cambian en la fila <b>«Letra»</b>, como los de todos los textos.</p>
<h3>«¡Te echaba de menos!»</h3>
<p>Si pasa un día o más sin usarlo, la próxima vez que lo toques o le pidas algo te saluda con un «¡Te echaba de menos!».</p>
<h3>Mascota: tripa, nivel y ropa</h3>
<p>En /status hay una tarjeta <b>Mascota</b> para cada robot. La <b>Tripa</b> empieza en 50 puntos y va bajando en unas 8 horas; con <b>«Dar un churu»</b> vuelve a subir, y cuando tiene hambre el robot pide uno. El <b>Nivel</b> sube acariciándole la cabeza. La <b>Ropa</b> se desbloquea por nivel: gorro y bufanda desde el nivel 1, pajarita en el 2, gorro de fiesta en el 3 y corona en el 5. Por voz, siempre con el nombre delante: «David, toma un churu», «Leti, ponte la bufanda», «Leti, quítate el gorro».</p>
<h3>Sonidos y reacciones de la mascota</h3>
<p>Solo con las caras <b>Búho</b>, <b>Gato</b>, <b>Nutria</b> o <b>Ardilla</b> (con las <b>Oficiales</b> todo sigue como antes). Al acariciarle la cabeza, el búho ulula, el gato ronronea, la nutria hace una risita y la ardilla hace un «muk-muk» suave; también suena al decir «¡Te echaba de menos!». Otras reacciones:</p>
<ul>
<li><b>Inclinarlo o agitarlo:</b> se marea, con su sonido. Si lo agitas otra vez en 15 s, se enfada (el gato bufa).</li>
<li><b>Levantarlo:</b> se pone curioso, con sonido como mucho cada 10 min. Con música, juguetón y sin sonido.</li>
<li><b>Levantarlo dormido:</b> juguetón; gruñón si lo vuelves a despertar en 10 min o de 23 a 8. Si lo despiertas tocándolo, solo pone cara de gruñón en esos mismos casos, sin sonido.</li>
<li><b>Darle un churu:</b> sonido juguetón. Al encenderlo, saluda con su voz en vez del pitido.</li>
</ul>
<p>Se encienden o apagan en /status, en la caja <b>Mascota</b>, con <b>«Sonidos»</b> (viene encendido, cada robot el suyo); ese interruptor también calla el ulular, el ronroneo, el chillido y el parloteo. Todos son bajitos (1-1,5 s) y se callan de 23 a 8, con música, mientras habla, escucha o duerme. Los sonidos del búho son de Owly-Bot (Apache 2.0); los del gato, la nutria y la ardilla son propios.</p>
</section>

<section id="status"><h2><span class="ico">📟</span>La página /status (sin Claude)</h2>
<p>En <a href="/status">/status</a>, desde el móvil o el ordenador, manejas el robot sin escribir a Claude. Arriba a la derecha está el enlace a esta guía y el selector de estilo (normal o retro). Tiene dos partes de mandos, <b>Acciones</b> y <b>Bailes y movimientos</b>, y debajo unas tarjetas de información.</p>
<h3>Acciones</h3>
<p>Arriba del todo, la fila <b>🔊 Volumen</b>: un deslizador único (de 5 a 100 %, 78 % por defecto) para todo lo que suena —voz, radio, música SD y sonidos—; se guarda en el robot y se mantiene al reiniciar. En tu horario de trabajo (de lunes a jueves de 8:00 a 17:30 y los viernes de 8:00 a 15:00, salvo los festivos nacionales, autonómicos y locales) todo lo que suena —voz, juegos, sonidos, radio y música— baja solo al 5 %: la barra lo muestra y vuelve a tu valor al terminar, y si la mueves en ese rato el cambio dura hasta que acaba y no se guarda. Por encima del 78 % solo suben la música SD y los sonidos. Debajo están las cajas:</p>
<table><tr><th>Caja</th><th>Qué tiene</th></tr>
<tr><td>Cara y reposo</td><td>Cara, Estilo (Oficiales, Búho, Gato, Nutria o Ardilla), Reposo, Estado (despierto o dormido, según cómo esté de verdad, también si se duerme solo)</td></tr>
<tr><td>Mascota</td><td>Tripa, «Dar un churu», Nivel y Ropa (ver «Mascota»)</td></tr>
<tr><td>Luces</td><td>Color, Efectos (Respirar, Ola, Arcoíris girando, Aleatorio, Parar) y «Con la música»</td></tr>
<tr><td>Radio</td><td>Encendida ⏮ ⏭, Emisora, A mano (emisoras propias), Probar / Guardar</td></tr>
<tr><td>Pantalla</td><td>Brillo auto, Letra (tamaño y estilo de todos los textos), Morse, Subtítulos, Mensaje en pantalla, Avisos (con «Decir avisos») y Reloj</td></tr>
<tr><td>Tiempo</td><td>Recordatorio, Pomodoro, Alarma (pararla)</td></tr>
<tr><td>Música SD y cámara</td><td>Música SD («▶ Poner», «⏭ Siguiente», «⏹ Parar»), Fotos SD (carrusel: «▶ Carrusel» / «⏹ Parar»), Cámara</td></tr>
<tr><td>Vídeo</td><td>Poner un vídeo corto en la pantalla del robot (ver la sección «Vídeo»)</td></tr></table>
<p>Los <b>subtítulos</b> (cuando están encendidos) escriben debajo de la cara lo que dice, en trozos cortos de hasta tres líneas; vienen apagados. El PC tarda hasta 2 min en usar un tamaño nuevo de letra y, con la letra grande, corta las frases más cortas. Ni los subtítulos ni los mensajes en pantalla cortan ya las palabras por la mitad.</p>
<p>La fila <b>«Letra»</b> de /status (caja <b>Pantalla</b>) cambia a la vez <b>todos los textos de la pantalla</b>: subtítulos, morse, reloj, avisos, cuenta atrás del pomodoro, mensajes, tarjetas y saludo al encender. El deslizador va del 70 al 150 % (100 % es el tamaño de siempre de cada texto) y al lado se elige el estilo: Redonda (la de serie), Normal, Cómic, Elegante o Retro. Al cambiarlos, el robot enseña 4 s una frase de ejemplo; se guardan y cada robot tiene los suyos. Si un texto no cabe, su letra se hace más pequeña solo esa vez. Las pantallas de configurar el Wi-Fi no cambian.</p>
<p>En la caja <b>Radio</b>, cada robot controla la suya: ▶ encender (vuelve a la última emisora), ⏹ apagar, ⏮ / ⏭ emisora anterior o siguiente y un desplegable para elegir. El volumen va en la fila 🔊 Volumen de arriba. Necesita Claude Desktop abierto, que recoge el botón en 1 s; si no, pone «PC desconectado (abre Claude Desktop)» y el botón se descarta a los 10 s. <b>Emisoras propias:</b> escribe un nombre y una dirección http(s) (MP3, AAC o .m3u8); «▶ Probar» la pone sin guardar, «➕ Guardar» la prueba 6-10 s y, si suena, la añade (máximo 8), «🗑 Quitar» aparece al elegir una propia. Se guardan en el PC (<code>%USERPROFILE%\.stackchan\radio_emisoras.json</code>) y valen para los dos robots.</p>
<h3>Lo último que han oído</h3>
<p>Muestra las 10 últimas frases que han oído los dos robots (las mismas en las dos páginas), con la hora, qué robot, si fue tocándole la cabeza y qué pasó: ✓ con la orden que cumplió, ✗ no entendida, «en ello…» mientras la hace, o «no era para ellos: sin nombre ni toque». Los ruidos seguidos se juntan en una sola línea con el número de veces. Arriba indica si ahora están escuchando, si no (en una escena, usados por una herramienta o en la hora de silencio) o «PC desconectado». Si el micro de un robot está apagado o no responde, la cabecera lo dice («Leti: micro apagado o sin respuesta»). Lo entiende el PC, así que necesita Claude Desktop abierto.</p>
<h3>Bailes y movimientos</h3>
<p>Tres cajas: <b>Este robot</b>, <b>Bailes de los dos</b> y <b>Movimientos de los dos</b>. «Parar» está arriba a la derecha en «Este robot» y en «Bailes de los dos», y «Mirar» es una cruz de direcciones con «Al frente» en el centro.</p>
<p>En <b>Este robot</b>, solo con el robot (sin PC): mover la cabeza despacio (su izquierda, su derecha, arriba, abajo o al frente), asentir o negar, «Bailar solo» (Mezcla, Ola, Remolino, Paseo o Saludo) o «Figura» (una sola): duran de 5 a 35 s, con cara contenta y luces, y acaban mirando al frente; «Parar» los corta, solo se lanzan con el botón y mientras baila no atiende a la voz.</p>
<p>Con Claude Desktop abierto, en <b>Bailes de los dos</b> bailan juntos unos 20-40 s, distintos cada vez: <b>Mezcla</b>, <b>A la vez</b>, <b>En espejo</b> (izquierda y derecha cambiadas), <b>Al revés</b> (también arriba y abajo) y las coreografías <b>Vals</b>, <b>Disco</b>, <b>Canon</b>, <b>Duelo</b> y <b>Marea</b>. En <b>Movimientos de los dos</b>: Mirarse, Al frente, Asentir, Negar y una figura suelta (balanceo, cabeceo, diagonal, zigzag, cuadrado, reverencia, miradita, círculo, ocho, serpiente o espiral), a la vez, en espejo o al revés. «Parar» corta cualquier baile; si pulsas otro, lo sustituye. Los gestos de la cabeza se apagan mientras bailan.</p>
<p><small>Debajo hay tarjetas de información (Ambiente, Tarjetas NFC, Modos, Cara, Wi-Fi, Firmware, Última foto…): ver «Páginas web» y «Wi-Fi y estado».</small></p>
<p><small>La tarjeta «Evolución» dibuja temperatura, humedad, presión y gases, con cuatro botones: <b>Día</b>, <b>Semana</b>, <b>Mes</b> y <b>Año</b>. En Semana la línea es la media de cada hora; en Mes, la de cada 4 horas; en Año, la de cada día. La franja de color va del mínimo al máximo y, arriba, se ve la media del periodo y qué día fueron el mínimo y el máximo. El robot guarda un resumen de cada hora en la microSD (o en la memoria interna si no hay tarjeta), que no se borra a medianoche y se va llenando desde el día en que se instaló; los huecos son ratos con el robot apagado. El navegador recuerda el botón que elegiste. Las tarjetas «Ambiente» y «Evolución» solo salen en el robot que tiene sensor: en Leti ya no aparecen, y volverían solas si le conectas uno (tras reiniciarlo). Si el sensor de David deja de responder, sus gráficas siguen y «Ambiente» pone «no responde».</small></p>
<h3>Archivos de la tarjeta SD</h3>
<p>En <code>/status</code> de cada robot hay una sección «Archivos de la tarjeta SD» que muestra la tarjeta de ese robot (cada uno la suya). Se ven los archivos de <code>/fotos</code> y <code>/music</code> y puedes entrar en las subcarpetas de <code>/music</code>.</p>
<ul>
<li><b>Subir:</b> una o varias fotos y mp3 a la vez. Las fotos van a <code>/fotos</code> y los mp3 a <code>/music</code>. Las fotos se guardan en JPG, de 1280 píxeles como mucho y ya derechas, así que también sirven las que pesaban demasiado para el carrusel. Un mp3 puede pesar hasta 200 MB. Si el nombre ya existe, se guarda como «nombre (2)» y no se pisa nada.</li>
<li><b>Bajar:</b> guarda el archivo en el ordenador o el móvil.</li>
<li><b>Borrar:</b> pide confirmación y no se puede deshacer. Con música de la SD sonando no deja borrar; hay que pararla antes.</li>
<li><b>Ver una foto:</b> «Ver» la abre en la página; «En el robot» la pone a pantalla completa 30 segundos (se quita antes tocándole la cabeza; si suena música, el primer toque para la música y el segundo quita la foto). Las de más de 2 MB no caben en la pantalla del robot: bájalas y vuelve a subirlas y se guardan más pequeñas. Mientras el robot suena o escucha, solo muestra las de hasta 400 KB.</li>
<li><b>Poner música:</b> «▶ Poner» en un mp3 lo reproduce en ese robot; en una carpeta, pone todas sus canciones, incluidas las de sus subcarpetas (hasta 3 niveles y 64 canciones). Al abrir un disco salen también los mp3 de sus subcarpetas (como «Disc1/…») sin entrar en ellas. Al empezar cada canción, la pantalla del robot se pone en estilo retro (negro con letras verdes). «⏹ Parar» la para y al lado se ve qué está sonando.</li>
</ul>
<p>Mientras el robot suena, escucha, baila o usa la cámara, la subida o la bajada espera y sigue sola; si pasan unos 3 minutos, avisa y hay que repetirla. Con música sonando, «Ver», «Bajar» y «Subir» esperan a que termine o se pare. Va por la red de casa y no necesita el PC ni Claude Desktop: cualquiera conectado a esa Wi-Fi puede usarlo.</p>
<h3>Vídeo</h3>
<p>En <code>/status</code> de cada robot hay una tarjeta «Vídeo»: eliges un vídeo de ese ordenador o móvil, desde qué segundo empieza, cuántos segundos dura (hasta 30), cuántas imágenes por segundo (10, 15 o 20) y cuántas veces se repite, y pulsas «Ver en el robot». Se ve a pantalla completa y sin sonido, recortando lo que sobra. El navegador tarda unos segundos en prepararlo. No necesita el PC ni Claude Desktop.</p>
<p>Se para con «Parar» o tocándole la cabeza. No empieza si el robot está hablando, escuchando, bailando o con música. Pidiéndoselo a Claude: la herramienta <code>stackchan_video</code> (poner, parar, estado y medir) con la ruta del vídeo en el PC.</p>
<h3>Avisos (móvil y Claude)</h3>
<p>El robot puede avisar de las notificaciones del móvil Android y de los avisos de Claude. En /status, en la caja <b>Pantalla</b>, está el interruptor <b>«Avisos»</b> (se guarda, viene encendido y cada robot el suyo) y un botón <b>«Probar»</b>. Cuando llega un WhatsApp, una llamada, un correo, un aviso del banco o un aviso de Claude, bajo la cara sale un icono y, al lado, la app y de quién es («WhatsApp: Ana»), en una franja propia que tapa los subtítulos mientras dura. El icono depende de cómo empiece la primera línea del aviso (da igual mayúsculas o minúsculas): <b>«Llamada»</b>, teléfono rojo; <b>«WhatsApp»</b>, teléfono verde; <b>«Telegram»</b>, un avión de papel azul; <b>«Banco»</b>, billetes; <b>«Gmail»</b> o <b>«Correo»</b>, un sobre; los de Claude, un icono naranja; cualquier otra, una campana del color del robot. Dura 20 segundos si la primera línea empieza por «Llamada» (por ejemplo «Llamada perdida») y 8 segundos el resto. Mientras se ve, las luces parpadean según el tipo (rojo la llamada, amarillo el banco, azul Telegram, blanco Gmail o Correo, verde WhatsApp, naranja Claude; el resto, el color del robot) y, con los estilos Búho, Gato, Nutria o Ardilla, sale cara de sorpresa. Sale a cualquier hora, también con el robot dormido (enciende la pantalla, enseña el aviso y sigue durmiendo); de noche o dormido se ve con el brillo normal de la pantalla y, al acabar, vuelve el brillo de noche. El texto del mensaje solo se manda si añades la línea <code>{notification}</code> a la macro, para que lo lean en voz (ver abajo). No sale si hay una foto, un vídeo o un mensaje en pantalla, ni el mismo aviso repetido en 10 s.</p>
<p>Con la opción <b>«Decir avisos»</b> de /status (caja <b>Pantalla</b>, cada robot la suya), un robot puede además decir el aviso en voz: <b>«No decir nada»</b>, <b>«Solo avisar»</b> (dice «Tienes un WhatsApp») o <b>«Leer el aviso»</b> (viene de serie; lee el texto del mensaje, por ejemplo «WhatsApp de Ana: ¿vienes a cenar?», y en las llamadas dice quién llama). Para que lea el texto, la macro del móvil necesita una tercera línea <code>{notification}</code> (ver abajo); sin ella dice solo quién lo envía. El texto no sale en la pantalla salvo que tengas los subtítulos activados, y se corta a unos 300 caracteres. Habla un solo robot, de 8 a 23, nunca dormido ni con música; varios mensajes seguidos los lee uno tras otro (guarda los cuatro últimos) y uno idéntico lo repite como mucho cada 30 s. La voz necesita el PC encendido con Claude Desktop abierto; sin él, el aviso sale solo en la pantalla y las luces.</p>
<p>Los <b>avisos de Claude</b> salen aquí también: cuando Claude termina una tarea, un hilo o un paso, el robot lo enseña con el icono naranja y «tarea terminada», «hilo terminado» o «paso terminado», y lo dice en voz según la opción «Decir avisos». De 23 a 8 solo salen en pantalla y luces, sin voz. Esto sustituye al aviso hablado de antes.</p>
<p>El aviso se ajusta a la pantalla: las palabras pasan enteras a la línea siguiente, hasta tres líneas; si no cabe, la letra se hace más pequeña solo para ese aviso y, si aun así no cabe, acaba en «…». El tamaño de partida y el estilo son los de la fila <b>«Letra»</b> de /status. Los nombres con letras que ese estilo no tiene (griego, japonés…) salen en Normal, los emojis se quitan y el signo € sí se ve.</p>
<p>El móvil manda el aviso con la app <b>MacroDroid</b>, por la Wi-Fi de casa (móvil y robot en la misma red). Hay una macro por tipo de aviso; cada una lleva <b>dos «Solicitud HTTP»</b> (una por robot), método <b>POST</b> a <code>http://192.168.1.235/phone</code> (David) y <code>http://192.168.1.243/phone</code> (Leti), con dos o tres líneas en el <b>«Cuerpo del Contenido»</b>. En todas es imprescindible poner la batería de MacroDroid en <b>«Sin restricciones»</b> (Ajustes &gt; Aplicaciones &gt; MacroDroid &gt; Batería), o la macro no salta sola aunque «Probar acciones» funcione.</p>
<ul>
<li><b>WhatsApp:</b> disparador «Notificación recibida» de WhatsApp; cuerpo <code>WhatsApp</code>, <code>{not_title}</code> y <code>{notification}</code>.</li>
<li><b>Telegram:</b> disparador «Notificación recibida» de Telegram; cuerpo <code>Telegram</code>, <code>{not_title}</code> y <code>{notification}</code>.</li>
<li><b>Llamadas:</b> disparador «Llamada entrante» (dale permisos de teléfono y contactos); cuerpo <code>Llamada</code> y el nombre del contacto (se elige con el botón «…»).</li>
<li><b>Correos:</b> disparador «Notificación recibida» de tu app de correo; cuerpo <code>Correo</code>, <code>{not_title}</code> y <code>{notification}</code>.</li>
<li><b>Banco:</b> disparador «Notificación recibida» de tu app del banco; cuerpo <code>Banco</code>, <code>{not_title}</code> y <code>{notification}</code>.</li>
</ul>
<p>La tercera línea <code>{notification}</code> es el texto del mensaje, lo que el robot lee con «Leer el aviso»; si la quitas, dice solo quién lo envía. Comprobado con avisos reales de WhatsApp, llamadas y correos en David y Leti (la macro del banco se añade igual, con «Banco» en la primera línea).</p>
</section>

<section id="voz"><h2><span class="ico">🎤</span>Órdenes de voz (las entiende el PC)</h2>
<p>Solo con Claude Desktop abierto y el modo automático encendido. Escuchan y contestan a cualquier hora, también de 23:00 a 8:00. De noche, eso sí, tienes que decir el nombre o tocarles la cabeza (no vale una orden suelta sin nombre), y si oyen el nombre pero no entienden bien la orden se callan, para no ponerse a hablar con el ruido de la tele. Lo que no hacen de noche es ruido por su cuenta: ni escenas, ni preguntas, ni las gracias al acariciarlos, ni bailar con la música. En tu horario de trabajo también escuchan y contestan, al volumen mínimo. Dos formas:</p>
<p>1. El nombre al principio: «Oye David, baila», «Leti, cuéntame un chiste», «Chicos, hablad entre vosotros». Empezar con «Oye» ayuda, porque el micro a veces se come la primera palabra.<br>
2. Doble toque o pulsación larga en la cabeza y luego la orden, sin nombre.</p>
<p>Si solo dices el nombre, contesta «¿Sí? Dime.» y tienes unos 12 s. Una frase corta que es solo una orden («¡Baila!») también vale.</p>
<p>Para hablarle sin decir el nombre, deja el dedo en la cabeza algo más de medio segundo o dale dos toques seguidos (un solo toque corto no graba). Cuando ponga cara pensativa ya está grabando: haz tu pregunta —da igual si sueltas el dedo o no— y tienes unos 4 segundos para empezar. Contesta el robot al que le tocas la cabeza, aunque se entienda el otro nombre; con «chicos» valen los dos.</p>
<table><tr><th>Orden</th><th>Ejemplo</th><th>Qué pasa</th></tr>
<tr><td>Bailar</td><td>«Oye David, baila»</td><td>Baile (elige también entre los nuevos)</td></tr>
<tr><td>Foto</td><td>«Leti, hazme una foto»</td><td>Foto guardada en <code>stackchan-mcp\fotos</code></td></tr>
<tr><td>Chiste</td><td>«David, cuéntame un chiste»</td><td>Chiste friki</td></tr>
<tr><td>Noticia</td><td>«Chicos, ¿alguna noticia?» / «David, cuéntame los titulares del día»</td><td>Un titular de El País al azar; con «los titulares del día» (o «las noticias de hoy», «los 5 principales») lee los cinco de la portada en orden (Uno…, Dos…)</td></tr>
<tr><td>Charla</td><td>«Chicos, hablad entre vosotros» (o «habla / entre vosotros»)</td><td>Diálogo entre los dos</td></tr>
<tr><td>Mirarse</td><td>«Chicos, miraos»</td><td>Se miran</td></tr>
<tr><td>Mírame</td><td>«David, mírame»</td><td>Gira hacia ti</td></tr>
<tr><td>Hora</td><td>«Leti, ¿qué hora es?»</td><td>Dice la hora</td></tr>
<tr><td>Temperatura</td><td>«David, ¿qué temperatura hace?»</td><td>Temperatura y humedad</td></tr>
<tr><td>Tiempo</td><td>«David, ¿qué tiempo hace hoy?» / «Leti, ¿qué tiempo hará mañana?»</td><td>La previsión de hoy o de mañana, con su icono; «¿hoy y mañana?» cuenta las dos. No es lo mismo que «¿qué temperatura hace?», que es la de la habitación</td></tr>
<tr><td>Luz</td><td>«Leti, luz azul» / «David, apaga la luz»</td><td>LEDs: rojo, verde, azul, amarillo, naranja, morado, rosa, cian, blanco, cálido</td></tr>
<tr><td>Volumen</td><td>«David, sube el volumen» / «baja el volumen»</td><td>De 20 % en 20 %</td></tr>
<tr><td>Silencio</td><td>«Chicos, silencio»</td><td>Pausa el modo automático 60 min</td></tr>
<tr><td>Despertar</td><td>«Chicos, despertad»</td><td>Quita la pausa</td></tr>
<tr><td>Saludo</td><td>«Hola, Leti»</td><td>Te saluda</td></tr></table>
<p><small>El PC le da a Whisper una pista con las palabras de las órdenes, así entiende mejor «Baila» o «Hablad entre vosotros», y acepta una letra cambiada en las órdenes largas («Maila» = baila); en «silencio» y «despertad» no vale cambiar letras. Las frases que Whisper se inventa con el ruido (del tipo «Subtítulos por la comunidad de Amara.org» o «¡Suscríbete!») se ignoran. En .env, <code>STACKCHAN_VOICE_PROMPT</code> cambia esa pista («0» la quita).</small></p>
<p><small>Lo que han oído queda en <code>C:\Users\David\stackchan-mcp\voz.log</code>.</small></p>
<p><small>A veces, en modo automático, un robot pregunta «¿Quieres que te cuente un titular?»; valen «sí, sí», «dame un titular», «cuéntamelo» o «vale» para decir que sí, y «no, no», «no gracias», «ahora no» o «luego» para decir que no. Las luces se ponen verdes cuando ya puedes contestar. Si no te entiende, pregunta otra vez; si sigue sin entender dice «No te he entendido. Cuando quieras, dime: David, dame un titular».</small></p>
<p><small>Cuando te lee los cinco titulares del día, al acabar te pregunta «¿Quieres cinco titulares más? Dime: sí, sí. O: no, no.» con las luces en verde. Contesta en cuanto se pongan verdes; si se te pasa, «David, sí, sí» o «David, no, no» vale durante 60 segundos. Si dices que sí, te cuenta los cinco siguientes de la portada («Ahí van cinco más»), sin repetir ninguno, y vuelve a preguntar, hasta que no queden (dice «Y esos son todos los de la portada»), con un máximo de 30. Si no te oye, dice «No te he oído. Si quieres más, dime: David, dame cinco titulares más»; si dices que no, «Vale. Si luego quieres más, dime: David, dame cinco titulares más». También puedes pedir «David, dame cinco titulares más» (o «más noticias», «otros cinco titulares») como orden suelta: sigue por donde se quedó la última tanda si fue hace menos de media hora.</small></p>
<p><small>Para el tiempo valen también variantes como «dime el tiempo de mañana», «¿va a llover mañana?» o «¿qué temperatura hará mañana?»; si pides otro día, te dicen que solo saben hoy y mañana. Contestan directamente, sin «sí, sí», con el icono antes del texto, y a cualquier hora. La previsión sale del mismo sitio que la pregunta diaria (MeteoGalicia si está configurada y, si falla, Open-Meteo); si te lo cuentan así, ese día ya no te preguntan por el tiempo. Con «Chicos, ¿qué tiempo hace?» contesta solo el robot que lo oye.</small></p>
</section>

<section id="claude-uno"><h2><span class="ico">💬</span>Pidiéndoselo a Claude: un solo robot (David, el A)</h2>
<p>Escribe en Claude Desktop con frases normales. Para que hable en castellano, añade «en español».</p>
<table><tr><th>Herramienta</th><th>Para qué</th><th>Frase de ejemplo</th></tr>
<tr><td><code>stackchan_say</code></td><td>Hablar</td><td>«Haz que Stack-chan diga en español: buenos días»</td></tr>
<tr><td><code>stackchan_listen</code></td><td>Escuchar y pasarlo a texto</td><td>«Escucha lo que te digo por el robot, en español»</td></tr>
<tr><td><code>stackchan_move</code></td><td>Mover la cabeza (giro -128 a 128, inclinación 10 a 80)</td><td>«Gira la cabeza de Stack-chan 40 grados a la derecha»</td></tr>
<tr><td><code>stackchan_nod</code></td><td>Asentir</td><td>«Que Stack-chan diga que sí con la cabeza»</td></tr>
<tr><td><code>stackchan_shake</code></td><td>Negar</td><td>«Que Stack-chan niegue con la cabeza»</td></tr>
<tr><td><code>stackchan_home</code></td><td>Cabeza al centro</td><td>«Pon la cabeza de Stack-chan recta»</td></tr>
<tr><td><code>stackchan_face</code></td><td>Cara: calm, thinking, happy, sleepy, shy, smug, pouty, sad, dizzy</td><td>«Ponle a Stack-chan cara de vergüenza»</td></tr>
<tr><td><code>stackchan_led</code></td><td>Color de los 12 LEDs (todos o uno, 0 a 11) o un efecto animado: respirar, ola, arcoíris, aleatorio o parar</td><td>«Pon los LEDs de Stack-chan en morado» / «Pon las luces en modo respirar»</td></tr>
<tr><td><code>stackchan_sleep</code></td><td>Dormir o despertar</td><td>«Duerme a Stack-chan» / «Despiértalo»</td></tr>
<tr><td><code>stackchan_see</code></td><td>Foto que Claude ve</td><td>«¿Qué ve Stack-chan ahora?»</td></tr>
<tr><td><code>stackchan_sense</code></td><td>Temperatura, humedad, presión y aire</td><td>«¿Qué temperatura hace junto al robot?»</td></tr>
<tr><td><code>stackchan_unit_events</code></td><td>Tarjetas NFC vistas</td><td>«¿Qué tarjetas NFC ha detectado Stack-chan?»</td></tr>
<tr><td><code>stackchan_sd_list</code></td><td>Archivos de la microSD</td><td>«¿Qué hay en la tarjeta SD del robot?»</td></tr>
<tr><td><code>stackchan_sd_show</code></td><td>Mostrar la SD en pantalla 10 s (con el estilo retro: fondo negro y verde)</td><td>«Enseña en la pantalla lo que hay en la SD»</td></tr>
<tr><td><code>stackchan_sd_play</code></td><td>Poner un MP3, una grabación o una carpeta. Sin indicar nada («Poner»), suena toda la música: los MP3 de la raíz y de /music, incluidas sus subcarpetas (hasta 3 niveles), por orden de carpeta y nombre</td><td>«Pon la música de la SD»</td></tr>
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

<section id="claude-dos"><h2><span class="ico">👥</span>Pidiéndoselo a Claude: los dos robots</h2>
<p>Hablan siempre en castellano, cada uno con su voz.</p>
<table><tr><th>Herramienta</th><th>Para qué</th><th>Frase de ejemplo</th></tr>
<tr><td><code>stackchan_duo_status</code></td><td>Ver si los dos responden</td><td>«¿Están conectados David y Leti?»</td></tr>
<tr><td><code>stackchan_duo_say</code></td><td>Que hable uno, con un tono (contento, enfadado, pensativo, vergüenza, triste, chulo, aburrido, mareado, tranquilo, sorprendido…)</td><td>«Que Leti diga, contenta, que hoy es viernes»</td></tr>
<tr><td><code>stackchan_duo_dialogue</code></td><td>Diálogo por turnos (hasta 30 frases); se miran y la cara sigue el tono</td><td>«Haz que David y Leti discutan si la pizza lleva piña»</td></tr>
<tr><td><code>stackchan_duo_look</code></td><td>Mirarse, al frente, darse la espalda, mismo lado, arriba, abajo</td><td>«Que se den la espalda, como ofendidos»</td></tr>
<tr><td><code>stackchan_duo_move</code></td><td>Mover la cabeza de uno o de los dos</td><td>«Inclina la cabeza de Leti hacia arriba»</td></tr>
<tr><td><code>stackchan_duo_pose</code></td><td>Caras y LEDs de los dos a la vez; en vez de un color puedes poner un efecto («ola azul», «respirar rosa», «aleatorio»)</td><td>«Pon a David cara de chulo en verde y a Leti tímida en rosa»</td></tr>
<tr><td><code>stackchan_duo_gesture</code></td><td>Asentir, negar o centro, a la vez o en eco</td><td>«Que asientan, primero David y luego Leti»</td></tr>
<tr><td><code>stackchan_duo_dance</code></td><td>Baile de los dos: mezcla, a la vez, en espejo (izq./dcha. cambiadas), al revés (también arriba/abajo), ola, turnos, o coreografías (vals, disco, canon, duelo, marea); también una figura suelta a la vez, en espejo o al revés</td><td>«Que bailen en espejo» / «Haced un círculo al revés»</td></tr>
<tr><td><code>stackchan_duo_photo</code></td><td>Uno hace una foto y el otro reacciona</td><td>«Que Leti haga una foto y David la comente». Con «auto_comment» lo hacen ellos solos, igual que en el modo automático</td></tr>
<tr><td><code>stackchan_duo_chain</code></td><td>Efectos en cadena: pingpong, luces, ola, respirar, fiesta, contagio, susto, eco</td><td>«Haz el efecto susto empezando por Leti»</td></tr>
<tr><td><code>stackchan_duo_lights</code></td><td>Efectos de luz animados en los dos (o en uno): respirar, ola, arcoíris girando, aleatorio o parar; con color y duración opcionales</td><td>«Pon los LEDs en ola azul» / «Luces aleatorias en los dos robots 30 segundos»</td></tr>
<tr><td><code>stackchan_duo_sound</code></td><td>Pitidos: ping, pong, subida, bajada, susto, flash, ta-da</td><td>«Que los dos hagan ta-da»</td></tr>
<tr><td><code>stackchan_duo_brightness</code></td><td>Brillo de pantalla (0 a 255) y LEDs (0 a 100 %); brillo automático con el sensor de luz; se guarda</td><td>«Baja un 20 % el brillo de los dos» / «Apaga el brillo automático de Leti»</td></tr>
<tr><td><code>stackchan_duo_message</code></td><td>Mensaje escrito en la pantalla, sin hablar (1 a 60 s)</td><td>«Pon en la pantalla de David: la cena está lista»</td></tr>
<tr><td><code>stackchan_duo_morse</code></td><td>Mensaje en morse con las luces, sin sonido; admite un texto y a qué robot</td><td>«Que los robots hablen en morse» / «Que Leti diga en morse: hola»</td></tr>
<tr><td><code>stackchan_duo_subtitles</code></td><td>Subtítulos de lo que dicen; se guarda (vienen apagados)</td><td>«Enciende los subtítulos de los dos»</td></tr>
<tr><td><code>stackchan_duo_standby</code></td><td>Movimiento en reposo: quieto, tranquilo, normal, animado; ritmo lento, normal, rápido; se guarda</td><td>«Pon a Leti tranquila y lenta en reposo»</td></tr>
<tr><td><code>stackchan_duo_reminder</code></td><td>Recordatorios: crear (en N minutos o a una hora), ver, borrar, parar la alarma</td><td>«Recuérdame en 20 minutos sacar la ropa» / «Recuérdame a las 18:30 regar las plantas»</td></tr>
<tr><td><code>stackchan_duo_pomodoro</code></td><td>Pomodoro: empezar (trabajo, descanso, ciclos), parar, ver cómo va</td><td>«Empieza un pomodoro de 25 y 5 en David» / «¿Cuánto queda del pomodoro?»</td></tr>
<tr><td><code>stackchan_duo_camera</code></td><td>Contraste y exposición de la cámara, de -2 a 2 (0 = normal); se guarda</td><td>«Sube un poco el contraste de la cámara de Leti»</td></tr>
<tr><td><code>stackchan_duo_follow</code></td><td>Seguir tu cara con la cabeza, suave (5 a 270 s); para sola tras 30 s sin verte. Necesita OpenCV en el PC</td><td>«David, sígueme con la mirada un minuto»</td></tr>
<tr><td><code>stackchan_duo_seek</code></td><td>Los dos se buscan con la cámara (cabeza abajo, giros muy lentos; el buscado pinta la pantalla de color). Al encontrarse: «¡Te encontré!», cara tímida y arcoíris. Necesita OpenCV en el PC</td><td>«Buscaos el uno al otro»</td></tr>
<tr><td><code>stackchan_duo_find_me</code></td><td>Un robot te busca moviendo la cabeza despacio y haciendo fotos; al verte te mira y dice «¡Bieeen! ¡Te encontré! ¡Yujuu!». Necesita OpenCV en el PC</td><td>«Leti, búscame»</td></tr>
<tr><td><code>stackchan_duo_slideshow</code></td><td>Carrusel de las fotos (.jpg) de /fotos (SD), en bucle (2 a 60 s por foto), cada una a pantalla completa (llena la pantalla recortando lo que sobra; admite fotos de hasta 2 MB, también JPEG progresivos; mientras suena la música de la SD o graba el micro solo enseña las de hasta 400 KB no progresivas, para no cortar el sonido, y una progresiva muy alargada puede saltarse por memoria). Tocar la cabeza lo para</td><td>«Pon el carrusel de fotos en David»</td></tr>
<tr><td><code>stackchan_duo_volume</code></td><td>Ajuste fino del volumen de su voz en el PC (20 a 200 %, 100 = normal)</td><td>«Sube el volumen de Leti a 140»</td></tr>
<tr><td><code>stackchan_duo_sleep</code></td><td>Dormir o despertar uno o los dos</td><td>«Duerme a los dos robots» / «Despierta a Leti»</td></tr>
<tr><td><code>stackchan_duo_autopilot</code></td><td>Modo automático: escenas solas cada 1 a 3 min si nadie los usa (en silencio de 23 a 8)</td><td>«Apaga el modo automático» / «¿Cómo va el modo automático?»</td></tr>
<tr><td><code>stackchan_duo_ir_test</code></td><td>Prueba de infrarrojos (ahora no funciona: IR apagado)</td><td>«Haz la prueba de infrarrojos»</td></tr>
<tr><td><code>stackchan_duo_find</code></td><td>Buscarse con infrarrojos (ahora no funciona: IR apagado)</td><td>«Que David y Leti se busquen»</td></tr>
</table>
<p><small>Para recuerdos, estado de ánimo, juegos, avisos de Claude al terminar, buenos días, aire, vigilante de gatos, modo Navidad y bailar con música, mira «Rutinas solas» y «Recuerdos y juegos».</small></p>
</section>

<section id="musica"><h2><span class="ico">🎵</span>Música y radio</h2>
<p>La <b>música de la tarjeta SD</b> se maneja con los botones de /status («Música SD y cámara») o pidiéndoselo a Claude (<code>stackchan_sd_play</code>, <code>_next</code>, <code>_stop</code>, <code>_list</code>, en la lista de herramientas). El volumen, en la fila 🔊 Volumen de /status.</p>
<p>La <b>radio por internet</b> la descodifica el PC y la manda al robot, así que necesita Claude Desktop abierto. Herramienta <code>stackchan_radio</code>: poner, parar, volumen, qué suena, lista de emisoras y prueba de emisoras.</p>
<table><tr><th>Emisora</th><th>Nombre para pedirla</th></tr>
<tr><td>Kiss FM</td><td>kiss</td></tr>
<tr><td>Rock FM</td><td>rockfm</td></tr>
<tr><td>FM Radio (Zeno)</td><td>zeno</td></tr>
<tr><td>LOS40</td><td>los40</td></tr>
<tr><td>LOS40 Classic</td><td>los40classic</td></tr>
<tr><td>Radio 3 (RNE)</td><td>radio3</td></tr></table>
<p>También vale cualquier dirección http(s) de una emisora (MP3, AAC o .m3u8). Robot: David, Leti o los dos. Volumen 5 a 100 (60 si no dices nada); solo cambia la radio, la voz va aparte.</p>
<p>Ejemplos: «Pon Rock FM en David», «Pon Radio 3 en los dos robots a volumen 40», «Baja la radio a 30», «¿Qué suena?», «Para la radio», «Comprueba las emisoras». Para emisoras propias: «Añade a la radio esta emisora: &lt;dirección&gt;, se llama X» y «Quita la emisora X». También se maneja con la caja <b>Radio</b> de <a href="/status">/status</a>.</p>
<p><small>Si el robot habla o escucha, la radio se pausa sola y vuelve unos 6 s después. Mientras suena, el micro no oye (las órdenes de voz esperan), el modo automático no hace escenas y las fotos pueden dar «ocupado». Altavoz mono y pequeño (24 kHz). Kiss FM tarda unos 5 s en empezar y suena peor (56 kbps).</small></p>
</section>

<section id="rutinas"><h2><span class="ico">✨</span>Rutinas: lo que hacen por su cuenta</h2>
<p>Pasan con Claude Desktop abierto y el modo automático encendido. Callan de 23 a 8 h. Son funciones nuevas; puede que aún no las hayas probado con los robots.</p>
<h3>Buenos días</h3>
<p>Entre las 8 y las 13 h, un robot mira despacio alrededor cada 5 min (cada 15 tras una hora sin ver a nadie). La primera vez que te ve, entre los dos te cuentan el día, el tiempo, tu agenda y un titular, una vez al día. También si les dices «buenos días» (la primera vez del día sin nombre; después «David, buenos días», hasta las 14 h). Vía Claude: «que me den los buenos días» (<code>stackchan_duo_morning</code>). El tiempo y la agenda necesitan una línea cada uno en el <code>.env</code>: <code>STACKCHAN_WEATHER_PLACE</code> y <code>STACKCHAN_AGENDA_ICS</code>.</p>
<h3>El tiempo, una vez al día</h3>
<p>Una vez al día, entre las 10 y las 22 h y nunca en tu horario de trabajo, David o Leti te pregunta «¿Quieres saber qué tiempo va a hacer hoy y mañana?». Cuando se pongan verdes, contesta «sí, sí» o «no, no». Si dices que sí, te cuentan lo que queda de hoy (a partir de las 16 h) y la previsión de mañana, con la temperatura media (por ejemplo «entre 12 y 14 grados, con 13 de media») y aviso si conviene paraguas o si hará viento. La previsión viene de MeteoGalicia y, si no responde, de Open-Meteo. Antes del tiempo de hoy sale unos 3 segundos un icono animado a pantalla completa con la palabra «Hoy», y otro con «Mañana» antes del de mañana (hay 12: sol, sol con nube, nubes, niebla, llovizna, lluvia, chubascos, nieve, tormenta, viento, luna y luna con nube; las lunas solo para lo que queda de hoy cuando ya es de noche). Cuando ya te lo han contado, no vuelven a preguntar hasta el día siguiente; si dices que no, no contestas o no te entienden, lo vuelven a intentar como mucho una vez por hora (igual que con los titulares). Vía Claude: «que me pregunten ahora por el tiempo» (<code>stackchan_duo_weather</code>). La ciudad se pone en el <code>.env.tiempo</code> con <code>STACKCHAN_WEATHER_ASK_PLACE</code> (por ejemplo «Madrid: 40.4168, -3.7038») y, para usar MeteoGalicia, con <code>STACKCHAN_WEATHER_METEOGALICIA=</code> y el código INE del concello (solo Galicia; por ejemplo 27028 para Lugo); en el <code>.env</code>, <code>STACKCHAN_WEATHER_ASK_HOURS</code> cambia las horas y <code>STACKCHAN_WEATHER_ASK=0</code> lo apaga. Los cambios valen al reiniciar Claude Desktop.</p>
<h3>Aire cargado</h3>
<p>David compara el sensor de gases del ENV Pro con el aire más limpio de los últimos 3 días y, si baja del 50 % durante unos 10 min, pone cara de mareo y piden ventilar (como mucho cada 3 h, nunca de 23 a 8). Avisa cuando mejora. No mide CO₂, necesita unas 6 h de lecturas para empezar y 40 min después de encender el robot. Vía Claude: «¿cómo está el aire?» (<code>stackchan_duo_air</code>).</p>
<h3>Vigilante de gatos</h3>
<p>Entre escena y escena, uno de los robots mira un instante con la cámara cada 30 s, por turnos. Cada media hora como mínimo puede hacer además una patrulla girando la cabeza despacio. Si ve un gato, le hace una foto y los dos le saludan; luego descansa 15 min, y a un gato dormido en la misma postura no le repite el saludo. No mira de 23 a 8 h, ni en silencio, dormido, en modo salida o con música. Las fotos se guardan en <code>C:\Users\David\stackchan-fotos\gatos</code>. Vía Claude: «¿está encendido el vigilante de gatos?», «busca al gato», «enseñame la última foto del gato», «apaga el vigilante de gatos» (<code>stackchan_duo_cats</code>). Puede confundir un perro o un peluche con un gato; necesita los robots encendidos y Claude Desktop abierto.</p>
<h3>Modo Navidad (hasta el 6 de enero de 2027)</h3>
<p>Solo hasta el 6 de enero de 2027 incluido; luego se apaga solo. Al hablar, David se ilumina de rojo y Leti de verde. Por su cuenta, a ratos recitan un villancico por turnos sobre música de campanitas (como mucho uno cada 20 min), hacen luces rojas y verdes o charlan de las fiestas. Por voz: «Chicos, cantad un villancico», «Leti, pon las luces de Navidad», «David, ¿cuánto falta para Nochevieja?», «Leti, feliz Navidad». Vía Claude (<code>stackchan_duo_navidad</code>): cantar un villancico (campana, peces, noche, cascabel, deseos), luces, diálogo, ensayo de las campanadas (minuto y medio), encender o apagar el modo y ver el estado. Hay 11 villancicos, cada uno como una pequeña escena (diálogo antes y después, movimientos de quien escucha y luces del color de cada robot): además de los de antes, Hacia Belén va una burra, Arre borriquito, La marimorena, Ay del chiquirritín, Ya vienen los Reyes Magos y «El robot del tambor» (letra y melodía propias). En <code>stackchan_duo_navidad</code>, el villancico puede ser burra, borriquito, marimorena, chiquirritin, reyes o tambor; por voz sale uno al azar.</p>
<p><b>Nochevieja:</b> avisos a las 20, 21, 22, 23, 23:30, 23:45 y 23:55; cuenta atrás de 10 a 1 y doce campanadas, una cada 3 s, desde las 00:00. Es la única noche con excepción al silencio de 23 a 8 (hasta las 00:30), y solo para esto y las órdenes de voz. No cantan de verdad: recitan la letra sobre la melodía. Si dices «silencio», también callan los avisos de Nochevieja. Necesita el PC encendido y sin suspender, Claude Desktop abierto y los dos robots conectados.</p>
<h3>Bailar al oír música</h3>
<p>Si los micros de los robots oyen música en la habitación, los dos se ponen a bailar solos, sin pitidos. Tardan unos 10-20 segundos en darse cuenta, hacen hasta 3 bailes mientras suena la música y luego descansan 10 minutos. Las órdenes por voz siguen funcionando con la música puesta. «Parar» en /status corta el baile y empieza ese descanso. No bailan de 23 a 8 h, ni en silencio, dormidos, con el modo automático apagado, ni cuando suena la radio o la SD de los propios robots. Vía Claude (<code>stackchan_duo_music</code>): «¿está encendido lo de bailar con la música?», «apaga el baile con música», «enciende el baile con música». Necesita el PC encendido y Claude Desktop abierto; con música muy baja o gente hablando por encima puede que no bailen. Si uno de los dos se desconecta o está apagado, el otro baila solo y el que falta se une al volver. El sonido se analiza en el PC y no se guarda.</p>
<h3>Luces al ritmo de la música</h3>
<p>Además de bailar, los robots pueden poner las luces al ritmo de la música de la habitación, en su color o el que les hayas puesto. Tardan unos 10 segundos en coger el ritmo. Se enciende o apaga en /status, en la caja <b>Luces</b>, con <b>«Con la música»</b>; viene encendido y no funciona de 23 a 8. Aunque apagues las luces a mano, vuelven en cuanto hay música: para que no lo hagan, usa ese interruptor.</p>
<h3>Juegan entre ellos</h3>
<p>David y Leti también juegan solos entre ellos a piedra, papel o tijera y al tres en raya, como mucho una partida cada 25 minutos. En el tres en raya el tablero sale en las dos pantallas tras cada jugada. También puedes pedirlo por voz: «Chicos, jugad» (alternan los dos juegos), «Chicos, jugad a tres en raya» o «Chicos, jugad a piedra, papel o tijera». Con «jugamos» (en vez de «jugad») juegan contigo, como antes.</p>
<h3>Mensajes en morse</h3>
<p>De vez en cuando (como mucho cada 30 minutos) David o Leti lanza un mensaje corto en morse con sus luces, azules o rosas, y el otro le responde. No suena nada, así que puede salir a cualquier hora, también de 23 a 8, y no despierta a un robot que esté dormido. Si solo hay un robot encendido, el mensaje es para ti («Bebe agua», «Dame un churu»...). En la pantalla salen el texto y sus puntos y rayas. Al acabar un mensaje en morse cariñoso, los dos ponen cara de enamorados unos 6 segundos (ojos de corazón con los estilos Búho, Gato, Nutria y Ardilla; sonrisa con un corazón rojo en los Oficiales). Después de un mensaje en morse gracioso —y también de los chistes, las charlas y los piques hablados— cada uno pone una cara según el remate: risa, aburrimiento, enfado, chulería, tristeza o mareo. Se puede ocultar con el interruptor <b>«Morse»</b> de /status (caja <b>Pantalla</b>, encima de «Subtítulos»), en cada robot. A mano, pídeselo a Claude: «que los robots hablen en morse» (<code>stackchan_duo_morse</code>, que admite también un texto y a qué robot). No hay orden de voz. En el <code>.env</code>, <code>STACKCHAN_MORSE_EVERY_MIN</code> cambia cada cuánto sale (<code>0</code> lo apaga).</p>
<h3>Se hacen fotos y las comentan</h3>
<p>De vez en cuando, como mucho una vez cada hora, uno de los dos gira despacio la cabeza, hace una foto y el otro comenta lo que sale (una taza, el sofá, un gato, una persona…). Se turnan. La foto se analiza en el ordenador de casa y no sale a internet. Cada foto sustituye a la anterior en /fotos/ultima.jpg, en la SD del robot que la hace, así que no se llena. Si no reconocen nada, lo dicen con humor. Se ajusta en el <code>.env</code> con <code>STACKCHAN_PHOTO_EVERY_MIN</code> (minutos mínimos entre fotos; 60 por defecto, 0 = nunca). Antes de cada foto, el robot mira la luz que hay, hasta unos 4 segundos, y ajusta la cámara para esa foto: con poca luz, más exposición; si se quema, menos. Casi a oscuras la foto puede salir oscura, con grano o algo movida. Tu ajuste de contraste y exposición no cambia.</p>
<h3>Cumpleaños</h3>
<p>El día que pongas en <code>STACKCHAN_BIRTHDAY</code> (formato «1 de enero», en el <code>.env</code> o en <code>.env.cumple</code>, que git ignora), los dos robots te felicitan la primera vez que te ven o les hablas: diálogo, canción a dúo, baile y luces, justo antes de los buenos días si es por la mañana. Si a las 20:00 no te han visto, te felicitan igual con la canción y guardan el baile para cuando aparezcas. Solo de 8:00 a 22:55; si el PC estaba apagado, al encenderlo ese día. Vía Claude: <code>stackchan_duo_birthday</code> (estado o ensayo, la fiesta entera de unos dos minutos).</p>
<h3>Cara de concentración cuando trabaja Claude</h3>
<p>Cuando Claude Desktop usa las herramientas de los robots, el robot pone cara de concentración (la mantiene unos 30 s) y cara contenta al terminar. Si Claude solo escribe en el chat, sin tocar los robots, no se entera. <small>(Idea tomada de Owly-Bot, licencia Apache 2.0.)</small></p>
</section>

<section id="extra"><h2><span class="ico">🎲</span>Recuerdos, juegos y otras cosas de Claude</h2>
<h3>Recuerdos y estado de ánimo</h3>
<p>Puedes pedirles que recuerden cosas: «David, recuerda que el jueves hay médico», «¿qué recuerdas?», «olvida eso». Y preguntarles cómo están: «David, ¿cómo estás?» o acariciándole la cabeza. Vía Claude: <code>stackchan_duo_memory</code> (recuerdos) y <code>stackchan_duo_mood</code> (estado de ánimo).</p>
<h3>Juegos</h3>
<p><b>Trivial friki:</b> di «Leti, jugamos al trivial». Leti hace 3 preguntas y David da pistas malas. Contesta cuando Leti se ponga verde, mejor con una frase entera («la respuesta es…»), porque el micro se come las palabras sueltas. Tienes dos intentos; «paso» salta la pregunta y «basta» termina. En cuanto se pone verde ya está grabando; si no te oye, te lo dice y no gastas intento, y si fallas te repite lo que ha entendido y te queda otro intento. Cada lunes hay 15 preguntas nuevas, sin reiniciar nada; si faltan, los robots las añaden solos.</p>
<p><b>Piedra, papel o tijera:</b> di «David, piedra, papel o tijera» (o a Leti). Al oír «¡ya!», enseña la mano a unos dos palmos de su cámara y no la muevas hasta que conteste. Son 3 rondas; con poca luz puede pedirte que repitas.</p>
<p>«David, ¿jugamos?» elige uno de los dos juegos al azar. Vía Claude: <code>stackchan_duo_play</code> (juego: trivial o piedra; robot; rondas 1-5).</p>
<h3>Recordatorios y pomodoro</h3>
<p>Se crean pidiéndoselo a Claude (<code>stackchan_duo_reminder</code>, <code>stackchan_duo_pomodoro</code>) o con la caja «Tiempo» de /status, y se guardan en el robot, así que suenan aunque el PC esté apagado (al reiniciar el robot se borran). Cuando toca sale una tarjeta con el texto, pita cada pocos segundos y los LEDs se ponen naranjas, hasta 2 min. Para pararla: toca la cabeza o la pantalla, o agita el robot. Si suena estando dormido, vuelve a dormirse al pararla. De 23 a 8 no pita: solo la tarjeta y una luz tenue. El pomodoro alterna trabajo y descanso (25 y 5 min si no dices otra cosa); debajo de la cara se ve la cuenta atrás, por ejemplo «Trabajo 1/4  24:59», y suena una alarma en cada cambio.</p>
<h3>Avisos de Claude al terminar</h3>
<p>Cuando Claude termina una tarea, un hilo o un paso importante, el robot lo avisa dentro de «Avisos»: en la pantalla, con un icono naranja y «tarea terminada», «hilo terminado» o «paso terminado» y las luces parpadeando en naranja; y en voz, según la opción <b>«Decir avisos»</b> de /status (ver «Avisos (móvil y Claude)»). Se turnan y nunca hablan los dos a la vez. Pídelo con «avísame por voz cuando termines». Vía Claude: <code>stackchan_duo_notify</code> (kind = tarea, hilo o paso). Solo funciona con el PC conectado; de 23 a 8 h, o si están dormidos, sale solo en pantalla y luces (sin voz), y si llevan 40 s sonando no habla.</p>
</section>

<section id="web"><h2><span class="ico">🌐</span>Páginas web del robot</h2>
<p>Cambia la IP según el robot (.235 David, .243 Leti). Los enlaces abren las de este robot. Basta con abrir <code>http://192.168.1.235</code> (David) o <code>http://192.168.1.243</code> (Leti), sin <code>/status</code>: la página principal lleva sola a /status.</p>
<table><tr><th>Dirección</th><th>Qué muestra</th></tr>
<tr><td><a href="/status">/status</a></td><td>Estado: ambiente, tarjetas NFC, gráficas de evolución (día, semana, mes, año), modos (noche, reposo, brillo, recordatorios, pomodoro), servos, batería, Wi-Fi, última foto</td></tr>
<tr><td><a href="/status.json">/status.json</a></td><td>Lo mismo en datos</td></tr>
<tr><td><a href="/env">/env</a> y <a href="/env/history">/env/history</a></td><td>Temperatura, humedad y presión, ahora y su histórico</td></tr>
<tr><td><a href="/brightness">/brightness</a></td><td>Brillo de pantalla y LEDs, brillo automático, luz que ve el sensor y si está en modo noche</td></tr>
<tr><td><a href="/standby">/standby</a></td><td>Cómo se mueve en reposo</td></tr>
<tr><td><a href="/reminders">/reminders</a> y <a href="/pomodoro">/pomodoro</a></td><td>Recordatorios pendientes y pomodoro</td></tr>
<tr><td><a href="/subtitles">/subtitles</a></td><td>Si los subtítulos están encendidos y su tamaño</td></tr>
<tr><td><a href="/camera/tune">/camera/tune</a></td><td>Contraste y exposición de la cámara</td></tr>
<tr><td><a href="/radio/state">/radio/state</a></td><td>Qué emisora suena</td></tr>
<tr><td><a href="/sleep">/sleep</a></td><td>Si está dormido</td></tr>
<tr><td><a href="/face">/face</a></td><td>Cara puesta</td></tr>
<tr><td><a href="/sd/list">/sd/list</a> y <a href="/sd/status">/sd/status</a></td><td>Archivos y estado de la microSD</td></tr>
<tr><td><a href="/servo/status">/servo/status</a>, <a href="/touch/status">/touch/status</a>, <a href="/playback/status">/playback/status</a></td><td>Cabeza, sensor de toque y audio</td></tr>
<tr><td><a href="/units/events">/units/events</a></td><td>Últimas tarjetas NFC</td></tr>
<tr><td><a href="/ayuda">/ayuda</a></td><td>Esta guía</td></tr></table>
</section>

<section id="wifi"><h2><span class="ico">📶</span>Wi-Fi y estado del robot</h2>
<p>En <a href="/status">/status</a>, la tarjeta <b>Wi-Fi</b> muestra: Conectado, Red, Señal, IP, <b>Punto Wi-Fi</b> (a qué punto del mesh está conectado —un código tipo AA:BB:CC:DD:EE:FF— y el canal), <b>Conectado desde hace</b>, <b>Cortes desde el arranque</b> (con cuánto hace del último y un número de motivo) y <b>Cambios por señal floja</b>. La tarjeta <b>Firmware</b> muestra Versión, Compilado, Encendido desde hace, <b>Último reinicio</b> (el motivo, en inglés: power-on, brownout, panic…), Memoria libre y PSRAM libre. También enseña el nombre del robot (fila «Robot»; sale «Stack-chan» hasta que el PC se lo dice) y, en el firmware normal, pone «normal».</p>
<p>Cuando el robot no encuentra ninguna Wi-Fi conocida, en la pantalla pone <b>«Configurar Wi-Fi»</b> y crea una red abierta (sin contraseña) llamada <b>StackChan-Setup</b>. Conéctate a ella con el móvil y debería salir solo el aviso de «iniciar sesión en la red»; si no sale, abre <code>http://4.3.2.1</code> en el navegador (y si no carga, apaga los datos móviles). Ahí eliges tu Wi-Fi de la lista o escribes su nombre, pones la contraseña y pulsas <b>«Guardar y reiniciar»</b>. Si en 5 minutos nadie abre la página, el robot se reinicia y vuelve a intentar la Wi-Fi guardada.</p>
<p>Sin tocar nada, el robot elige el punto del mesh con mejor señal y, si baja de −70 dBm, mira más o menos cada minuto si hay otro punto claramente más fuerte (10 dB o más) y salta a él cuando no está hablando, grabando, bailando ni usando la cámara. Si tras 10 intentos no encuentra ninguno mejor, pasa a mirar cada 5 minutos.</p>
</section>

<section id="pc"><h2><span class="ico">💻</span>El PC: PowerShell y grabar</h2>
<p>Grabar el firmware normal (rama dos-robots). Con los dos robots por USB, pon el puerto de cada uno:</p>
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
<h3>Actualizar por Wi-Fi (OTA)</h3>
<p>A partir de la próxima grabación (hace falta una última por cable para activarlo), el firmware se puede actualizar por Wi-Fi, sin cable.</p>
<p>Vía Claude: «actualiza los robots» (<code>stackchan_firmware_update</code>, acción install o status; robots ambos, A o B). Compila en el PC e instala uno detrás de otro; si falla el primero, el segundo no se toca.</p>
<p>En PowerShell, desde <code>C:\Users\David\stackchan-mcp</code>:</p>
<pre>uv run python -m mcp_server.firmware_update</pre>
<p>(opciones <code>--robots A</code> o <code>B</code>, y <code>--no-build</code>.) El robot muestra «Actualizando» y se reinicia. Si el firmware nuevo no arranca bien o no se le puede contactar en 4 minutos, vuelve solo al anterior. Si está hablando, bailando o con la radio puesta, espera hasta 3 minutos.</p>
<p><small>El firmware «voz» (ESP-SR, «Hi ESP», órdenes en inglés) está en la rama esp-sr; mira <code>docs/esp-sr-voice-commands.md</code> en esa rama. Los cambios se suben con GitHub Desktop.</small></p>
<h3>Ajustes: los archivos .env</h3>
<p>En la carpeta <code>stackchan-mcp</code> del PC hay unos archivos <code>.env</code> con tus ajustes (uno por tema). No se suben a GitHub (git los ignora), así que tus datos no salen del PC. Cada línea es <code>NOMBRE=valor</code> y los cambios valen al reiniciar Claude Desktop. Los valores de abajo son de ejemplo.</p>
<p>En <code>.env</code> (el principal):</p>
<ul>
<li><code>MAC_IP</code>: la IP del PC en tu red (por ejemplo <code>192.168.1.50</code>).</li>
<li><code>STACKCHAN_WEATHER_PLACE</code>: la ciudad para los buenos días (por ejemplo <code>Madrid</code>).</li>
<li><code>STACKCHAN_AGENDA_ICS</code>: la dirección <code>.ics</code> de tu calendario, para los buenos días.</li>
<li><code>STACKCHAN_PHOTO_EVERY_MIN</code>: minutos mínimos entre las fotos que comentan solos (por ejemplo <code>60</code>; <code>0</code> = nunca).</li>
<li><code>STACKCHAN_WEATHER_ASK</code>: <code>0</code> apaga la pregunta diaria del tiempo.</li>
<li><code>STACKCHAN_WEATHER_ASK_HOURS</code>: la franja en que preguntan el tiempo (por ejemplo <code>10-22</code>).</li>
<li><code>STACKCHAN_VOICE_PROMPT</code>: la pista de palabras para entender mejor las órdenes de voz (<code>0</code> la quita).</li>
<li><code>STACKCHAN_MORSE_EVERY_MIN</code>: cada cuántos minutos, como mucho, lanzan un mensaje en morse (<code>0</code> lo apaga).</li>
</ul>
<p>En <code>.env.tiempo</code> (la pregunta del tiempo):</p>
<ul>
<li><code>STACKCHAN_WEATHER_ASK_PLACE</code>: la ciudad, en formato <code>Nombre: latitud, longitud</code> (por ejemplo <code>Madrid: 40.4168, -3.7038</code>).</li>
<li><code>STACKCHAN_WEATHER_METEOGALICIA</code>: el código INE del concello para usar MeteoGalicia (solo Galicia; por ejemplo <code>27028</code> para Lugo). Sin esta línea usa Open-Meteo.</li>
</ul>
<p>En <code>.env.cumple</code> (el cumpleaños, que git ignora aparte):</p>
<ul>
<li><code>STACKCHAN_BIRTHDAY</code>: la fecha, en formato <code>1 de enero</code>.</li>
</ul>
</section>

<section id="otropc"><h2><span class="ico">📦</span>Pasar todo a otro PC</h2>
<p>El servidor vive en la carpeta <code>stackchan-mcp</code> del PC. Para llevarlo a otro PC: copia la carpeta entera (no la clones de GitHub, porque allí faltan a propósito los archivos con claves <code>.env</code> y <code>firmware/src/config.h</code>); copia también los recuerdos (<code>C:\Users\David\.stackchan\recuerdos.json</code>, si ya hay alguno guardado) y la entrada «stackchan» de la configuración de Claude Desktop; instala <code>uv</code> y ejecuta <code>uv sync</code>; cambia <code>MAC_IP</code> en el <code>.env</code> por la IP del PC nuevo y abre el puerto 5099 en el firewall. Los robots no hace falta volver a grabarlos (su firmware solo lleva la Wi-Fi), salvo que cambies de red Wi-Fi. La carpeta copiada debe incluir también <code>firmware/src/ota_key.inc</code> (la clave para actualizar por Wi-Fi, que no se publica en GitHub); si se pierde, hay que grabar una vez por cable. No tengas el servidor encendido en dos PC a la vez.</p></section>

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
<script>{const th=document.querySelector('#thm');th.value=document.documentElement.dataset.theme||'';th.onchange=()=>{const v=th.value;if(v)document.documentElement.dataset.theme=v;else delete document.documentElement.dataset.theme;try{localStorage.setItem('scTheme',v)}catch(e){}};}</script>
</body></html>)HTML";
