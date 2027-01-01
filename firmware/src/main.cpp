#include <Arduino.h>

#include <M5Unified.h>
#include <M5StackChan.h>
#include <WiFi.h>
#include "http_server.h"
#include "types.h"
#include "config_loader.h"
#include "mic_service.h"
#include "wifi_manager.h"
#include "wifi_portal.h"
#include "playback_service.h"
#include "pcm_stream_service.h"
#include "face_service.h"
#include "servo_service.h"
#include "dance_service.h"
#include "touch_service.h"
#include "audio_gate.h"
#include "audio_volume.h"
#include "env_service.h"
#include "dht_service.h"
#include "idle_face.h"
#include "unit_service.h"
#include "grove_bus.h"
#include "motion_service.h"
#include "camera_service.h"
#include "env_overlay.h"
#include "env_history.h"
#include "status_service.h"
#include <esp_system.h>
#include "fw_version.h"
#include "led_service.h"
#include "outbound_service.h"
#include "booth_mode.h"
#include "music_player.h"
#include "ir_service.h"
#include "brightness_service.h"
#include "time_service.h"
#include "sound_fx.h"
#include "audio_test.h"
#include "reminder_service.h"
#include "ota_service.h"
#include "pet_service.h"

// IR beacon search (robots finding each other). Off by default since 12-dic:
// the person does not want the robots to search any more, and the always-on
// receiver (GPIO/timer interrupts + a priority-3 task on core 1) is a suspect
// for the speaker crackle. 1 brings back /ir/beacon and /ir/status data.
#ifndef STACKCHAN_IR_ENABLED
#define STACKCHAN_IR_ENABLED 0
#endif

#if STACKCHAN_SR_ENABLED
#include "sr_service.h"
#endif

