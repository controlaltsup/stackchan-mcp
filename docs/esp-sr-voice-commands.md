# Offline voice commands (ESP-SR) — `firmware/sr`

A second build of the same firmware sources with Espressif ESP-SR
(WakeNet9 "Hi ESP" + MultiNet7 English). The normal build
(`firmware/platformio.ini`, env `m5stack-cores3`) is unchanged: every SR
line is guarded by `#if STACKCHAN_SR_ENABLED`, which only `firmware/sr`
defines.

## Why a separate project

ESP-SR for Arduino (`libraries/ESP_SR`, `esp32-hal-sr`) only exists in
arduino-esp32 3.x. The normal build stays on PlatformIO `espressif32@7.0.0`
(arduino-esp32 2.0.17, IDF 4.4). The pioarduino platform installs packages
with the same names (`framework-arduinoespressif32`, `tool-esptoolpy`), and
in a shared `~/.platformio` the two builds overwrite each other. So
`firmware/sr/platformio.ini` sets its own `core_dir`
(`%USERPROFILE%\.platformio-sr`) and uses `src_dir = ../src`.

| | normal | SR |
|---|---|---|
| project | `firmware/` | `firmware/sr/` |
| platform | espressif32@7.0.0 | pioarduino 55.03.312 |
| Arduino core / IDF | 2.0.17 / 4.4 | 3.3.12 / 5.5 |
| partitions | default_16MB.csv | `firmware/partitions_sr.csv` |

## Build and flash

```sh
pio run -d firmware/sr               # build
pio run -d firmware/sr -t upload     # app + bootloader + partitions + srmodels.bin
```

`scripts/sr_models.py` adds `srmodels.bin` (3,340,296 bytes, from the
framework libs) at `0x890000` through `FLASH_EXTRA_IMAGES`, so the models
are written on every upload (pioarduino does not do this by itself).

### One-time install on Windows (long paths)

The arduino-esp32 3.3.12 libs archive contains paths longer than 260
characters (Matter headers for other chips) and fails to unpack when long
paths are disabled. The ESP32-S3 part was extracted by hand into
`%USERPROFILE%\.platformio-sr\packages\framework-arduinoespressif32-libs`
with a `.piopm` whose `spec.uri` is the release URL, so PlatformIO treats it
as installed. Run PlatformIO from PowerShell/cmd, not Git Bash (the IDF
tool installer refuses MSYS).

## Partitions (`partitions_sr.csv`)

| name | offset | size | note |
|---|---|---|---|
| nvs | 0x9000 | 0x5000 | same as default_16MB (Wi-Fi settings kept) |
| otadata | 0xe000 | 0x2000 | same |
| app0 | 0x10000 | 0x880000 (8.5 MB) | single slot; the firmware has no OTA updater |
| model | 0x890000 | 0x400000 (4 MB) | ESP-SR models (data/spiffs, label `model`) |
| spiffs | 0xc90000 | 0x360000 | same offset/size as default_16MB: face PNGs survive |
| coredump | 0xff0000 | 0x10000 | same |

Switching between the two builds does not erase SPIFFS or NVS. Note that
the normal build's `app1` (0x650000) overlaps the SR `app0`/`model` area,
so after going back to the normal build the old app1 contents are gone
(irrelevant without OTA). Two data/spiffs partitions exist, so the SR
build mounts SPIFFS by label (`SPIFFS.begin(true, "/spiffs", 10,
"spiffs")`); format-on-fail can never hit the models.

## How it works

- **Mic sharing**: ESP-SR does not open I2S. `mic_service` reads M5.Mic as
  before (16 kHz mono, 100 ms frames, now triple-buffered so each frame is
  complete) and pushes every frame into a 1 s PSRAM stream buffer
  (`srFeedMic`). The ESP-SR feed task (core 0) pulls from it through
  `sr_start(fill_cb, ...)`; the detect task runs on core 1 (fixed by
  `esp32-hal-sr`).
- **Deaf while the speaker plays**: CoreS3 shares I2S between mic and
  speaker, so during TTS, sounds and music the mic is off and no command
  can be heard. Music is stopped with a tap on the head sensor (or
  `POST /sd/stop`).
- **No RMS auto-recording** in this build (it would record every command).
  Long press on the head still records for Claude, and so does the voice
  command "send a message".
- **Phonemes**: `esp32-hal-sr` converts each phrase with `flite_g2p` at
  startup (MultiNet7 English), so phrases are plain English text.
- **Legacy I2S**: `pcm_stream_service` uses the IDF 5 `i2s_std` driver on
  IDF 5 (legacy and new drivers cannot be linked together on IDF 5).

## Using it

