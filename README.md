# Stack-chan MCP (versión personal)

Robot **Stack-chan** sobre **M5Stack CoreS3** que se controla desde Claude
Desktop (o cualquier otro cliente MCP). Con él, Claude puede hablar por el
altavoz del robot, escuchar por su micrófono, hacer fotos con su cámara, mover
la cabeza, cambiar la cara de la pantalla y leer la temperatura, la humedad,
la presión y la calidad del aire.

## Proyecto original

| | |
|---|---|
| Proyecto | **stackchan-mcp** |
| Autores | **migratorywhale** e **Isa** (xiaoke / 小克) y colaboradores |
| GitHub | <https://github.com/migratorywhale/stackchan-mcp> |
| Licencia | MIT |

A su vez se basa en **Stack-chan**, el robot de código abierto creado por
**ししかわ (Shishikawa)**: <https://github.com/m5stack/StackChan>.

Este repositorio es un fork con cambios propios. El README original, en inglés
y mucho más detallado, está en [README.en.md](README.en.md). La licencia es
MIT (ver [LICENSE](LICENSE) y [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)).

### Cambios respecto al original

- Sensor **ENV Pro (BME688)**: temperatura, humedad, presión y gas, también en
  pantalla.
- Lista y reproducción de **MP3/WAV de la microSD**.
- Página web `/status` con el estado del robot y pantalla de arranque.
- Voz en español: **edge-tts** para hablar y **Whisper** local para entender.
- Firmware de **órdenes de voz sin internet (ESP-SR)**, en la rama `esp-sr`.

## Cómo funciona

```
Claude Desktop  ──MCP──▶  servidor MCP (Python, en el PC)  ──HTTP──▶  Stack-chan (CoreS3)
```

1. **Firmware** (`firmware/`, Arduino + PlatformIO). Corre en el CoreS3, se
   conecta a la wifi y abre una API HTTP en el puerto 80: reproducir audio,
   grabar, mover los servos, cambiar la cara, hacer fotos, leer sensores y
   la microSD.
2. **Servidor MCP** (`mcp_server/`, Python). Corre en el PC. Claude Desktop lo
   arranca y le da a Claude herramientas como `stackchan_say`,
   `stackchan_listen`, `stackchan_see`, `stackchan_move`, `stackchan_face`,
   `stackchan_sense` o `stackchan_sd_play`.
3. Cuando Claude quiere hablar, el servidor convierte el texto en audio con
   edge-tts y se lo manda al robot. Cuando quiere escuchar, descarga la
   grabación del robot y la pasa a texto con Whisper. Las fotos y los datos de
   los sensores vuelven a Claude directamente.

Además, el robot reacciona solo: si le acaricias la tira táctil de arriba
pone cara de contento y mueve la cabeza.

## Material

- M5Stack CoreS3 con el cuerpo y los servos de Stack-chan.
- Opcional: unidad ENV III o ENV Pro en el puerto I2C, y una microSD.
- Un PC con Python 3.11 o superior en la misma wifi que el robot.

## Ramas

| Rama | Contenido |
|------|-----------|
| `local-mods` | Firmware normal con mis cambios. |
| `esp-sr` | Igual, más el firmware de órdenes de voz (`firmware/sr`). |
| `master` | Copia del proyecto original. |

## Configuración

Las contraseñas y claves **no están en el repositorio**. Van en dos ficheros
que git ignora (`firmware/src/config.h` y `.env`) y que se crean a mano a
partir de las plantillas. Nunca los subas a GitHub.

### 1. Wifi del robot

Desde la carpeta del proyecto:

```powershell
Copy-Item firmware\config.h.example firmware\src\config.h
```

Abre `firmware\src\config.h` y cambia estas líneas:

```c
#define WIFI_NETWORK_COUNT 2

#define WIFI_SSID_0       "nombre-de-tu-wifi"
#define WIFI_PASSWORD_0   "contraseña-de-tu-wifi"

#define WIFI_SSID_1       "wifi-del-movil"      // segunda red, opcional
#define WIFI_PASSWORD_1   "contraseña-del-movil"
```

La wifi tiene que ser de **2,4 GHz**. Si solo usas una red, pon
`WIFI_NETWORK_COUNT 1`. El resto del fichero (volumen, micrófono...) puede
quedarse como está.

Si el robot no logra conectarse a ninguna red, crea su propia wifi abierta
llamada **StackChan-Setup**. Conéctate a ella con el móvil, abre
`http://192.168.4.1` y elige tu red. Esa red queda guardada en el robot y tiene
prioridad sobre las de `config.h`.

Cuando el robot se conecta, su IP aparece en la pantalla. Apúntala.

### 2. Servidor MCP (PC)

```powershell
Copy-Item .env.example .env
```

Abre `.env` y cambia como mínimo:

```ini
STACKCHAN_IP="192.168.1.50"   # IP del robot (la de su pantalla)
MAC_IP="192.168.1.10"         # IP de este PC en la misma red
TTS_ENGINE="edge-tts"         # voz gratuita, sin clave
```

Opcional:

- `WHISPER_LANGUAGE="es"` (idioma de lo que oye; `auto` para detectarlo) y
  `WHISPER_MODEL="small"`.
- Si prefieres Fish Audio o ElevenLabs para la voz, sus claves también van en
  `.env` (`FISH_AUDIO_KEY`, `ELEVENLABS_API_KEY`...).

## Compilar y grabar el firmware

Necesitas [PlatformIO](https://platformio.org/) (extensión de VS Code o
`pip install platformio`). Conecta el CoreS3 por USB y, desde la carpeta
`firmware`, ejecuta estos comandos de uno en uno:

```powershell
cd firmware
```

```powershell
pio run -e m5stack-cores3 -t upload
```

```powershell
pio run -t uploadfs
```

El primero compila y graba el programa. El segundo sube las caras
(`firmware/data/`); solo hace falta la primera vez o si cambias las caras.
Para ver los mensajes del robot: `pio device monitor`.

Firmware de órdenes de voz (solo en la rama `esp-sr`), desde la raíz del repo:

```powershell
pio run -d firmware/sr -t upload
```

## Conectarlo a Claude Desktop

Instala [uv](https://docs.astral.sh/uv/) y, desde la carpeta del proyecto:

```powershell
uv sync
```

Abre la configuración de Claude Desktop (**Configuración > Desarrollador >
Editar configuración**) y añade el servidor, cambiando la ruta por la tuya:

```json
{
  "mcpServers": {
    "stackchan": {
      "command": "uv",
      "args": ["--directory", "C:\\ruta\\a\\stackchan-mcp", "run", "python", "-m", "mcp_server.server"]
    }
  }
}
```

El servidor lee solo el `.env` de la carpeta del proyecto. Reinicia Claude
Desktop y pídele, por ejemplo, «di hola con Stack-chan» o «haz una foto con
Stack-chan». Más clientes y opciones en
[docs/mcp-client-setup.md](docs/mcp-client-setup.md).