void setup() {
    initOtaGuard();  // first: a new firmware that hangs in setup() goes back by itself
    Serial.begin(115200);
    delay(1000);

    M5StackChan.begin();
    M5.Display.setBrightness(DISPLAY_BRIGHTNESS);
    initBrightness();  // saved /brightness values (if any) override the default

    // ── BtnA チェック：開機時に押したまま → 強制配网模式 ──────────────────
    // M5.update() を一度呼んでボタン状態を読み取る
    M5.update();
    if (M5.BtnA.isPressed()) {
        Serial.println("[SETUP] BtnA held at boot -> forcing WiFi portal");
        // portal は内部で ESP.restart() するので戻らない
        runWifiPortal();
    }

    initAudioGate();
    initFace();
    if (!initBoothMode()) {
        Serial.println("[WARN] Booth setting unreadable; microphone stays blocked");
    }

    Serial.println("\n=== Stack-chan firmware ===");
    Serial.printf("[BOOT] Reset reason: %d (%s)\n", (int)esp_reset_reason(), resetReasonName());

    auto spk_cfg = M5.Speaker.config();
    M5.Speaker.config(spk_cfg);
    initAudioVolume();
    M5.Speaker.setVolume(getAudioVolume());

    // The microphone is not started here (25-dic): it shares I2S1 with the
    // speaker, and a boot chime right after stopping it crackled. The chime at
    // the end of setup() is the first use of the port; then loop() starts the
    // microphone (serviceMicrophoneResume) once the speaker has ended.

    if (!initServo()) {
        Serial.println("[WARN] Servo init failed - head movement disabled");
    }

#if STACKCHAN_IR_ENABLED
    if (!initIrService()) {
        Serial.println("[WARN] IR unavailable - robots cannot find each other by infrared");
    }
#else
    Serial.println("[IR] off (STACKCHAN_IR_ENABLED=0): no IR task, no receiver interrupts");
#endif

    if (!initTouchService()) {
        Serial.println("[WARN] Touch sensor unavailable");
    }
    // Grove ports A (red, G2/G1), B (black, G9/G8), C (blue, G17/G18): look for I2C units on each
    // (ENV III, Unit Gesture, Unit RFID2, also behind a Unit Hub). Ports with
    // no I2C unit stay free for an AM2302 (single-wire), found on first use.
    logGroveDiag();  // ports B/C: pin levels, drive test, I2C scan
    const bool envFound = initEnvService();
    initUnitService();
    releaseUnusedGroveBus();
#if STACKCHAN_AM2302_ENABLED
    // Always look for an AM2302 on the free Grove ports (it can sit next to an
    // ENV III); search once now so the boot log shows where it is.
    initDhtService();
    dhtSearchAtBoot();
    (void)envFound;
#else
    if (!envFound) {
        Serial.println("[WARN] Env sensor init failed - no temperature/humidity/pressure");
    }
#endif
    initMotionService();
    // Firmware banner (boot splash phase: the face is not drawing yet), then
    // the Wi-Fi toast, then the face 1 s later.
#if STACKCHAN_SR_ENABLED
    showBootBanner("Firmware", "Voz (Hi ESP)", FW_VERSION, 2000);
#else
    showBootBanner("Hola, soy", getRobotName(), FW_VERSION, 2000);
#endif

    // ── WiFi 接続シーケンス ────────────────────────────────────────────────
    // connectWiFi() が false を返したら全部失敗 → 配网 portal に入る
    if (!connectWiFi()) {
        Serial.println("[SETUP] WiFi failed -> starting captive portal");
        // portal は内部で ESP.restart() するので戻らない
        runWifiPortal();
    }
    endBootSplash(1000);  // no-op if the Wi-Fi toast already did it
    initTimeService();    // NTP: quiet hours (23-8) for the boot chime and LEDs
#if STACKCHAN_SR_ENABLED
    // Modem sleep powers the PHY up and down, and each power-up allocates
    // internal RAM (phy_track_pll_init); ESP-SR leaves little of it.
    WiFi.setSleep(false);
    // Offline voice commands ("Hi ESP" + English commands); fed by the mic.
    // Started after Wi-Fi so ESP-SR cannot starve its internal RAM buffers.
    initSrService();
#endif

    initPlayback();
    initPcmStreamService();
    initHttpServer();
    initOutboundService();

    // Ready (17-dic): a short rainbow on the LEDs and a hello chime, the
    // chime only outside quiet hours (23-8; played if the clock is unknown).
    const bool timeOk = waitForTime(1500);
    updateAudioVolume();  // work hours: before the chime
    if (!isQuietHours()) {
        ledBootRainbow(1500);
        petHello();
    }
    Serial.printf("[BOOT] Ready (clock %s, quiet hours %s)\n", timeOk ? "set" : "unknown",
                  isQuietHours() ? "yes" : "no");
#if STACKCHAN_SR_ENABLED
    Serial.printf("[MEM] After setup: internal DMA free %u B, largest block %u B; internal free %u B\n",
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
#endif
}

void loop() {
    updateAudioVolume();
    updateCameraService();
    // The GC0308 owns the internal I2C pins during a burst session. The BSP
    // update polls the top touch sensor on that bus, so leave it paused until
    // the host ends the session or the firmware watchdog expires it.
    if (!isCameraSessionActive()) {
        M5StackChan.update();
    }
    updateTouchService();
    handleHttpServer();
    serviceOta();
    serviceOutboundCommands();
    serviceWiFi();
    updateServoGesture();
    updateDance();
    updateIdleFace();
    updateUnitService();
    updateMotionService();
    updateLedEffect();
    updateBacklight();     // sleep, night mode and auto-dim (brightness_service)
    updatePet();           // churus, clothes, level and "I missed you" (pet_service)
    updateReminders();     // reminders, pomodoro and their alarm (reminder_service)
    updateEnvOverlay();
    updateEnvHistory();    // 24 h chart: today's samples kept in a file (env_history)
    updateDhtService();
    updateStatusCache();
    updatePowerFaces();    // owl faces: cable in, battery low, battery full (status_service)

    updatePlayback();
    updateMicrophone();

    updateAudioTest();     // speaker crackle experiment (audio_test), before the line below
    serviceMicrophoneResume();
#if STACKCHAN_SR_ENABLED
    updateSrService();
#endif
    updateMusic();

    delay(isLedMorseOn() ? 25 : 50);  // Morse: even dots and dashes
}