Say **"Hi ESP"**: thinking face, soft blue LEDs, ~6 s to say one command.
The command text is shown for 1.5 s (`noteActivity()` wakes the robot from
deep sleep). No command: LEDs return to the previous colour.

| command | phrases |
|---|---|
| photo (preview + click, saved to SD `/photos/IMG_0001.jpg`) | take a photo · take a picture · take a photograph |
| look left / right (yaw ∓40°, pitch 25°) | look left · turn left / look right · turn right |
| look up (pitch 60°) / down (pitch 15°) | look up / look down |
| look forward (home) | look forward · look ahead · look at me |
| nod / shake | nod · nod your head / shake your head |
| lights white / off | lights on · turn on the lights · turn on the light / lights off · turn off the lights · turn off the light |
| red / green / blue lights | red lights · turn red / green lights · turn green / blue lights · turn blue |
| record 5 s to SD `/recordings/REC_0001.wav` | record a sound · start recording |
| play the last recording (16→24 kHz) | play the recording · play recording |
| MP3 from SD root and `/music` | play music · play a song · play some music |
| next song | next song · skip song |
| stop music | stop music · stop playing · stop |
| volume | volume up · louder / volume down · quieter |
| voice message for Claude | send a message · message for claude · leave a message |
| SD card contents on screen for 10 s (tap closes it) | show sd card · show files · list files |

All head moves go through `servoMove()`/`servoHome()` (yaw −128..128°,
pitch 10..80°).

## SD card and music

- CS G4, SPI shared with the LCD (SCK 36, MOSI 37, MISO 35 = LCD D/C).
  Mounted lazily (`SPI.begin(36,35,37,4); SD.begin(4, SPI, 25 MHz)` as in
  M5Stack's CoreS3 example); every SD access holds the face display lock.
  No card: everything else keeps working.
- MP3: libhelix (bundled with arduino-esp32 3.x; the normal build pulls
  pschatzmann/arduino-libhelix v0.9.4 pinned by commit), streamed from SD in
  4 KB reads, downmixed to mono, resampled to 24 kHz, queued gaplessly into
  `M5.Speaker` channel 2 in 0.5 s chunks. Any voice playback from Claude
  (PCM, WAV, TCP/UDP stream) stops the music first. Music never starts while
  the microphone is recording for Claude; while it plays the mic is off and
  resumes when it stops. A tap on the head stops it.
- WAV (e.g. `/recordings/REC_0001.wav`): PCM 16-bit, mono/stereo, 8-48 kHz,
  at most 2 MB; read into PSRAM, resampled to 24 kHz mono and played through
  the PCM voice path.
- Since 2026-11-21 the SD card, music and WAV playback are in BOTH firmwares
  (normal and voice). Only `/sr/status` and the voice commands are SR-only.

## Photos and music in the voice build (2026-12-03)

- With ESP-SR running only ~20 KB of internal RAM is free, and ESP-SR
  cannot be stopped to make room (`sr_stop()` crashes in MultiNet
  `model_destroy`).
- Music works again (since 2026-12-03, second change): voice commands
  `play music`, `next song`, `volume up/down` and `POST /sd/play`,
  `/sd/next`, `/sd/volume`. The 0.5 s chunks are always in PSRAM; the
  input and PCM buffers go to PSRAM below 48 KB of internal free (always,
  with ESP-SR running). The decoder keeps ~3.5 KB in internal RAM (its
  small structs) and is freed when music stops. HTTP reports a refusal
  as the usual 409 "cannot play". `musicPlay()` refuses with "Low memory, try
  later" below 10 KB free / 6 KB largest block of DMA-capable internal
  RAM (12 KB for the camera). While music plays the mic is off,
  so "Hi ESP" is not heard: stop it with a head tap or `POST /sd/stop`.
  A photo stops the music first; music does not start during a camera
  session. Not yet checked on the robot (gaps while decoding from PSRAM).
- Photos work again: the camera runs in esp32-camera's PSRAM DMA mode
  (`esp_camera_set_psram_mode(true)` before `esp_camera_init`), so the
  frame goes straight to PSRAM and the driver no longer needs its 32 KB
  internal DMA bounce buffer; ~7 KB stays internal (cam_task stack, DMA
  descriptors, driver state). XCLK is 10 MHz in this build because DMA
  into PSRAM runs without burst and torn frames are not detectable.
- `initCamera()` refuses with `ESP_ERR_NO_MEM` (screen: "Low memory, try
  later", HTTP 500 "capture failed") when less than 12 KB of DMA-capable
  internal RAM is free or its largest block is under 6 KB. First set to
  16/8 KB; on the robot with Grove NFC, gesture and ENV units 16,164 B
  were free and the camera was refused for 220 B. A capture is refused
  while the mic records (it blocks `loop()`).
- Voice photos are saved to SD `/photos` ("Not saved: no SD card"
  without a card); `GET /snapshot` works. `POST /camera/session` stays
  503 in the voice build (it would hold the camera's RAM for up to 15 s).
- To make room, the voice build puts the pcmStream and downloadTask
  stacks (8 KB each) in PSRAM. Boot log on the robot with Grove units:
  `[MEM] After setup: internal DMA free 17588 B, largest block 13300 B`.
- The normal build is unchanged (arduino-esp32 2.x, internal DMA buffer).

## HTTP

- `GET /sr/status` (SR build only): enabled, wake word, listening, last
  wake/command, PSRAM used by ESP-SR, phrase list, music state.
- Both builds: `GET /sd/list?dir=/`, `GET /sd/status`,
  `POST /sd/play {"path":"/music/song.mp3"}` (an `.mp3`, a `.wav`, a folder
  ending in `/`, or no path: every .mp3 of `/` and `/music`),
  `POST /sd/stop`, `POST /sd/next`, `POST /sd/volume {"volume":0-255}` or
  `{"step":1|-1}`, `POST /sd/show` (SD listing on screen for 10 s; 503
  without a card). Paths with `..`, backslashes or control characters are
  rejected (400).
- MCP tools: `stackchan_sd_list`, `stackchan_sd_show`, `stackchan_sd_play`,
  `stackchan_sd_stop`, `stackchan_sd_next`, `stackchan_sd_volume` (older
  firmware without these routes answers a plain 404, reported as "no SD
  card support yet"). All `/sd/*` routes are on the outbound relay
  allow-list.

## Sizes (build of 2026-11-21)

- App 4,722,191 bytes of the 8.5 MB slot (53%); the normal build is
  ~2.38 MB.
- Static RAM 146,500 bytes (44.7%) vs 108,048 for the normal build.
- PSRAM for ESP-SR is not measured yet. The boot log prints it
  (`[SR] Ready ... PSRAM used N KB`) and `/sr/status` reports
  `psram_used_kb`. Models are read from the model partition; expect on
  the order of 1–3 MB of the 8 MB PSRAM for AFE + WakeNet + MultiNet.

## Review (2026-11-21, two independent reviewers)

Fixed after review:
- Mic frames fed to ESP-SR were from the buffer still being recorded
  (off-by-one in the 3-buffer ring); now the complete buffer (call k-2).
- Voice from Claude (PCM/staged/TCP/UDP) and the camera were refused while
  music played (`M5.Speaker.isPlaying()` busy checks ran before the music
  hooks). They now stop the music first; from the PCM stream task this is
  a request that `loop()` executes (`musicYieldSpeaker`), so the decoder is
  never touched from two tasks.
- A command window interrupted by playback stayed in MultiNet command mode
  (its timeout counts audio, not time) and could later run a command
  without a wake word. The window is closed on our side
  (`sr_set_mode(SR_MODE_WAKEWORD)`) when the mic stops or after 8 s.
- Wake/recording LED indications are temporary glows that fade back to
  the /led colour instead of overwriting it.
- An interrupted recording (< 0.2 s) no longer replaces the last good one.
- A busy display lock during an SD read is no longer taken as end of file;
  ID3v2 tags (cover art) are skipped with one seek; the resync search keeps
  bytes across block boundaries and yields to `loop()` instead of giving up.
- `sdNextName` caches the next free number per folder.
- `/sd/play` accepts `.MP3`; music does not start during a camera session.

Consciously left:
- GPIO35 is SD MISO and LCD D/C. Following M5Stack's CoreS3 SD example;
  if the screen shows garbage after the first SD access, that is the place
  to look (re-assert the D/C pin after `SD.begin`). Needs a device check.
- `sr_set_mode()` from `loop()` (failsafe) races mildly with the SR detect
  task; MultiNet state is not `clean()`ed between windows (HAL limitation).
- The ESP-SR detect task runs on core 1 (fixed in `esp32-hal-sr.c`) next to
  `loop()` and the face task: some face-animation jitter is expected.
- `pio run -d firmware/sr -t upload` rewrites the 3.3 MB model image every
  time (a few extra seconds).
- 44.1 kHz → 24 kHz MP3 resampling is linear (no low-pass filter).

## Known limitations

- Not tested on the device yet (built only).
- Deaf while anything plays (shared I2S), see above.
- "stop" can only be heard when nothing is playing; use a head tap.
- Recognition quality of the short "nod" phrase may be poor; "nod your
  head" is the safer phrasing.
- First boot of the SR build takes a few extra seconds (model load + G2P of
  46 phrases).
