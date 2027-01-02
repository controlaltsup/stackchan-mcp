#include "pet_service.h"
#include "crash_service.h"
#include "status_service.h"
#include <esp_system.h>
#include <esp_idf_version.h>
#include "camera_service.h"
#include <M5Unified.h>
#include <M5StackChan.h>
#include <WiFi.h>
#include "wifi_manager.h"
#include <math.h>
#include <string.h>
#include "camera_service.h"
#include "dht_service.h"
#include "env_history.h"
#include "env_service.h"
#include "face_service.h"
#include "grove_bus.h"
#include "idle_face.h"
#include "led_service.h"
#include "mic_service.h"
#include "pcm_stream_service.h"
#include "playback_service.h"
#include "servo_service.h"
#include "dance_service.h"
#include "unit_service.h"
#include "fw_version.h"
#include "music_player.h"
#include "audio_volume.h"
#include "time_service.h"
#include "brightness_service.h"
#include "reminder_service.h"
#if STACKCHAN_SR_ENABLED
#include "sr_service.h"
#endif

// Web radio (18-dic): the PC plays it and posts its state here every ~4 s
// (POST /radio/state); /status shows it with buttons that queue orders for
// the PC (POST /radio/cmd, see http_server.cpp). Loop task only.
static char s_radioState[2048] = "";
static uint32_t s_radioStateMs = 0;

bool subtitlesEnabled();  // http_server.cpp
bool morseOnScreen();     // http_server.cpp
bool phoneNoticesEnabled();
const char* phoneSpeakName();  // http_server.cpp
void setRadioState(const char* json) {  // declared in http_server.cpp
    strlcpy(s_radioState, json ? json : "", sizeof(s_radioState));
    s_radioStateMs = millis();
    // "on": true → the owl puts its headphones on while the radio sounds.
    const char* on = strstr(s_radioState, "\"on\"");
    if (on) on = strchr(on + 4, ':');
    if (on) for (++on; *on == ' '; ++on) {}
    setFaceRadioOn(on && *on == 't');
}

// What the microphones heard (26-dic): the PC transcribes it and posts the last
// ones here, at least every 30 s (POST /heard). Loop task only; in PSRAM.
static constexpr size_t HEARD_MAX = 4096;
static char* s_heard = nullptr;
static uint32_t s_heardMs = 0;

void setHeardState(const char* json) {  // declared in http_server.cpp
    if (!s_heard) s_heard = static_cast<char*>(ps_malloc(HEARD_MAX));
    if (!s_heard || !json || strlen(json) >= HEARD_MAX) return;
    strcpy(s_heard, json);
    s_heardMs = millis();
}

static constexpr uint32_t CACHE_PERIOD_MS = 1000;
static uint32_t s_lastUpdateMs = 0;
static uint32_t s_lastRequestMs = 0;  // only refresh while someone watches

static ServoStatus s_servo;
static bool s_powerValid = false;
static int s_batMv = 0, s_batLevel = -1, s_vbusMv = 0;
static int s_charging = -1;  // -1 unknown, 0 no, 1 yes
static bool s_imuValid = false;
static float s_ax = 0, s_ay = 0, s_az = 0, s_gx = 0, s_gy = 0, s_gz = 0;

void updateStatusCache() {
    const uint32_t now = millis();
    if (s_lastUpdateMs && now - s_lastUpdateMs < CACHE_PERIOD_MS) return;
    // Servo UART and power reads only while /status.json is being polled.
    if (s_lastUpdateMs && (s_lastRequestMs == 0 || now - s_lastRequestMs > 5000)) return;
    s_lastUpdateMs = now;
    s_servo = getServoStatus();  // servo bus (UART), not I2C
    if (isCameraSessionActive()) return;  // the camera owns the internal I2C pins
    s_batMv = M5.Power.getBatteryVoltage();
    s_batLevel = M5.Power.getBatteryLevel();
    s_vbusMv = M5.Power.getVBUSVoltage();
    const auto ch = M5.Power.isCharging();
    s_charging = ch == m5::Power_Class::is_charging ? 1 : (ch == m5::Power_Class::is_discharging ? 0 : -1);
    s_powerValid = true;
    // motion_service calls M5.Imu.update(); these only copy the last sample.
    s_imuValid = M5.Imu.isEnabled() && M5.Imu.getAccel(&s_ax, &s_ay, &s_az);
    if (s_imuValid) M5.Imu.getGyro(&s_gx, &s_gy, &s_gz);
}

// The animals notice the cable and the battery, once each time, as in Owly-Bot.
// Every 5 s, never during sound or a camera session (the power chip shares
// the internal I2C bus).
void updatePowerFaces() {
    static uint32_t lastMs = 0;
    static bool known = false, wasIn = false, tellFull = true, tellLow = true, tellVeryLow = true;
    const uint32_t now = millis();
    if (now - lastMs < 5000) return;
    lastMs = now;
    // The PC repeats the radio state every few seconds; without news, it is off.
    if (s_radioStateMs && now - s_radioStateMs > 15000) setFaceRadioOn(false);
    if (getFaceStyle() == FACE_STYLE_OFFICIAL || isSleepMode()) return;
    if (isCameraSessionActive() || isPlaybackActive() || isPcmStreamActive() || isMusicPlaying()) return;
    const int level = M5.Power.getBatteryLevel();
    const bool in = M5.Power.getVBUSVoltage() > 4000;
    if (level < 0 || level > 100) return;
    if (!known) {  // the first reading after a start is not news
        known = true;
        wasIn = in;
        tellFull = level < 100;
    }
    if (level < 90 || !in) tellFull = true;
    if (level > 30 || in) tellLow = tellVeryLow = true;
    if (in && !wasIn) {
        showFaceMoment(WHALE_CHARGING, 3500);
    } else if (in && level >= 100 && tellFull) {
        tellFull = false;
        showFaceMoment(WHALE_FULL, 4000);
    } else if (!in && level <= 10 && tellVeryLow) {
        tellVeryLow = tellLow = false;
        showFaceMoment(WHALE_LOW, 5000);
    } else if (!in && level <= 20 && tellLow) {
        tellLow = false;
        showFaceMoment(WHALE_LOW, 5000);
    }
    wasIn = in;
}

static void setNum(JsonObject o, const char* key, float v, int decimals = 1) {
    if (isnan(v)) {
        o[key] = nullptr;
        return;
    }
    const float k = decimals == 0 ? 1.0f : (decimals == 1 ? 10.0f : 100.0f);
    o[key] = roundf(v * k) / k;
}

static void hexColor(char* out, const uint8_t c[3]) {
    snprintf(out, 8, "#%02X%02X%02X", c[0], c[1], c[2]);
}

const char* resetReasonName() {
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON: return "power-on";
        case ESP_RST_EXT: return "external pin";
        case ESP_RST_SW: return "software restart";
        case ESP_RST_PANIC: return "panic";
        case ESP_RST_INT_WDT: return "interrupt watchdog";
        case ESP_RST_TASK_WDT: return "task watchdog";
        case ESP_RST_WDT: return "other watchdog";
        case ESP_RST_DEEPSLEEP: return "deep sleep";
        case ESP_RST_BROWNOUT: return "brownout";
        case ESP_RST_SDIO: return "sdio";
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 1, 0)
        case ESP_RST_USB: return "usb";
        case ESP_RST_JTAG: return "jtag";
        case ESP_RST_EFUSE: return "efuse";
        case ESP_RST_PWR_GLITCH: return "power glitch";
        case ESP_RST_CPU_LOCKUP: return "cpu lockup";
#endif
        default: return "unknown";
    }
}

void buildStatusJson(JsonDocument& doc) {
    const uint32_t now = millis();
    s_lastRequestMs = now;
    JsonObject fw = doc["firmware"].to<JsonObject>();
    fw["version"] = FW_VERSION;
    fw["built"] = __DATE__ " " __TIME__;
#if STACKCHAN_SR_ENABLED
    fw["variant"] = "voz (ESP-SR, arduino-esp32 3.x)";
#elif ESP_ARDUINO_VERSION_MAJOR >= 3
    fw["variant"] = "normal (arduino-esp32 3.x)";
#else
    fw["variant"] = "normal (arduino-esp32 2.0.x)";
#endif
    fw["robot"] = getRobotName();
    fw["uptime_s"] = now / 1000;
    fw["reset_reason"] = resetReasonName();
    addLastCrash(fw);
    fw["heap_free"] = ESP.getFreeHeap();
    fw["psram_free"] = ESP.getFreePsram();

    JsonObject wifi = doc["wifi"].to<JsonObject>();
    wifi["connected"] = WiFi.isConnected();
    wifi["ssid"] = WiFi.SSID();
    wifi["rssi"] = WiFi.RSSI();
    wifi["ip"] = WiFi.localIP().toString();
    wifi["bssid"] = WiFi.BSSIDstr();       // which mesh node it is joined to
    wifi["channel"] = WiFi.channel();
    const WifiLinkStats link = getWifiLinkStats();
    wifi["drops"] = link.drops;
    wifi["roams"] = link.roams;
    wifi["connected_s"] = WiFi.isConnected() ? (millis() - link.connectedSinceMs) / 1000 : 0;
    if (link.lastDropReason != 0) {
        wifi["last_drop_reason"] = link.lastDropReason;
        wifi["last_drop_age_s"] = (millis() - link.lastDropMs) / 1000;
    }

    JsonObject face = doc["face"].to<JsonObject>();
    face["name"] = getCurrentFaceName();
    face["style"] = getFaceStyleName();
    const char* face_name = getCurrentFaceName();
    face["state"] = isSleepMode() ? "sleep mode" :
                    (isDeepSleep() ? "deep sleep" : (strcmp(face_name, "sleepy") == 0 ? "sleepy" : "awake"));
    face["local_hour"] = localHour();   // -1 until NTP answers
    face["quiet_hours"] = isQuietHours();
    face["s_since_activity"] = msSinceActivity() / 1000;
    face["overlay"] = isFaceOverlayActive();

    JsonObject servo = doc["servo"].to<JsonObject>();
    servo["ready"] = s_servo.ready;
    if (s_servo.ready) {
        servo["yaw_deg"] = s_servo.yaw.position / 10.0f;
        servo["pitch_deg"] = s_servo.pitch.position / 10.0f;
        servo["yaw_moving"] = s_servo.yaw.moving == 1;
        servo["pitch_moving"] = s_servo.pitch.moving == 1;
    }
    servo["target_yaw_deg"] = s_servo.lastYawRaw / 10.0f;
    servo["target_pitch_deg"] = s_servo.lastPitchRaw / 10.0f;
    servo["gesture"] = s_servo.gestureName;
    if (s_servo.lastCommandMs) servo["last_command_age_s"] = (now - s_servo.lastCommandMs) / 1000;
    servo["yaw_limits"] = "-128..128";
    servo["pitch_limits"] = "10..80";

    JsonObject imu = doc["imu"].to<JsonObject>();
    imu["valid"] = s_imuValid;
    if (s_imuValid) {
        setNum(imu, "ax", s_ax, 2);
        setNum(imu, "ay", s_ay, 2);
        setNum(imu, "az", s_az, 2);
        setNum(imu, "gx", s_gx, 1);
        setNum(imu, "gy", s_gy, 1);
        setNum(imu, "gz", s_gz, 1);
    }

    JsonObject power = doc["power"].to<JsonObject>();
    power["valid"] = s_powerValid;
    if (s_powerValid) {
        power["battery_mv"] = s_batMv;
        power["battery_pct"] = s_batLevel;
        power["vbus_mv"] = s_vbusMv;
        power["charging"] = s_charging < 0 ? "unknown" : (s_charging ? "yes" : "no");
    }

    JsonObject led = doc["led"].to<JsonObject>();
    uint8_t rgb[3], fx[3];
    bool uniform = true, fxActive = false;
    getLedState(rgb, uniform, fxActive, fx);
    char hex[8];
    hexColor(hex, rgb);
    led["color"] = hex;
    led["uniform"] = uniform;
    led["on"] = isLedOutputOn();         // false: dark (idle or sleep), colour kept
    led["battery_low"] = isBatteryLow();
    if (*getLedAnimationName()) led["anim"] = getLedAnimationName();
    {
        uint8_t own[3];
        if (getLedOwnColour(own)) {
            char ohex[8];
            hexColor(ohex, own);
            led["own"] = ohex;
        }
    }
    if (fxActive) {
        hexColor(hex, fx);
        led["effect"] = hex;
    }

    // Tanda 2 (17-dic): night mode, standby, brightness, reminders, pomodoro.
    if (s_radioStateMs) {
        JsonDocument radio;
        if (deserializeJson(radio, s_radioState) == DeserializationError::Ok && radio.is<JsonObject>()) {
            radio["age_s"] = (now - s_radioStateMs) / 1000;
            doc["radio"] = radio;
        }
    }

    if (s_heard && s_heard[0]) {
        doc["heard"] = serialized(static_cast<const char*>(s_heard));  // already checked JSON
        doc["heard_age_s"] = (now - s_heardMs) / 1000;
    }

    JsonObject solo = doc["solo_dance"].to<JsonObject>();  // run by the robot, without the PC
    solo["active"] = isDancing();
    solo["name"] = getDanceName();
    solo["left_s"] = getDanceSecondsLeft();

    JsonObject modes = doc["modes"].to<JsonObject>();
    modes["night"] = isNightMode();
    modes["standby_level"] = getStandbyLevelName();
    modes["standby_pace"] = getStandbyPaceName();
    modes["display_saved"] = getDisplayBrightness();
    modes["display_applied"] = getAppliedBacklight();
    modes["led_pct"] = getLedBrightnessPct();
    modes["auto_dim"] = isAutoDimEnabled();
    modes["subtitles"] = subtitlesEnabled();
    modes["morse"] = morseOnScreen();
    modes["phone"] = phoneNoticesEnabled();
    modes["phone_speak"] = phoneSpeakName();
    modes["text_size"] = getTextSizePct();
    modes["text_font"] = getTextFontName();
    modes["clock"] = isFaceClockOn();
    modes["beat_lights"] = isBeatLightsEnabled();
    modes["beat_bpm"] = (int)(roomBeatBpm() + 0.5f);
    modes["claude"] = isClaudeWorking();
    petToJson(doc["pet"].to<JsonObject>());
    modes["sleep"] = isSleepMode();
    modes["light_sensor"] = isLightSensorReady();
    modes["ambient"] = getAmbientLight();
    modes["alarm_ringing"] = isAlarmRinging();
    remindersToJson(modes["reminders"].to<JsonObject>());
    pomodoroToJson(modes["pomodoro"].to<JsonObject>());

    JsonObject audio = doc["audio"].to<JsonObject>();
    audio["mic"] = getMicStateName();
    audio["playing"] = isPlaybackActive();
#if STACKCHAN_SR_ENABLED
    {
        JsonDocument sr;
        getSrStatus(sr);
        sr.remove("commands");
        doc["voice"] = sr;
    }
#endif
    {
        const MusicStatus m = getMusicStatus();
        audio["music"] = m.playing ? m.path : String("off");
        audio["music_volume"] = m.volume;  // the single volume, 13-255
        audio["volume_pct"] = getAudioVolumePct();  // for the /status slider
    }

    JsonObject sensors = doc["sensors"].to<JsonObject>();
    JsonObject env = sensors["env3"].to<JsonObject>();
    env["present"] = isEnvAvailable();
    env["port"] = envPortName();
    env["model"] = envModelName();
    float t, h, p;
    uint32_t age;
    if (envLastReading(t, h, p, age)) {
        setNum(env, "temperature", t);
        setNum(env, "humidity", h);
        setNum(env, "pressure", p);
        env["age_s"] = age / 1000;
    }
    env["gas_state"] = envGasState();
    float gas;
    if (envGasResistance(gas, age)) {
        setNum(env, "gas_ohm", gas);
        env["gas_age_s"] = age / 1000;
    }
    sensors["env_history"] = envHistoryRecent();  // /status keeps its cards if the sensor fails
    JsonObject am = sensors["am2302"].to<JsonObject>();
    am["search_enabled"] = isDhtAvailable();
    am["found"] = dhtPin() >= 0;
    am["pin"] = dhtPin();
    am["port"] = grovePortName(grovePortForSignalPin(dhtPin()));
    if (dhtLastReading(t, h, age)) {
        setNum(am, "temperature", t);
        setNum(am, "humidity", h);
        am["age_s"] = age / 1000;
    }

    // Last gesture / card from the unit event inbox.
    static UnitEvent events[16];
    const size_t n = getUnitEvents(0, events, 16);
    const UnitEvent* lastGesture = nullptr;
    const UnitEvent* lastCard = nullptr;
    for (size_t i = 0; i < n; ++i) {
        if (strcmp(events[i].type, "gesture") == 0) lastGesture = &events[i];
        if (strcmp(events[i].type, "card") == 0) lastCard = &events[i];
    }
    JsonObject g = sensors["gesture"].to<JsonObject>();
    g["present"] = isGestureUnitPresent();
    g["port"] = gestureUnitPortName();
    if (lastGesture) {
        g["last"] = lastGesture->value;
        g["age_s"] = (now - lastGesture->ms) / 1000;
    }
    JsonObject card = sensors["cards"].to<JsonObject>();
    card["nfc_present"] = isNfcReaderPresent();
    card["rfid2_present"] = isRfidUnitPresent();
    card["rfid2_port"] = rfidUnitPortName();
    if (lastCard) {
        card["last_uid"] = lastCard->value;
        if (lastCard->text[0]) card["last_text"] = lastCard->text;
        card["age_s"] = (now - lastCard->ms) / 1000;
    }
    // Every gesture / card still in the inbox, newest first (max 6, internal RAM): the screen no
    // longer shows them, the status page does ("Avisos").
    JsonArray evs = sensors["events"].to<JsonArray>();
    for (size_t i = n, k = 0; i-- > 0 && k < 6; ++k) {
        JsonObject e = evs.add<JsonObject>();
        e["seq"] = events[i].seq;
        e["type"] = events[i].type;
        e["value"] = events[i].value;
        if (events[i].text[0]) e["text"] = events[i].text;
        e["age_s"] = (now - events[i].ms) / 1000;
    }

    groveDiagCached(doc["grove"].to<JsonObject>());

    size_t photoLen = 0;
    uint32_t photoAgeMs = 0, photoSeq = 0;
    JsonObject photo = doc["photo"].to<JsonObject>();
    photo["available"] = lastPhoto(&photoLen, &photoAgeMs, &photoSeq) != nullptr;
    if (photoLen) {
        photo["bytes"] = (uint32_t)photoLen;
        photo["age_s"] = photoAgeMs / 1000;
        photo["seq"] = photoSeq;
    }
}

const char STATUS_PAGE_HTML[] PROGMEM = R"HTML(<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Stack-chan</title>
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
#rs,#abrb,#amsgb,#aremb,#rplay,#radd,#aph,#vidb{background:var(--acc);color:#fff;border-color:transparent}#rs:hover,#abrb:hover,#amsgb:hover,#aremb:hover,#rplay:hover,#radd:hover,#aph:hover,#vidb:hover{background:var(--acc2)}
button[data-p="/led"]{color:#fff;border-color:transparent;text-shadow:0 1px 1px rgba(0,0,0,.3)}
code{font-size:12px;font-family:var(--mono)}small{color:var(--mute)}
select,input{font:inherit;font-size:13px;padding:5px 8px;border:1px solid var(--line);border-radius:8px;background:var(--card2);color:var(--fg)}input:focus,select:focus{outline:2px solid var(--acc);outline-offset:-1px}
#acc,#bai,#fil,#ois{margin:16px 20px 14px}#acc>h2,#bai>h2,#fil>h2,#ois>h2{font-size:12px}
#ohl{margin-top:8px}.oh{display:grid;grid-template-columns:150px minmax(0,1fr) minmax(0,260px);gap:2px 14px;padding:6px 0;border-top:1px solid var(--line)}.oh>*{overflow-wrap:anywhere}.oh small{font-variant-numeric:tabular-nums}
.fl{max-height:300px;overflow:auto}.fr{display:flex;gap:6px;align-items:center;padding:5px 0;border-top:1px solid var(--line);font-size:13px}.fr{flex-wrap:wrap}.fb{display:flex;gap:6px;margin-left:auto}#fil .ag{grid-template-columns:repeat(auto-fill,minmax(min(480px,100%),1fr))}.fr span{flex:1 1 130px;min-width:0;overflow-wrap:anywhere}.fr small{white-space:nowrap}.fr button{padding:3px 9px}
#fpr{width:200px;accent-color:var(--acc)}#fres{color:var(--mute);font-size:12px;margin-top:10px}
#fdl{background:var(--card);color:var(--fg);border:1px solid var(--line);border-radius:var(--r);padding:14px;max-width:min(94vw,900px)}#fdl::backdrop{background:rgba(0,0,0,.6)}#fdl img{display:block;max-width:100%;max-height:70vh;margin:0 auto 10px;border-radius:6px}#fdl p{margin:0 0 8px;overflow-wrap:anywhere}
.ag{display:grid;gap:12px;grid-template-columns:repeat(auto-fill,minmax(330px,1fr))}
.ac{background:var(--card2);border:1px solid var(--line);border-radius:10px;padding:10px 12px}
.ac h3{display:flex;align-items:baseline;gap:8px;font-size:13px;margin:0 0 6px;color:var(--fg);font-weight:700}.ac h3 small{font-weight:400;font-size:12px}
.ab{display:flex;flex-wrap:wrap;gap:6px;align-items:center;padding:6px 0;border-top:1px solid var(--line)}.ac h3+.ab{border-top:0}
.ab b{flex:0 0 92px;color:var(--mute);font-weight:600;font-size:11px;text-transform:uppercase;letter-spacing:.05em}.ab b:empty{visibility:hidden}
.tg{position:relative;display:inline-block;width:40px;height:22px;flex:0 0 auto}.tg input{opacity:0;width:0;height:0}.tg span{position:absolute;inset:0;background:var(--line);border-radius:22px;cursor:pointer;transition:.2s}.tg span:before{content:"";position:absolute;width:16px;height:16px;left:3px;top:3px;background:#fff;border-radius:50%;transition:.2s;box-shadow:0 1px 2px rgba(0,0,0,.25)}.tg input:checked+span{background:var(--acc)}.tg input:checked+span:before{transform:translateX(18px)}.tg input:disabled+span{opacity:.4;cursor:default}
.vg{margin-bottom:10px}.vg .sl{width:220px;flex:0 1 220px}.sl{accent-color:var(--acc);width:120px;flex:0 1 120px;min-width:80px}.slv{min-width:44px;font-variant-numeric:tabular-nums}
#ares,#bres{font-family:var(--mono)}#bres{color:var(--mute);font-size:12px;margin-top:10px}
section.new{animation:hl 1.8s ease-out}@keyframes hl{from{box-shadow:0 0 0 3px var(--acc)}to{box-shadow:var(--sh)}}
/* Button layout (26-dic): full rows without holes, a label column, and labels on
   top when the card is narrow (phone, or three cards side by side). */
.ac{container-type:inline-size;min-width:0}
#acc>.ag,#bai>.ag,#fil>.ag{grid-template-columns:minmax(0,1fr)}.ac.full{grid-column:1/-1}
@media(min-width:760px){#acc>.ag,#bai>.ag,#fil>.ag{grid-template-columns:repeat(2,minmax(0,1fr))}#bai .ac:first-child{grid-row:span 2}}
@media(min-width:1100px){#acc>.ag{grid-template-columns:repeat(3,minmax(0,1fr))}}
.ab{position:relative;padding-left:104px;min-height:44px}.ab b{position:absolute;left:0;top:6px;width:98px;line-height:32px}
.ab:has(>b:empty){border-top:0;padding-top:0}.ab:has(>#rmsg:empty){display:none}.ab>small:empty{display:none}.ab:not(:has(>b)){padding-left:0}
.bg{display:flex;flex-wrap:wrap;gap:6px;flex:1 1 100%;min-width:0}.bg>button{flex:1 1 22%;padding-left:4px;padding-right:4px}.bg.c3>button{flex-basis:30%}.bg+small{flex:1 1 100%}
.pad{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:6px;flex:1 1 100%}.pad>button{padding-left:4px;padding-right:4px}.pad>:first-child,.pad>:last-child{grid-column:2}.pad>:nth-child(2){grid-column:1}
.ac .ab>select,.ac .ab>button,.ac .ab>input:not([type=number]){flex:1 1 auto;min-width:0}.ac .ab>input[type=range]{flex:1 1 70px;width:70px!important;min-width:0}.ab>input[type=file]{max-width:100%}
#fin,#amsg,#arem{flex:1 1 120px!important;min-width:0;width:120px}#rrm{flex:0 0 auto!important}
#fsty .on,#pwe .on,#hrg .on{outline:2px solid var(--fg);outline-offset:1px;font-weight:700}#fsty .on:before,#pwe .on:before,#hrg .on:before{content:"✓ "}
.ac h3 button{margin-left:auto;flex:0 0 auto;padding:3px 10px;font-weight:400}
@container (max-width:460px){.ab:not(:has(>.tg)){padding-left:0}.ab:not(:has(>.tg)) b{position:static;flex:1 1 100%;width:auto;line-height:1.4}.ab b:empty{display:none}}
@container (max-width:340px){.ab:has(>.tg){padding-left:0}.ab:has(>.tg) b{position:static;flex:1 1 100%;width:auto;line-height:1.4}}
@container (min-width:700px){.two{display:grid;grid-template-columns:1fr 1fr;column-gap:24px}.two .ab{border-top:0}.two .ab:has(>b:empty){padding-top:6px}}
h2+.ab{border-top:0;padding-top:0}h2+.ab b{top:0}.vg .sl{flex:1 1 160px}
.fr{flex-wrap:wrap;justify-content:flex-end}.fr span{flex:1 1 150px}
@media(pointer:coarse){button,select,.ab input:not([type=range],[type=checkbox]),.fr button{min-height:40px}}
@media(max-width:599px){header{position:static;padding:10px 12px}#acc,#bai,#fil,#ois{margin:10px 10px;padding:12px 10px}.oh{grid-template-columns:minmax(0,1fr)}main{padding:0 10px 20px;grid-template-columns:minmax(0,1fr)}.ac{padding:10px}select,input{font-size:16px}.fr span{flex-basis:100%}header .hd{flex-wrap:wrap;min-width:0}.vg>small{flex:1 1 100%}#gvol{flex:1 1 90px}}
@container (max-width:285px){.bg:not(.c3)>button{flex-basis:45%}}@container (max-width:330px){[data-theme=retro] .bg:not(.c3)>button{flex-basis:45%}}
.two>.row{grid-column:1/-1}@container (min-width:700px){.bg.w>button{flex:1 1 11%}}
@container (min-width:700px) and (max-width:900px){.two>.g:not(.row)>.bg>button{flex-basis:45%}.two>.ab{align-items:flex-start}}
.bg.t>button{flex-basis:45%}
input[type=range],progress{accent-color:var(--acc)}
progress{appearance:none;-webkit-appearance:none;height:10px;border:1px solid var(--line);border-radius:6px;background:var(--btn);overflow:hidden}progress::-webkit-progress-bar{background:var(--btn)}progress::-webkit-progress-value{background:var(--acc)}progress::-moz-progress-bar{background:var(--acc)}
input[type=file]::file-selector-button{font:inherit;color:var(--btnfg);background:var(--btn);border:1px solid var(--line);border-radius:6px;padding:3px 9px;margin-right:8px;cursor:pointer}
@container (max-width:460px){.bg>button{font-size:12.5px;padding-left:2px;padding-right:2px}}
/* Data cards: the 24 h graph takes two columns and the photo what is left of the last row. */
#ph{max-width:640px}
@media(min-width:600px){main{grid-template-columns:repeat(2,minmax(0,1fr));grid-auto-flow:dense}main .wide{grid-column:span 2}.gr{display:grid;grid-template-columns:1fr 1fr;column-gap:20px}}
@media(min-width:900px){main{grid-template-columns:repeat(3,minmax(0,1fr))}main:has(.wide)>:last-child{grid-column:span 2}}
@media(min-width:1200px){main{grid-template-columns:repeat(4,minmax(0,1fr))}main:has(.wide)>:last-child{grid-column:span 3}}
/* Retro: 80s green phosphor terminal */
[data-theme=retro]{--bg:#020a02;--card:#041204;--card2:#031003;--fg:#39ff6a;--mute:#1fae45;--line:#145c25;--ok:#7dff9b;--bad:#ff5f3a;--acc:#39ff6a;--acc2:#a8ffbd;--btn:#041204;--btnfg:#39ff6a;--r:0;--sh:none;--font:"Courier New",ui-monospace,Consolas,monospace;--mono:var(--font)}
[data-theme=retro] body{text-shadow:0 0 4px rgba(57,255,106,.55);text-transform:uppercase;letter-spacing:.03em}
[data-theme=retro] body:after{content:"";pointer-events:none;position:fixed;inset:0;z-index:9;background:repeating-linear-gradient(0deg,rgba(0,0,0,.28) 0 1px,transparent 1px 3px)}
[data-theme=retro] *{border-radius:0!important}
[data-theme=retro] h1:before{content:">";width:auto;height:auto;background:none;color:var(--fg)}[data-theme=retro] h1:after{content:"_";animation:bl 1s steps(1) infinite}@keyframes bl{50%{opacity:0}}
[data-theme=retro] section,[data-theme=retro] .ac,[data-theme=retro] header{border:1px solid var(--fg);box-shadow:0 0 6px rgba(57,255,106,.25) inset}
[data-theme=retro] h2:before{content:"[ "}[data-theme=retro] h2:after{content:" ]"}
[data-theme=retro] button,[data-theme=retro] #rs,[data-theme=retro] #abrb,[data-theme=retro] #amsgb,[data-theme=retro] #aremb,[data-theme=retro] #rplay,[data-theme=retro] #radd,[data-theme=retro] #aph,[data-theme=retro] #vidb{background:var(--card)!important;color:var(--fg)!important;border:1px solid var(--fg)!important;text-shadow:inherit}
[data-theme=retro] button:hover{background:var(--fg)!important;color:var(--bg)!important}
[data-theme=retro] .tg span{border:1px solid var(--fg);background:var(--bg)}[data-theme=retro] .tg span:before{background:var(--fg);box-shadow:none;top:2px}[data-theme=retro] .tg input:checked+span{background:var(--line)}[data-theme=retro] .sl{accent-color:var(--fg)}
[data-theme=retro] img{filter:grayscale(1) sepia(1) hue-rotate(60deg) saturate(3) brightness(.9)}
</style></head><body>
<header><h1>Stack-chan<span id="who"></span></h1><span id="st">cargando…</span><span class="hd"><a href="/ayuda">Guía</a><select id="thm" title="Estilo"><option value="">Estilo normal</option><option value="retro">Estilo retro 80s</option></select><button id="rs" title="Volver a revisar los puertos Grove">Revisar Grove</button></span></header>
<section id="acc"><h2>Acciones</h2>
<div class="ab vg"><b>🔊 Volumen</b><input id="gvol" class="sl" type="range" min="5" max="100" step="1" value="78" title="Volumen de todo: voz, radio, música SD y sonidos"><span id="gvolv" class="slv">—</span><small>voz, radio, música SD y sonidos</small></div>
<div class="ag">
<div class="ac full"><h3>Cara y reposo</h3>
<div class="two">
<div class="ab g"><b>Estilo</b><div class="bg c3" id="fsty"><button data-p="/face" data-b='{"style":"official"}'>Oficiales</button><button data-p="/face" data-b='{"style":"owl"}'>🦉 Búho</button><button data-p="/face" data-b='{"style":"cat"}'>🐱 Gato</button><button data-p="/face" data-b='{"style":"otter"}'>🦦 Nutria</button><button data-p="/face" data-b='{"style":"squirrel"}'>🐿️ Ardilla</button></div></div>
<div class="ab g"><b>Reposo</b><div class="bg"><button data-p="/standby" data-b='{"level":"off"}'>Quieto</button><button data-p="/standby" data-b='{"level":"calm"}'>Tranquilo</button><button data-p="/standby" data-b='{"level":"normal"}'>Normal</button><button data-p="/standby" data-b='{"level":"lively"}'>Animado</button></div></div>
<div class="ab g row" id="fow" style="display:none"><b id="fowt">Cara de búho</b><div class="bg w"><button data-p="/face" data-b='{"face":"calm"}'>Despierto</button><button data-p="/face" data-b='{"face":"happy"}'>Feliz</button><button data-p="/face" data-b='{"face":"shy"}'>Enamorado</button><button data-p="/face" data-b='{"face":"smug"}'>De reojo</button><button data-p="/face" data-b='{"face":"pouty"}'>Enfado</button><button data-p="/face" data-b='{"face":"sad"}'>Triste</button><button data-p="/face" data-b='{"face":"sleepy"}'>Dormido</button><button data-p="/face" data-b='{"face":"dizzy"}'>Mareado</button><button data-p="/face" data-b='{"face":"thinking"}'>Concentrado</button><button data-p="/face" data-b='{"face":"curious"}'>Curioso</button><button data-p="/face" data-b='{"face":"looking"}'>Mirando</button><button data-p="/face" data-b='{"face":"surprised"}'>Sorpresa</button><button data-p="/face" data-b='{"face":"wink_left"}'>Guiño izq.</button><button data-p="/face" data-b='{"face":"wink_right"}'>Guiño der.</button><button data-p="/face" data-b='{"face":"blink"}'>Parpadeo</button><button data-p="/face" data-b='{"face":"yawn"}'>Bostezo</button><button data-p="/face" data-b='{"face":"playful"}'>Juguetón</button><button data-p="/face" data-b='{"face":"groove"}'>Con música</button><button data-p="/face" data-b='{"face":"grumpy"}'>Gruñón</button><button data-p="/face" data-b='{"face":"hot"}'>Calor</button><button data-p="/face" data-b='{"face":"charging"}'>Cargando</button><button data-p="/face" data-b='{"face":"low"}'>Batería baja</button><button data-p="/face" data-b='{"face":"full"}'>Batería llena</button></div></div>
<div class="ab g row" id="fof"><b>Cara</b><div class="bg w"><button data-p="/face" data-b='{"face":"happy"}'>Feliz</button><button data-p="/face" data-b='{"face":"calm"}'>Tranquila</button><button data-p="/face" data-b='{"face":"shy"}'>Tímida</button><button data-p="/face" data-b='{"face":"smug"}'>Pícara</button><button data-p="/face" data-b='{"face":"pouty"}'>Enfado</button><button data-p="/face" data-b='{"face":"sad"}'>Triste</button><button data-p="/face" data-b='{"face":"sleepy"}'>Sueño</button><button data-p="/face" data-b='{"face":"dizzy"}'>Mareo</button></div></div>
<div class="ab row"><b>Estado</b><label class="tg"><input type="checkbox" id="tsl" checked><span></span></label><small id="tsll">despierto</small></div>
</div></div>
<div class="ac"><h3>Mascota <small id="pli">—</small></h3>
<div class="ab"><b>Tripa</b><progress id="pfu" max="100" value="0" style="flex:1 1 80px;min-width:0"></progress><button data-p="/pet" data-b='{"churu":true}'>Dar un churu</button></div>
<div class="ab"><b>Nivel</b><progress id="ppr" max="100" value="0" style="flex:1 1 80px;min-width:0"></progress><small id="ppt"></small></div>
<div class="ab"><b>Sonidos</b><label class="tg"><input type="checkbox" id="tps"><span></span></label><small>Con cara de búho, gato, nutria o ardilla</small></div>
<div class="ab g"><b>Ropa</b><div class="bg c3" id="pwe"><button data-p="/pet" data-b='{"wear":"nada"}'>Nada</button><button data-p="/pet" data-b='{"wear":"gorro"}'>Gorro</button><button data-p="/pet" data-b='{"wear":"bufanda"}'>Bufanda</button><button data-p="/pet" data-b='{"wear":"pajarita"}'>Pajarita</button><button data-p="/pet" data-b='{"wear":"fiesta"}'>De fiesta</button><button data-p="/pet" data-b='{"wear":"corona"}'>Corona</button></div><small>Sube de nivel con caricias. La pajarita llega con el nivel 2, el gorro de fiesta con el 3 y la corona con el 5.</small></div>
</div>
<div class="ac"><h3>Luces</h3>
<div class="ab g"><b>Color</b><div class="bg"><button data-p="/led" data-b='{"r":255,"g":0,"b":0}' style="background:#c0392b">Rojo</button><button data-p="/led" data-b='{"r":0,"g":200,"b":0}' style="background:#1f8a4c">Verde</button><button data-p="/led" data-b='{"r":0,"g":80,"b":255}' style="background:#2f6fdf">Azul</button><button data-p="/led" data-b='{"r":255,"g":120,"b":0}' style="background:#d97a00">Naranja</button><button data-p="/led" data-b='{"r":200,"g":0,"b":255}' style="background:#8e44ad">Morado</button><button data-p="/led" data-b='{"r":255,"g":255,"b":255}' style="background:#888">Blanco</button><button data-p="/led" data-b='{"rainbow":true}' style="background:linear-gradient(90deg,#e74c3c,#f39c12,#f1c40f,#2ecc71,#3498db,#9b59b6)">Arcoíris</button><button data-p="/led" data-b='{"r":0,"g":0,"b":0}' style="background:#333">Apagar</button></div></div>
<div class="ab g"><b>Efectos</b><div class="bg c3"><button data-p="/led" data-b='{"effect":"breathe"}' style="background:radial-gradient(circle,#7fb2ff,#1c3f8a)">Respirar</button><button data-p="/led" data-b='{"effect":"wave"}' style="background:linear-gradient(90deg,#111,#2f6fdf,#9fd0ff)">Ola</button><button data-p="/led" data-b='{"effect":"rainbow"}' style="background:conic-gradient(#e74c3c,#f1c40f,#2ecc71,#3498db,#9b59b6,#e74c3c)">Arcoíris girando</button><button data-p="/led" data-b='{"effect":"random"}' style="background:linear-gradient(135deg,#e84393,#f39c12,#00b894,#0984e3)">Aleatorio</button><button data-p="/led" data-b='{"effect":"none"}' style="background:#555">⏹ Parar efecto</button></div><small>Respirar y Ola usan el color puesto (con las luces apagadas, el de cada robot: David azul, Leti rosa).</small></div>
<div class="ab"><b>Con la música</b><label class="tg"><input type="checkbox" id="tbl"><span></span></label><small id="bli">Laten con la música de la habitación</small></div>
</div>
<div class="ac"><h3>Radio <small id="rst">—</small></h3>
<div class="ab"><b>Encendida</b><label class="tg"><input type="checkbox" id="tra"><span></span></label><button data-r="prev">⏮</button><button data-r="next">⏭</button></div>
<div class="ab"><b>Emisora</b><select id="rsel"><option value="">Elegir…</option></select><button id="rrm" style="display:none">🗑 Quitar</button></div>
<div class="ab"><b>A mano</b><input id="rname" maxlength="24" placeholder="Nombre" style="width:110px"><input id="rurl" maxlength="300" placeholder="Dirección (http…)" style="flex:1;min-width:160px"></div>
<div class="ab"><b></b><button id="rplay">▶ Probar</button><button id="radd">➕ Guardar</button></div>
<div class="ab"><b></b><small id="rmsg"></small></div>
</div>
<div class="ac"><h3>Pantalla</h3>
<div class="ab"><b>Brillo auto</b><label class="tg"><input type="checkbox" id="tab"><span></span></label><input id="abr" type="range" min="10" max="255" value="65" style="width:120px"><button id="abrb">Fijar brillo</button></div>
<div class="ab"><b>Letra</b><input id="txz" class="sl" type="range" min="70" max="150" step="5" value="100" title="Tamaño de todos los textos de la pantalla"><span id="txzv" class="slv">100 %</span><select id="txf" title="Estilo de letra de todos los textos de la pantalla"><option value="redonda">Redonda</option><option value="normal">Normal</option><option value="comic">Cómic</option><option value="elegante">Elegante</option><option value="retro">Retro</option></select></div>
<div class="ab"><b>Morse</b><label class="tg"><input type="checkbox" id="tmo"><span></span></label><small>Mostrar en pantalla los mensajes en morse</small></div>
<div class="ab"><b>Subtítulos</b><label class="tg"><input type="checkbox" id="tsu"><span></span></label><small>Lo que dice, debajo de la cara</small></div>
<div class="ab"><b>Mensaje</b><input id="amsg" maxlength="90" placeholder="Texto para la pantalla"><button id="amsgb">Mostrar 10 s</button></div>
<div class="ab"><b>Avisos</b><label class="tg"><input type="checkbox" id="tph"><span></span></label><button data-p="/phone" data-b="WhatsApp&#10;Prueba">Probar</button><small>Del móvil y de Claude, a cualquier hora</small></div>
<div class="ab"><b>Decir avisos</b><select id="pns" title="Qué dicen en voz alta cuando llega un aviso del móvil"><option value="no">No decir nada</option><option value="app">Solo avisar</option><option value="all">Leer el aviso</option></select><small>De 8 a 23, con el PC encendido</small></div>
<div class="ab"><b>Reloj</b><label class="tg"><input type="checkbox" id="tck"><span></span></label><small>La hora, debajo de la cara</small></div>
</div>
<div class="ac"><h3>Tiempo</h3>
<div class="ab"><b>Recordatorio</b><input id="arem" maxlength="60" placeholder="Qué recordar"><input id="aremm" type="number" min="1" max="1440" value="10" style="width:64px"> min<button id="aremb">Crear</button></div>
<div class="ab g"><b>Pomodoro</b><div class="bg c3"><button data-p="/pomodoro" data-b='{"work":25,"break":5,"cycles":4}'>25/5 ×4</button><button data-p="/pomodoro" data-b='{"work":50,"break":10,"cycles":2}'>50/10 ×2</button><button data-p="/pomodoro" data-b='{"stop":true}'>⏹ Parar</button></div></div>
<div class="ab"><b>Alarma</b><button data-p="/reminders/stop">⏹ Parar alarma</button></div>
</div>
<div class="ac"><h3>Música SD y cámara</h3>
<div class="ab g"><b>Música SD</b><div class="bg t"><button data-p="/sd/play" data-b='{"path":""}'>▶ Poner</button><button data-p="/sd/next">⏭ Siguiente</button><button data-p="/sd/stop">⏹ Parar</button><button data-p="/sd/show">Ver la SD</button></div></div>
<div class="ab"><b>Fotos SD</b><button data-p="/sd/slideshow" data-b='{"dir":"/fotos","seconds":5}'>▶ Carrusel</button><button data-p="/sd/slideshow" data-b='{"stop":true}'>⏹ Parar</button></div>
<div class="ab"><b>Cámara</b><button id="aph">Hacer foto</button></div>
</div>
<div class="ac full"><h3>Vídeo <small>corto y sin sonido</small></h3>
<div class="two">
<div class="ab"><b>Archivo</b><input id="vidf" type="file" accept="video/*" style="flex:1;min-width:160px"></div>
<div class="ab"><b>Trozo</b><small>desde</small><input id="vid0" type="number" min="0" step="0.5" value="0" style="width:70px"><small>s, durante</small><input id="vids" type="number" min="1" max="30" value="10" style="width:60px"><small>s</small></div>
<div class="ab"><b>Fluidez</b><select id="vidr"><option value="10">10 imágenes/s</option><option value="15" selected>15 imágenes/s</option><option value="20">20 imágenes/s</option></select><small>veces</small><input id="vidn" type="number" min="1" max="20" value="1" style="width:56px"></div>
<div class="ab"><b></b><button id="vidb">▶ Ver en el robot</button><button id="vidt" title="6 segundos de barras de color y un fractal, sin elegir archivo">🎬 Vídeo de prueba</button><button id="vidx">⏹ Parar</button></div>
<div class="ab row"><b></b><small id="vidm">Elige un vídeo de este ordenador o móvil.</small></div>
</div>
</div>
</div>
<div id="ares" style="color:var(--mute);font-size:12px;margin-top:10px"></div>
</section>
<section id="ois"><h2>Lo último que han oído</h2>
<div id="ost">Sin datos del PC</div>
<div id="ohl"></div>
</section>
<section id="bai"><h2>Bailes y movimientos</h2>
<div class="ag">
<div class="ac"><h3>Este robot <small id="sst">—</small><button data-p="/dance" data-b='{"name":"parar"}'>⏹ Parar</button></h3>
<div class="ab g"><b>Bailar solo</b><div class="bg c3"><button data-p="/dance" data-b='{"name":"mezcla"}'>Mezcla</button><button data-p="/dance" data-b='{"name":"ola"}'>Ola</button><button data-p="/dance" data-b='{"name":"remolino"}'>Remolino</button><button data-p="/dance" data-b='{"name":"paseo"}'>Paseo</button><button data-p="/dance" data-b='{"name":"saludo"}'>Saludo</button></div></div>
<div class="ab"><b>Figura</b><select id="sfig"><option value="balanceo">Balanceo</option><option value="cabeceo">Cabeceo</option><option value="diagonal">Diagonal</option><option value="zigzag">Zigzag</option><option value="cuadro">Cuadrado</option><option value="reverencia">Reverencia</option><option value="miradita">Miradita</option><option value="circulo">Círculo</option><option value="ocho">Ocho</option><option value="serpiente">Serpiente</option><option value="espiral">Espiral</option></select><button id="sgo">▶ Hacer</button></div>
<div class="ab g"><b>Mirar</b><div class="pad"><button data-p="/move" data-b='{"x":0,"y":65,"glide":true}'>↑ Arriba</button><button data-p="/move" data-b='{"x":35,"y":30,"glide":true}'>← Su izquierda</button><button data-p="/home">Al frente</button><button data-p="/move" data-b='{"x":-35,"y":30,"glide":true}'>Su derecha →</button><button data-p="/move" data-b='{"x":0,"y":10,"glide":true}'>↓ Abajo</button></div></div>
<div class="ab g"><b>Gestos</b><div class="bg"><button data-p="/nod">Asentir</button><button data-p="/shake">Negar</button></div></div>
</div>
<div class="ac"><h3>Bailes de los dos <small id="bst">—</small><button data-d="parar">⏹ Parar</button></h3>
<div class="ab g"><b>Al azar</b><div class="bg"><button data-d="aleatorio">Mezcla</button><button data-d="gemelos">A la vez</button><button data-d="reflejo">En espejo</button><button data-d="contrarios">Al revés</button></div></div>
<div class="ab g"><b>Coreografías</b><div class="bg c3"><button data-d="vals">Vals</button><button data-d="disco">Disco</button><button data-d="canon">Canon</button><button data-d="duelo">Duelo</button><button data-d="marea">Marea</button></div></div>
</div>
<div class="ac"><h3>Movimientos de los dos</h3>
<div class="ab g"><b>Cabezas</b><div class="bg"><button data-d="mirarse">Mirarse</button><button data-d="frente">Al frente</button><button data-d="asentir">Asentir</button><button data-d="negar">Negar</button></div></div>
<div class="ab"><b>Figura</b><select id="bfig"><option value="balanceo">Balanceo</option><option value="cabeceo">Cabeceo</option><option value="diagonal">Diagonal</option><option value="zigzag">Zigzag</option><option value="cuadro">Cuadrado</option><option value="reverencia">Reverencia</option><option value="miradita">Miradita</option><option value="circulo">Círculo</option><option value="ocho">Ocho</option><option value="serpiente">Serpiente</option><option value="espiral">Espiral</option></select><select id="bmod"><option value="igual">a la vez</option><option value="espejo">en espejo</option><option value="inverso">al revés</option></select><button id="bgo">▶ Hacer</button></div>
</div>
</div>
<div id="bres"></div>
</section>
<section id="fil"><h2>Archivos de la tarjeta SD</h2>
<div class="ab vg"><b>Subir</b><input id="fin" type="file" multiple accept="image/*,.mp3,audio/mpeg"><progress id="fpr" max="1" value="0" hidden></progress><button id="fst" hidden>Cancelar</button></div>
<small>Las fotos van a /fotos y los mp3 a /music. Las fotos se guardan en JPG, de 1280 píxeles como mucho. Mientras el robot suena o graba, la subida espera.</small>
<div class="ag" style="margin-top:10px"><div class="ac"><h3>Fotos <small id="fp0"></small></h3><div class="fl" id="fl0"></div></div><div class="ac"><h3>Música <small id="fp1"></small></h3><div class="ab"><button id="fsp">⏹ Parar</button><small id="fnow"></small></div><div class="fl" id="fl1"></div></div></div>
<div id="fres"></div>
<dialog id="fdl"><p id="fdn"></p><img id="fdi" alt=""><div class="ab"><button id="fdr">Mostrar en el robot</button><button id="fdc">Cerrar</button><small id="fdm"></small></div></dialog>
</section>
<main id="m"></main>
<script>
const $=s=>document.querySelector(s);
{const th=document.querySelector('#thm');th.value=document.documentElement.dataset.theme||'';th.onchange=()=>{const v=th.value;if(v)document.documentElement.dataset.theme=v;else delete document.documentElement.dataset.theme;try{localStorage.setItem('scTheme',v)}catch(e){}};}
const esc=v=>String(v??'—').replace(/[&<>"]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c]));
const yn=v=>v?'<span class="ok">sí</span>':'<span class="bad">no</span>';
const si=v=>v?'sí':'no';
const ES={awake:'despierto',sleepy:'con sueño','sleep mode':'dormido','deep sleep':'muy dormido',off:'quieto',calm:'tranquilo',normal:'normal',lively:'animado',slow:'lento',fast:'rápido',nod:'asentir',shake:'negar',none:'ninguno',idle:'en espera',triggering:'empezando a grabar',recording:'grabando',sending:'enviando',yes:'sí',no:'no',unknown:'no se sabe','power-on':'encendido','external pin':'botón de reinicio','software restart':'reinicio normal (o actualización)',panic:'fallo del programa','interrupt watchdog':'se quedó colgado','task watchdog':'se quedó colgado','other watchdog':'se quedó colgado',brownout:'bajón de tensión'};
const es=v=>esc(Object.hasOwn(ES,v)?ES[v]:v);
const STY={owl:'búho',cat:'gato',otter:'nutria',squirrel:'ardilla'};
const faceEs=(n,owl)=>{const q=s=>[...document.querySelectorAll(s+' button')],b=[...q(owl?'#fow':'#fof'),...q('#fow')].find(b=>JSON.parse(b.dataset.b).face===n);return b?b.textContent.toLowerCase():esc(n);};
const dur=s=>s==null?'—':s<60?s+' s':s<3600?Math.floor(s/60)+' min '+s%60+' s':Math.floor(s/3600)+' h '+Math.floor(s%3600/60)+' min';
const sw=c=>c?`<span class="sw" style="background:${esc(c)}"></span>${esc(c)}`:'—';
function card(t,rows){return `<section><h2>${t}</h2><table>${rows.filter(Boolean).map(r=>`<tr><td>${r[0]}</td><td>${r[1]}</td></tr>`).join('')}</table></section>`}
const SER=[['t','Temperatura','°C','#e67e22'],['h','Humedad','%','#2f80ed'],['p','Presión','hPa','#8e44ad'],['g','Gases','kΩ','#16a085']];
const RNG={day:['Día',86400],week:['Semana',604800],month:['Mes',2592000],year:['Año',31536000]},MES=['ene','feb','mar','abr','may','jun','jul','ago','sep','oct','nov','dic'];
const dmy=t=>t.getDate()+' '+MES[t.getMonth()];
// Marks under the graph: [seconds ago, text, line here?].
function ticks(r){
 if(r==='day')return [[86400,'-24h'],[43200,'-12h',1],[0,'ahora']];
 const now=Date.now(),o=[],t=new Date(now-RNG[r][1]*1e3),ag=x=>(now-x)/1e3;t.setHours(0,0,0,0);
 if(r==='year')t.setDate(1);
 for(;t<=now;r==='year'?t.setMonth(t.getMonth()+1):t.setDate(t.getDate()+1)){
  if(r==='month'&&t.getDay()!==1)continue;
  const m=new Date(t);if(r==='week')m.setHours(12);if(r==='year')m.setDate(15);
  o.push([ag(t),'',1],[ag(m),r==='month'?dmy(t):r==='week'?['dom','lun','mar','mié','jue','vie','sáb'][t.getDay()]:MES[t.getMonth()][0].toUpperCase()]);}
 return o;
}
function spark(k,name,u,col){
 const H=hist,W=300,T=6,B=52,L=RNG[rng][1],day=rng==='day',X=a=>W*(1-a/L),pts=[],lows=H[k+'l']||H[k]||[],highs=(k==='t'?H.th:H[k+'h'])||H[k]||[];
 // A jump of more than 3 samples (robot off) breaks the line instead of joining it.
 (H[k]||[]).forEach((v,i)=>{if(i>0&&H.age[i-1]-H.age[i]>3*(H.interval||240))pts.push(null);pts.push(v==null||H.age[i]>L?null:{x:X(H.age[i]),v,l:lows[i],h:highs[i],a:H.age[i]});});
 const ok=pts.filter(Boolean);
 if(!ok.length)return '';
 const mn=ok.reduce((a,b)=>b.l<a.l?b:a),mx=ok.reduce((a,b)=>b.h>a.h?b:a),lo=mn.l,hi=mx.h,cur=day?ok[ok.length-1].v:ok.reduce((a,b)=>a+b.v,0)/ok.length;
 const when=q=>day?'':' ('+dmy(new Date(Date.now()-q.a*1e3))+')';
 const pad=Math.max((hi-lo)*.1,k==='p'?.5:.2),a=lo-pad,b=hi+pad,y=v=>(B-(v-a)/(b-a)*(B-T)).toFixed(1);
 let d='',band='',seg=[];
 // A point alone gets a line to itself, which the round ends draw as a dot.
 const end=()=>{if(seg.length){const P=f=>seg.map(q=>q.x.toFixed(1)+','+y(f(q)));d+='M'+P(q=>q.v).join('L')+(seg.length<2?'h.01':'');if(!day&&seg.length>1)band+='M'+P(q=>q.h).concat(P(q=>q.l).reverse()).join('L')+'Z';}seg=[];};
 pts.forEach(q=>q?seg.push(q):end());end();
 const tk=ticks(rng).map(([s,t,ln])=>{const x=X(s),e=day?(s?s===L?'start':'middle':'end'):'middle';
  return (ln&&x>0&&x<W?`<line x1="${x.toFixed(1)}" y1="${T}" x2="${x.toFixed(1)}" y2="${B}" style="stroke:var(--line);stroke-dasharray:2 3"/>`:'')+(t&&(day||x>12&&x<W-12)?`<text x="${Math.min(W-1,Math.max(1,x)).toFixed(1)}" y="66" text-anchor="${e}" style="fill:var(--mute);font-size:9px">${t}</text>`:'');}).join('');
 return `<div style="margin:6px 0 10px"><div><span style="color:${col}">●</span> ${name}: ${day?'':'<small>media</small> '}<b>${cur.toFixed(1)} ${u}</b> <small>mín ${lo.toFixed(1)}${when(mn)} · máx ${hi.toFixed(1)}${when(mx)}</small></div>`+
  `<svg viewBox="0 0 ${W} 68" style="width:100%;height:auto;display:block"><line x1="0" y1="${B}" x2="${W}" y2="${B}" style="stroke:var(--line)"/>${tk}`+
  (band?`<path d="${band}" fill="${col}" fill-opacity=".2"/>`:'')+
  `<path d="${d}" fill="none" stroke="${col}" stroke-width="1.8" stroke-linejoin="round" stroke-linecap="round"/></svg></div>`;
}
function histCard(){
 let b;
 if(!hist)b='<small>Cargando…</small>';
 else if(hist.t.length<(rng==='day'?2:1))b='<small>Recogiendo datos… (un punto cada 4 min)</small>';
 else{b='<div class="gr">'+SER.map(s=>spark(...s)).join('')+'</div>';
  if(rng!=='day'){const o=hist.age[0];b+='<small>La línea es la media '+{week:'de cada hora',month:'de cada 4 horas',year:'de cada día'}[rng]+'; la franja, del mínimo al máximo.'+(o<RNG[rng][1]*.95?' Hay datos desde el '+dmy(new Date(Date.now()-o*1e3))+'.':'')+'</small>';}}
 return `<section class="wide"><h2>Evolución</h2><div class="bg" id="hrg">${Object.entries(RNG).map(([k,v])=>`<button data-h="${k}" aria-pressed="${k===rng}"${k===rng?' class="on"':''}>${v[0]}</button>`).join('')}</div>${b}</section>`;
}
async function loadHist(){const q=rng;try{const r=await fetch('/env/history'+(q==='day'?'':'?range='+q),{cache:'no-store'});if(r.ok){const j=await r.json();if(q===rng){hist=j;if(lastD)render(lastD);}}}catch(e){}}
// The cards are drawn again every 2 s: not in the middle of a click, and keeping the focus.
let held=0;
$('#m').addEventListener('pointerdown',e=>{if(e.target.closest('#hrg'))held=Date.now();});
['pointerup','pointercancel'].forEach(n=>addEventListener(n,()=>setTimeout(()=>{held=0},50)));
$('#m').addEventListener('click',e=>{const b=e.target.closest('#hrg button');if(!b||b.dataset.h===rng)return;rng=b.dataset.h;held=0;hist=null;try{localStorage.setItem('scRng',rng)}catch(e){}if(lastD)render(lastD);loadHist();});
function render(d){
 lastD=d;
 if(held&&Date.now()-held<3000)return;
 const f=d.firmware,w=d.wifi,fa=d.face,s=d.servo,i=d.imu,p=d.power,l=d.led,a=d.audio,se=d.sensors,g=d.grove||{};
 const ago=x=>x==null?'—':'hace '+dur(x);
 $('#who').textContent=f.robot&&f.robot!=='Stack-chan'?' · '+f.robot:'';
 let h='';
 // 1. Habitación: sensor ambiental y su gráfica.
 {const e=se.env3,m=se.am2302,rows=[];
  if(e.present){rows.push(['Temperatura',e.temperature!=null?'<b>'+esc(e.temperature)+' °C</b>':'—'],['Humedad',e.humidity!=null?'<b>'+esc(e.humidity)+' %</b>':'—'],['Presión',e.pressure!=null?esc(e.pressure)+' hPa':'—'],e.model==='ENV Pro'?['Gases',e.gas_ohm!=null?esc((e.gas_ohm/1000).toFixed(1))+' kΩ'+(e.gas_age_s!=null?' <small>(hace '+dur(e.gas_age_s)+')</small>':''):'— <small>('+esc(e.gas_state)+')</small>']:null,['Sensor',esc(e.model)+' · puerto '+esc(e.port)],['Leído',ago(e.age_s)]);}
  if(m.found)rows.push(['AM2302',m.temperature!=null?esc(m.temperature)+' °C · '+esc(m.humidity)+' %':'—']);
  // A robot without a sensor shows neither card (2-ene). Once there are readings or saved
  // data they stay, even if the sensor stops answering for a while.
  if(rows.length||se.env_history)envSeen=true;
  if(envSeen){if(!rows.length)rows.push(['Sensor','no responde']);h+=card('Ambiente',rows)+histCard();}}
 // 2. Tarjetas NFC: lector y últimas lecturas (el sensor de gestos no se muestra, 24-dic).
 {const c=se.cards||{},ev=(se.events||[]).filter(x=>x.type!=='gesture');
  const rows=[['Lector',c.nfc_present?'NFC integrado':c.rfid2_present?'RFID2 en el puerto '+esc(c.rfid2_port):'<span class="bad">no encontrado</span>']];
  ev.slice(0,6).forEach(x=>rows.push(['💳 <small>hace '+dur(x.age_s)+'</small>',(x.text?'“'+esc(x.text)+'” ':'')+'<code>'+esc(x.value)+'</code>']));
  if(!ev.length)rows.push(c.last_uid?['Última tarjeta','<code>'+esc(c.last_uid)+'</code>'+(c.last_text?' “'+esc(c.last_text)+'”':'')+' ('+ago(c.age_s)+')']:['Lecturas','ninguna desde el arranque']);
  const top=ev.length?ev[0].seq:0;
  h+=`<section${top>lastSeq&&lastSeq>=0?' class="new"':''}><h2>Tarjetas NFC</h2><table>${rows.map(r=>`<tr><td>${r[0]}</td><td>${r[1]}</td></tr>`).join('')}</table></section>`;
  lastSeq=top;}
 // 3. Qué está haciendo el robot.
 {const mo=d.modes||{},rm=(mo.reminders&&mo.reminders.reminders)||[],po=mo.pomodoro||{};
  h+=card('Modos',[['Estado',mo.sleep?'dormido':'despierto'],['Modo noche',si(mo.night)],['Reposo',es(mo.standby_level)+' · ritmo '+es(mo.standby_pace)],['Subtítulos',mo.subtitles?'sí':'no'],['Letra',esc(mo.text_font)+' · '+esc(mo.text_size)+' %'],['Alarma',mo.alarm_ringing?'<b>sonando</b>':'no'],['Recordatorios',rm.length?rm.map(x=>'#'+esc(x.id)+' en '+dur(x.in_s)+': '+esc(x.text||'')).join('<br>'):'ninguno'],['Pomodoro',po.active?esc(po.phase==='work'?'trabajo':'descanso')+' '+esc(po.cycle)+'/'+esc(po.cycles)+' · quedan '+dur(po.left_s):'parado']]);}
 h+=card('Cara',[['Cara',faceEs(fa.name,!!STY[fa.style])],['Estilo',STY[fa.style]||'oficial'],['Estado',es(fa.state)],['Sin actividad desde hace',dur(fa.s_since_activity)],['Aviso en pantalla',si(fa.overlay)]]);
 h+=card('Cabeza (servos)',[['Listos',yn(s.ready)],['Giro (yaw)',s.ready?esc(s.yaw_deg)+'°'+(s.yaw_moving?' (moviéndose)':''):'—'],['Inclinación (pitch)',s.ready?esc(s.pitch_deg)+'°'+(s.pitch_moving?' (moviéndose)':''):'—'],['Último destino',esc(s.target_yaw_deg)+'° / '+esc(s.target_pitch_deg)+'°'],['Movimiento',es(s.gesture)],['Última orden',ago(s.last_command_age_s)],['Límites','giro '+esc(s.yaw_limits)+'°, inclinación '+esc(s.pitch_limits)+'°']]);
 {const mo=d.modes||{};
  h+=card('Luces, pantalla y sonido',[['Color',sw(l.color)+(l.uniform?'':' (por LED)')],['Resplandor',l.effect?sw(l.effect):'ninguno'],['Efecto',l.anim?({breathe:'respirar',wave:'ola',rainbow:'arcoíris girando',random:'aleatorio'}[l.anim]||esc(l.anim)):'ninguno'],['LEDs',esc(mo.led_pct)+' %'],['Pantalla',esc(mo.display_applied)+' / '+esc(mo.display_saved)+(mo.auto_dim?' (auto'+(mo.light_sensor?', luz '+esc(mo.ambient):', sin sensor')+')':'')],['Volumen',a.volume_pct!=null?esc(a.volume_pct)+' %':'—'],['Micrófono',es(a.mic)],['Sonando',si(a.playing)],a.music!==undefined?['Música SD',a.music==='off'?'parada':esc(a.music)]:null]);}
 if(d.voice){const v=d.voice;h+=card('Órdenes de voz',[['Activadas',yn(v.enabled)],['Palabra',esc(v.wake_word)],['Escuchando',yn(v.listening_for_command)],['Última llamada',v.last_wake_age_ms!=null?ago(Math.floor(v.last_wake_age_ms/1000)):'—'],['Última orden',v.last_command?esc(v.last_command)+' ('+ago(Math.floor(v.last_command_age_ms/1000))+')':'—'],['Llamadas / órdenes',esc(v.wake_count)+' / '+esc(v.command_count)]]);}
 // 4. Técnico: energía, red, firmware, sensores internos.
 h+=card('Batería',p.valid?[['Batería',esc(p.battery_mv)+' mV ('+esc(p.battery_pct)+' %)'],['Cargando',es(p.charging)],['USB (VBUS)',esc(p.vbus_mv)+' mV']]:[['Estado','aún sin leer']]);
 h+=card('Wi-Fi',[['Conectado',yn(w.connected)],['Red',esc(w.ssid)],['Señal',esc(w.rssi)+' dBm'],['IP',esc(w.ip)],['Punto Wi-Fi','<code>'+esc(w.bssid)+'</code> · canal '+esc(w.channel)],['Conectado desde hace',w.connected?dur(w.connected_s):'—'],['Cortes desde el arranque',esc(w.drops)+(w.last_drop_reason?' <small>(último hace '+dur(w.last_drop_age_s)+', motivo '+esc(w.last_drop_reason)+')</small>':'')],['Cambios por señal floja',esc(w.roams)]]);
 h+=card('Firmware',[['Robot',esc(f.robot)],['Versión',esc(f.variant)+' '+esc(f.version)],['Compilado',esc(f.built)],['Encendido desde hace',dur(f.uptime_s)],['Último reinicio',es(f.reset_reason)],['Memoria libre',(f.heap_free/1024).toFixed(0)+' KB'],['PSRAM libre',(f.psram_free/1048576).toFixed(2)+' MB']]);
 h+=card('Movimiento (IMU)',i.valid?[['Aceleración (g)',[i.ax,i.ay,i.az].map(esc).join(' / ')],['Giro (°/s)',[i.gx,i.gy,i.gz].map(esc).join(' / ')]]:[['Estado','no disponible']]);
 const gr=[['Salida 5 V',si(g.ext_5v_output)],['VBUS / batería',esc(g.vbus_mv)+' / '+esc(g.battery_mv)+' mV'],['Revisado',g.age_ms!=null?ago(Math.floor(g.age_ms/1000)):'—']];
 (g.ports||[]).forEach(o=>{const ack=a=>a&&a.length?a.map(x=>'0x'+x.toString(16).padStart(2,'0')).join(' '):'ninguno';
  gr.push([esc(o.port),o.skipped?esc(o.skipped):`amarillo G${o.yellow_sda_pin}=${o.idle_yellow} blanco G${o.white_scl_pin}=${o.idle_white}<br>I2C: ${ack(o.acks)}<br>al revés: ${ack(o.acks_swapped)}`]);});
 h+=card('Puertos Grove',gr);
 const ph=d.photo||{};
 h+=`<section><h2>Última foto</h2>${ph.available?`<img id="ph" alt="última foto" style="width:100%;border-radius:6px;display:block" src="/status/last-photo.jpg?seq=${esc(ph.seq)}"><div style="color:var(--mute);margin-top:6px">hace ${dur(ph.age_s)} · a las ${new Date(Date.now()-ph.age_s*1000).toLocaleTimeString()} · ${(ph.bytes/1024).toFixed(0)} KB</div>`:'Ninguna desde el arranque'}</section>`;
 const fo=document.activeElement&&document.activeElement.dataset.h;
 $('#m').innerHTML=h;
 if(fo){const b=$('#hrg [data-h='+fo+']');if(b)b.focus({preventScroll:true});}
}
let filB=false,busy=false,lastSeq=-1,hist=null,lastD=null,envSeen=false,rng='day';try{const v=localStorage.getItem('scRng');if(Object.hasOwn(RNG,v||''))rng=v;}catch(e){}
async function tick(){if(busy||filB)return;busy=true;try{const r=await fetch('/status.json',{cache:'no-store'});{const d=await r.json();render(d);try{radioInfo(d)}catch(e){}try{heardInfo(d)}catch(e){}try{danceInfo(d)}catch(e){}try{soloInfo(d)}catch(e){}try{fNow(d)}catch(e){}try{tgSync(d)}catch(e){}try{szSync(d)}catch(e){}try{faceSync(d)}catch(e){}try{petSync(d)}catch(e){}}$('#st').textContent='actualizado '+new Date().toLocaleTimeString();}catch(e){$('#st').textContent='sin conexión: '+e.message}busy=false}
$('#rs').onclick=async()=>{const b=$('#rs');b.disabled=true;try{const r=await fetch('/status/rescan-grove',{method:'POST'});if(!r.ok)$('#st').textContent='revisión rechazada ('+r.status+')';await tick();}finally{b.disabled=false}};
tick();setInterval(tick,2000);loadHist();setInterval(loadHist,60000);
// Action buttons (18-dic): POST to the robot's own endpoints.
async function act(p,b,btn){const o=$(btn&&btn.closest('#bai')?'#bres':'#ares');if(btn)btn.disabled=true;try{const r=await fetch(p,{method:'POST',headers:{'Content-Type':'application/json'},body:b||'{}'});let t='';try{const j=await r.json();t=j.success===false?('error: '+(j.error||r.status)):j.ack===false?'ahora no puede moverse':j.reason?({off:'los avisos están apagados',quiet:'de 23 a 8 no salen avisos',sleep:'está dormido',busy:'hay otra cosa en la pantalla',repeat:'repetido, espera 10 s',full:'está lleno, no le cabe otro'}[j.reason]||j.reason):'hecho';}catch(e){t=r.ok?'hecho':('error '+r.status);}o.textContent=(btn?btn.textContent+': ':'')+t+' · '+new Date().toLocaleTimeString();}catch(e){o.textContent='sin conexión: '+e.message}finally{if(btn)btn.disabled=false;setTimeout(tick,400);}}
document.querySelectorAll('#acc button[data-p],#bai button[data-p]').forEach(b=>b.onclick=()=>act(b.dataset.p,b.dataset.b,b));
$('#amsgb').onclick=()=>{const t=$('#amsg').value.trim();if(t)act('/message',JSON.stringify({title:'Mensaje',text:t,seconds:10}),$('#amsgb'));};
$('#aremb').onclick=()=>{const t=$('#arem').value.trim()||'Recordatorio';const m=parseInt($('#aremm').value,10)||10;act('/reminders',JSON.stringify({text:t,minutes:m}),$('#aremb'));};
document.querySelectorAll('#acc button[data-r]').forEach(b=>b.onclick=()=>act('/radio/cmd',JSON.stringify({action:b.dataset.r}),b));
$('#rsel').onchange=e=>{const v=e.target.value;if(v)act('/radio/cmd',JSON.stringify({action:'play',station:v}),null);rSelT=Date.now();};let rSelT=0;
let rCur='';$('#rrm').onclick=()=>{if(rCur)act('/radio/cmd',JSON.stringify({action:'remove',station:rCur}),$('#rrm'));else $('#ares').textContent='no suena ninguna emisora de la lista';};
function rIn(){const u=$('#rurl').value.trim(),n=$('#rname').value.trim();if(!/^https?:\/\/\S+$/.test(u)||u.length>300||/["\\<>]/.test(u)){$('#ares').textContent='escribe una dirección que empiece por http:// o https://';return null;}return{u,n};}
$('#rplay').onclick=()=>{const x=rIn();if(x)act('/radio/cmd',JSON.stringify(x.n?{action:'play',url:x.u,name:x.n}:{action:'play',url:x.u}),$('#rplay'));};
$('#radd').onclick=()=>{const x=rIn();if(!x)return;if(!x.n){$('#ares').textContent='ponle un nombre para la lista';return;}act('/radio/cmd',JSON.stringify({action:'add',url:x.u,name:x.n}),$('#radd'));};
// Switches: show the robot's state, unless clicked in the last 5 s.
let tgT=0;const slp=v=>{$('#tsll').textContent=v?'despierto':'dormido';},awk=d=>!(d.modes&&d.modes.sleep)&&!(d.face&&['sleepy','deep sleep'].includes(d.face.state));const tgs=[['#tsl',awk,v=>['/sleep',{sleep:!v}]],['#tab',d=>!!(d.modes&&d.modes.auto_dim),v=>['/brightness',{auto:v}]],['#tsu',d=>!!(d.modes&&d.modes.subtitles),v=>['/subtitles',{enabled:v}]],['#tmo',d=>!!(d.modes&&d.modes.morse),v=>['/extras',{morse:v}]],['#tph',d=>!!(d.modes&&d.modes.phone),v=>['/phone',{enabled:v}]],['#tck',d=>!!(d.modes&&d.modes.clock),v=>['/extras',{clock:v}]],['#tps',d=>!!(d.pet&&d.pet.sounds),v=>['/pet',{sounds:v}]],['#tbl',d=>!!(d.modes&&d.modes.beat_lights),v=>['/extras',{beat_lights:v}]],['#tra',d=>!!(d.radio&&d.radio.on),v=>['/radio/cmd',{action:v?'play':'stop'}]]];
tgs.forEach(([id,,mk])=>{$(id).onchange=e=>{tgT=Date.now();if(id=='#tsl')slp(e.target.checked);const [p,b]=mk(e.target.checked);act(p,JSON.stringify(b),null);};});
// Official faces or an animal (all with the same faces as the owl): the chosen style is marked and only its faces are shown (30-dic).
function faceSync(d){const s=(d.face&&d.face.style)||'official',o=s!=='official';$('#fowt').textContent='Cara de '+(STY[s]||'búho');$('#fow').style.display=o?'':'none';$('#fof').style.display=o?'none':'';for(const b of $('#fsty').children)b.className=JSON.parse(b.dataset.b).style===s?'on':'';}
function petSync(d){const p=d.pet;if(!p)return;$('#pli').textContent='nivel '+p.level;$('#pfu').value=p.full;$('#pfu').title=p.full+' %';$('#ppr').value=p.progress;$('#ppt').textContent=p.points+' / '+p.next;
 document.querySelectorAll('#pwe button').forEach(b=>{const w=JSON.parse(b.dataset.b).wear;b.className=w===p.wear?'on':'';b.disabled=!p.clothes.includes(w);});
 const m=d.modes||{};$('#bli').textContent=m.beat_bpm?'♪ '+m.beat_bpm+' por minuto':'Laten con la música de la habitación';}
function szSync(d){txS.sync(d.modes&&d.modes.text_size||null);if(d.modes&&d.modes.text_font&&Date.now()-pnT>5000)$('#txf').value=d.modes.text_font;if(d.modes&&d.modes.phone_speak&&Date.now()-pnT>5000)$('#pns').value=d.modes.phone_speak;gvS.sync(d.audio&&d.audio.volume_pct!=null?d.audio.volume_pct:null);}
// Sliders (19-dic): the label follows while dragging; the order goes on release.
// For 5 s after the last touch the robot's value doesn't move the slider.
function slider(id,lab,fmt,send){const el=$(id);const o={t:0};
 el.oninput=()=>{o.t=Date.now();$(lab).textContent=fmt(+el.value);};
 el.onchange=()=>{o.t=Date.now();$(lab).textContent=fmt(+el.value);send(+el.value);};
 o.sync=v=>{if(v==null||isNaN(v)||Date.now()-o.t<5000)return;el.value=v;$(lab).textContent=fmt(+el.value);};return o;}
let pnT=0;$('#txf').onchange=e=>{pnT=Date.now();act('/extras',JSON.stringify({font:e.target.value}),null);};
$('#pns').onchange=e=>{pnT=Date.now();act('/phone',JSON.stringify({speak:e.target.value}),null);};
const txS=slider('#txz','#txzv',v=>v+' %',v=>act('/extras',JSON.stringify({text_size:v}),null));
// One volume for voice, radio, SD music and sounds (24-dic).
const gvS=slider('#gvol','#gvolv',v=>v+' %',v=>act('/sd/volume',JSON.stringify({pct:v}),null));
function tgSync(d){$('#tra').disabled=!(d.radio&&d.radio.age_s<=15);if(Date.now()-tgT<5000)return;tgs.forEach(([id,get])=>{$(id).checked=get(d)&&!$(id).disabled;});slp(awk(d));}
let rsKeys='';
function radioInfo(d){const r=d.radio,el=$('#rst');if(!r||r.age_s>15){rCur='';$('#rrm').style.display='none';$('#rmsg').textContent='';}if(!r){el.textContent='sin datos del PC';return;}
 if(r.age_s>15){el.textContent='PC desconectado (abre Claude Desktop)';return;}
 rCur=r.on&&r.key?String(r.key):'';{const cu=Array.isArray(r.custom)?r.custom:[];$('#rrm').style.display=rCur&&cu.includes(rCur)?'':'none';$('#rmsg').textContent=r.message||'';}el.textContent=r.on?(r.station||r.key||'?'):'apagada';
 const st=Array.isArray(r.stations)?r.stations:[],k=JSON.stringify(st);
 if(k!==rsKeys){rsKeys=k;const s=$('#rsel');s.length=1;st.forEach(x=>{if(Array.isArray(x)&&x.length>=2){const o=document.createElement('option');o.value=x[0];o.textContent=x[1];s.appendChild(o);}});}
 {const s=$('#rsel');if(document.activeElement!==s&&Date.now()-rSelT>8000){const want=r.on&&r.key?String(r.key):'';s.value=[...s.options].some(o=>o.value===want)?want:'';}}}
// What the microphones heard (26-dic), understood or not. Sent by the PC.
let ohS='';
function heardInfo(d){const o=d.heard,live=!!o&&d.heard_age_s<=75;
 $('#ost').innerHTML=!o?'<small>Sin datos del PC. Las órdenes las entiende el PC, con Claude Desktop abierto.</small>':!live?'<span class="bad">PC desconectado</span> <small>no escuchan órdenes</small>':o.why_not==='noche'?'<b>No escuchan ahora</b> <small>es la hora de silencio</small>':o.why_not?'<b>No escuchan ahora</b> <small>están hablando, en una escena o usados por una herramienta</small>':(o.deaf||[]).length?'<b>'+(o.deaf.length>1?'No escucha ninguno':'Solo escucha uno')+'</b> <span class="bad">'+esc(o.deaf.join(' y '))+': micro apagado o sin respuesta</span>':'<span class="ok">Escuchando</span> <small>empieza por su nombre o por «chicos», o tócales la cabeza</small>';
 if(!o)return;const s=JSON.stringify(o.items);if(s===ohS)return;ohS=s;
 const R={ok:x=>'<span class="ok">✓ '+esc(x.result||'hecho')+'</span>',no:x=>'<span class="bad">✗ '+esc(x.result||'no entendida')+'</span>',wait:()=>'en ello…',noise:()=>'<small>nada que hacer</small>',other:()=>'<small>no era para ellos: sin nombre ni toque</small>'};
 $('#ohl').innerHTML=o.items.map(x=>`<div class="oh"><small>${esc(x.at)} · ${esc(x.robot)}${x.touch?' · toque':''}</small><span>${x.kind==='noise'?'<small>ruido o voz sin entender'+(x.count>1?' ('+esc(x.count)+' veces)':'')+'</small>':'«'+esc(x.text)+'»'}</span><span>${(R[x.kind]||R.other)(x)}</span></div>`).join('')||'<small>Todavía nada.</small>';}
// Dances (23-dic): orders for the PC, in the radio queue. While they dance, the
// buttons that move only this robot are off, so they don't pull the head away.
const dance=(o,b)=>act('/radio/cmd',JSON.stringify({action:'dance',station:o}),b);
document.querySelectorAll('#bai button[data-d]').forEach(b=>b.onclick=()=>dance(b.dataset.d,b));
$('#bgo').onclick=()=>dance($('#bfig').value+'-'+$('#bmod').value,$('#bgo'));
function danceInfo(d){const r=d.radio,live=!!(r&&r.age_s<=15),ok=live&&r.dance!=null,on=ok&&r.dance.startsWith('bailando');
 $('#bst').textContent=!live?'PC desconectado (abre Claude Desktop)':!ok?'reinicia Claude Desktop para usarlos':(r.dance||'parados');
 document.querySelectorAll('#bai button[data-d],#bgo').forEach(b=>{b.disabled=!ok;});
 document.querySelectorAll('#bai button[data-p],#sgo').forEach(b=>{b.disabled=on;});}
// Dances of this robot alone: the robot runs them, no PC needed.
$('#sgo').onclick=()=>act('/dance',JSON.stringify({name:$('#sfig').value}),$('#sgo'));
function soloInfo(d){const s=d.solo_dance;$('#sst').textContent=s&&s.active?'bailando: '+s.name+' ('+s.left_s+' s)':'no necesita el PC';}
$('#abrb').onclick=()=>act('/brightness',JSON.stringify({display:parseInt($('#abr').value,10),auto:false}),$('#abrb'));
$('#aph').onclick=async()=>{const b=$('#aph'),o=$('#ares');b.disabled=true;o.textContent='haciendo la foto…';try{const r=await fetch('/snapshot?preview=1',{cache:'no-store'});o.textContent=r.ok?'foto hecha (abajo, «Última foto»)':'la cámara no respondió ('+r.status+')';}catch(e){o.textContent='sin conexión: '+e.message}b.disabled=false;setTimeout(tick,400);};
// Video (26-dic): this browser turns the file into 320x240 JPEG pictures that
// fill the screen (cropped, not distorted) and sends them all to the robot.
let vidGo=0;
const vidErr={'busy':'el robot está hablando, escuchando, bailando o con música: espera y repite','a video is already playing':'ya hay un vídeo puesto','the video does not fit':'no cabe en el robot: prueba con menos segundos','screen busy':'la pantalla está ocupada'};
const vidWait=(el,ev,go)=>new Promise((ok,no)=>{const end=f=>x=>{clearTimeout(t);el.removeEventListener(ev,y);el.removeEventListener('error',n);f(x);},y=end(ok),n=end(()=>no(Error('este navegador no puede abrir ese vídeo (prueba con un mp4)'))),t=setTimeout(end(()=>no(Error('el vídeo no responde'))),15000);el.addEventListener(ev,y);el.addEventListener('error',n);go();});
const vidJpg=(c,q)=>new Promise((ok,no)=>c.toBlob(b=>b?ok(b):no(Error('no se puede convertir')),'image/jpeg',q));
const vidNum=(id,lo,hi)=>Math.min(hi,Math.max(lo,parseFloat($(id).value)||lo));
// open() gives {n,draw(g,i),close}: how many pictures, and how to paint each one.
async function vidRun(open){const m=$('#vidm'),bs=[$('#vidb'),$('#vidt')],me=++vidGo,fps=+$('#vidr').value,loops=Math.round(vidNum('#vidn',1,20));let src=null;
 bs.forEach(b=>b.disabled=true);
 try{m.textContent='preparando el vídeo…';
  const s=await(await fetch('/video/status',{cache:'no-store'})).json();if(s.playing)throw Error(vidErr['a video is already playing']);
  src=await open(fps);
  const n=src.n,c=document.createElement('canvas');c.width=320;c.height=240;const g=c.getContext('2d');
  let q=.75,parts=[],size=0;
  for(let i=0;i<n;i++){if(me!==vidGo)throw Error('cancelado');
   await src.draw(g,i);
   let p=await vidJpg(c,q);
   // Too heavy at this pace: the pictures left get a lower quality.
   while(q>.3&&size+p.size*(n-i)>s.max_bytes){q-=.1;p=await vidJpg(c,q);}
   parts.push(p);size+=p.size;if(i%5===0)m.textContent='convirtiendo: '+Math.round(i*100/n)+' %';}
  if(size>s.max_bytes)throw Error(vidErr['the video does not fit']);
  m.textContent='enviando al robot ('+(size/1e6).toFixed(1)+' MB)…';
  const r=await fetch('/video/play',{method:'POST',headers:{'Content-Type':'application/octet-stream','X-Stackchan-Video-Fps':String(fps),'X-Stackchan-Video-Loops':String(loops)},body:new Blob(parts)}),j=await r.json();
  if(!r.ok)throw Error(vidErr[j.error]||j.error||('error '+r.status));
  m.textContent='en pantalla ('+Math.round(j.duration_ms/1000)+' s). Un toque en la cabeza lo para.';
  setTimeout(async()=>{try{const l=(await(await fetch('/video/status',{cache:'no-store'})).json()).last;if(l&&me===vidGo)m.textContent=(l.end==='finished'?'terminado':'cortado')+': '+(l.fps_shown||0).toFixed(1)+' imágenes por segundo de '+l.fps_asked;}catch(e){}},j.duration_ms+1500);
 }catch(e){m.textContent=e.message;}finally{bs.forEach(b=>b.disabled=false);if(src&&src.close)src.close();}}
$('#vidb').onclick=()=>{const f=$('#vidf').files[0];if(!f){$('#vidm').textContent='primero elige un vídeo';return;}
 vidRun(async fps=>{const from=vidNum('#vid0',0,1e6),secs=vidNum('#vids',1,30),v=document.createElement('video'),url=URL.createObjectURL(f);
  const close=()=>{v.removeAttribute('src');v.load();URL.revokeObjectURL(url);};
  try{v.muted=true;v.playsInline=true;v.preload='auto';
   await vidWait(v,'loadeddata',()=>{v.src=url;});
   const len=Math.min(secs,(isFinite(v.duration)?v.duration:1e9)-from);if(!(len>0)||!v.videoWidth)throw Error('el vídeo no llega a ese segundo');
   const z=Math.max(320/v.videoWidth,240/v.videoHeight),w=v.videoWidth*z,h=v.videoHeight*z;
   return{n:Math.max(1,Math.floor(len*fps)),close,draw:async(g,i)=>{await vidWait(v,'seeked',()=>{v.currentTime=from+(i+.5)/fps;});g.drawImage(v,(320-w)/2,(240-h)/2,w,h);}};
  }catch(e){close();throw e;}});};
// Test video, painted here so that it takes no room in the robot: 4 s of
// colour bars with moving squares and a clock, then 2 s flying into a fractal.
$('#vidt').onclick=()=>vidRun(async fps=>{const o=document.createElement('canvas');o.width=160;o.height=120;const k=o.getContext('2d'),im=k.createImageData(160,120);
 return{n:6*fps,draw:async(g,i)=>{const t=i/fps;
  if(t<4){['#fff','#ff0','#0ff','#0f0','#f0f','#f00','#00f','#000'].forEach((x,b)=>{g.fillStyle=x;g.fillRect(b*40,0,40,170);});
   for(let x=0;x<320;x+=4){g.fillStyle='hsl('+(x*1.125+t*90)%360+',100%,50%)';g.fillRect(x,170,4,70);}
   g.fillStyle='#fff';g.fillRect(t*70,30+Math.abs(Math.sin(t*3))*90,36,36);g.fillStyle='#000';g.fillRect(284-t*70,40+Math.abs(Math.cos(t*2))*80,30,30);
   g.fillRect(96,186,128,40);g.fillStyle='#fff';g.font='bold 28px monospace';g.textAlign='center';g.fillText(t.toFixed(2)+' s',160,216);return;}
  const z=.016*Math.pow(.25,t-4);let a=0;
  for(let y=0;y<120;y++)for(let x=0;x<160;x++){const cx=-.7436+(x-80)*z,cy=.1318+(y-60)*z;let u=0,w=0,e=0;for(;e<120&&u*u+w*w<4;e++){const r=u*u-w*w+cx;w=2*u*w+cy;u=r;}
   const l=e<120?1:0;im.data[a++]=l*(128+127*Math.sin(e*.2));im.data[a++]=l*(128+127*Math.sin(e*.2+2));im.data[a++]=l*(128+127*Math.sin(e*.2+4));im.data[a++]=255;}
  k.putImageData(im,0,0);g.drawImage(o,0,0,320,240);}};});
$('#vidx').onclick=()=>{vidGo++;act('/video/stop','{}',$('#vidx'));$('#vidm').textContent='parado';};
// Files of the SD card (26-dic): see sd_files.h. They travel in small pieces, so
// the robot goes on with the rest; while it sounds or records, this page waits.
const FROOT=['/fotos','/music'],fdir=[...FROOT];let fStop=false;
const FERR={no_card:'no hay tarjeta SD',sd_busy:'la tarjeta está ocupada, prueba otra vez',write_failed:'no se pudo escribir: la tarjeta está llena o falla',bad_name:'nombre no válido',bad_type:'solo se pueden subir fotos y mp3',bad_size:'está vacío o pasa de 200 MB',other_upload:'ya hay otra subida en marcha; espera tres minutos y prueba otra vez',not_found:'ya no está en la tarjeta',forbidden:'ese archivo no se puede tocar',memory:'al robot le falta memoria, prueba otra vez',gone:'la subida se interrumpió, empieza otra vez',delete_failed:'no se pudo borrar',screen_busy:'ahora no puede: está bailando, usando la cámara o actualizándose',photo_big:'pesa más de 2 MB y no cabe en el robot; bájala y vuelve a subirla, que se guardará más pequeña',photo_later:'esa foto es pesada: espera a que el robot termine de sonar o escuchar',photo_bad:'el robot no puede leer esa foto'};
const FBUSY={sound:'el robot está sonando (voz, música o radio)',mic:'el robot está escuchando',camera:'el robot usa la cámara',dance:'el robot está bailando',update:'el robot se está actualizando'};
const fErr=j=>new Error(j.busy?FBUSY[j.busy]||j.busy:FERR[j.error]||j.error||'error');
const fSay=t=>{$('#fres').textContent=t;};
const fNap=ms=>new Promise(r=>setTimeout(r,ms));
const fKB=n=>n==null?'':n<1048576?Math.max(1,Math.round(n/1024))+' KB':(n/1048576).toFixed(1)+' MB';
const fJson=o=>({method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(o)});
async function fWait(why,id){
 for(let i=0;why&&i<90;i++){if(fStop)throw new Error('cancelado');fSay('Esperando: '+(FBUSY[why]||why)+'…');await fNap(2000);
  try{why=(await(await fetch('/sd/upload/status'+(id?'?id='+id:''),{cache:'no-store'})).json()).busy;}catch(e){}}
 if(why)throw new Error((FBUSY[why]||why)+'; páralo y prueba otra vez');}
// Every photo goes through a canvas: upright, small and in the JPEG kind the robot reads fast.
async function fPhoto(f){
 let u=null,im;
 try{try{im=await createImageBitmap(f,{imageOrientation:'from-image'});}catch(e){u=URL.createObjectURL(f);im=new Image();im.src=u;await im.decode();}
  const k=Math.min(1,1280/Math.max(im.width,im.height)),c=document.createElement('canvas');c.width=Math.max(1,Math.round(im.width*k));c.height=Math.max(1,Math.round(im.height*k));
  const x=c.getContext('2d');x.fillStyle='#fff';x.fillRect(0,0,c.width,c.height);x.drawImage(im,0,0,c.width,c.height);
  const b=await new Promise(r=>c.toBlob(r,'image/jpeg',.88));if(!b)throw 0;return b;
 }catch(e){throw new Error('este navegador no puede leer esa foto');}finally{if(u)URL.revokeObjectURL(u);}}
function fName(n,ext){let b=n.replace(/\.[^.]*$/,'').replace(/[\/\\:*?"<>|\x00-\x1f\x7f]/g,'_').replace(/^[. ]+/,'').normalize('NFC')||'archivo';
 while(new TextEncoder().encode(b).length>100)b=[...b].slice(0,-1).join('');return b+ext;}
async function fSend(blob,name){
 let j,id,off=0,bad=0;
 for(;;){j=await(await fetch('/sd/upload/begin',fJson({name,size:blob.size}))).json();if(j.success)break;if(!j.busy)throw fErr(j);await fWait(j.busy);}
 id=j.id;const piece=j.piece;
 try{for(;;){
  if(fStop)throw new Error('cancelado');
  fSay('Subiendo '+name+': '+Math.floor(off/blob.size*100)+' % de '+fKB(blob.size));$('#fpr').value=off/blob.size;
  try{j=await(await fetch('/sd/upload/data',{method:'POST',headers:{'Content-Type':'application/octet-stream','X-Stackchan-Sd-Id':id,'X-Stackchan-Sd-Offset':String(off)},body:blob.slice(off,off+piece)})).json();}
  catch(e){if(++bad>8)throw new Error('se perdió la conexión con el robot');await fNap(1500);continue;}
  if(j.done)return j.path;
  if(j.success){off=j.received;bad=0;}
  else if(j.busy)await fWait(j.busy,id);
  else if(j.error==='offset'&&++bad<9)off=j.received;
  else throw fErr(j);
 }}catch(e){await fetch('/sd/upload/cancel',fJson({id})).catch(()=>{});throw e;}}
async function fGet(path){
 const parts=[];let off=0,total=1,bad=0;
 while(off<total){if(fStop)throw new Error('cancelado');
  let r,b;try{r=await fetch('/sd/file?path='+encodeURIComponent(path)+'&offset='+off,{cache:'no-store'});b=await r.blob();}catch(e){if(++bad>8)throw new Error('se perdió la conexión con el robot');await fNap(1500);continue;}
  if(!r.ok){const j=JSON.parse(await b.text());if(j.busy){await fWait(j.busy);continue;}if(j.error==='sd_busy'&&++bad<9){await fNap(1000);continue;}throw fErr(j);}
  total=+r.headers.get('X-Stackchan-Sd-Size');if(!b.size&&off<total)throw new Error('la tarjeta no responde');parts.push(b);off+=b.size;bad=0;
  $('#fpr').value=total?off/total:1;fSay('Bajando '+path.split('/').pop()+': '+(total?Math.floor(off/total*100):100)+' % de '+fKB(total));}
 return new Blob(parts,{type:/\.jpe?g$/i.test(path)?'image/jpeg':/\.mp3$/i.test(path)?'audio/mpeg':'application/octet-stream'});}
// One job at a time; the page's own polling stops meanwhile.
async function fJob(run){if(filB)return;filB=true;fStop=false;$('#fpr').value=0;$('#fpr').hidden=$('#fst').hidden=false;$('#fin').disabled=true;document.querySelectorAll('#fil .fl button').forEach(b=>b.disabled=true);
 try{await run();}catch(e){fSay('No se ha podido: '+e.message);}
 finally{$('#fpr').hidden=$('#fst').hidden=true;$('#fin').disabled=false;$('#fin').value='';document.querySelectorAll('#fil .fl button').forEach(b=>b.disabled=false);filB=false;tick();}}
$('#fst').onclick=()=>{fStop=true;};
$('#fin').onchange=()=>{const fs=[...$('#fin').files];if(fs.length)fJob(async()=>{const ok=[],ko=[];
 for(const f of fs){if(fStop)break;
  try{const mp3=/\.mp3$/i.test(f.name);if(!mp3&&!/^image\//.test(f.type)&&!/\.(jpe?g|png|webp|gif|bmp|heic)$/i.test(f.name))throw new Error(FERR.bad_type);
   if(!mp3)fSay('Preparando '+f.name+'…');
   ok.push(await fSend(mp3?f:await fPhoto(f),fName(f.name,mp3?'.mp3':'.jpg')));}catch(e){ko.push(f.name+': '+e.message);}}
 for(const i of [0,1])if(ok.some(p=>p.startsWith(FROOT[i]))){fdir[i]=FROOT[i];await fList(i);}
 fSay((ok.length?'Subido: '+ok.join(', ')+'. ':'')+(ko.length?'Sin subir: '+ko.join('; ')+'.':'')||'cancelado');});};
const fJpg=n=>/\.jpe?g$/i.test(n),fMp3=n=>/\.mp3$/i.test(n);
// Orders for the robot: a photo on its screen, a song or a whole folder.
async function fShow(path){const n=path.split('/').pop();fSay('Enviando '+n+'…');let t;
 try{const j=await(await fetch('/sd/photo',fJson({path}))).json();if(!j.success)throw fErr(j);t='En la pantalla del robot: '+n+'. Se quita en 30 s o tocándole la cabeza.';}catch(e){t='No se ha podido: '+e.message;}
 fSay(t);$('#fdm').textContent=t;}
async function fPlay(path){const n=path.replace(/\/$/,'').split('/').pop();
 try{const r=await fetch('/sd/play',fJson({path})),j=await r.json();if(!j.success)throw new Error(r.status===409?'no hay mp3 ahí, o el robot está hablando o escuchando':r.status===404?FERR.not_found:r.status===503?FERR.no_card:j.error);fSay('Sonando en el robot: '+n);}catch(e){fSay('No se ha podido: '+e.message);}
 tick();}
$('#fsp').onclick=async()=>{try{await fetch('/sd/stop',fJson({}));fSay('Música parada');}catch(e){fSay('No se ha podido: '+e.message);}tick();};
function fNow(d){const m=d.audio&&d.audio.music;$('#fnow').textContent=m&&m!=='off'?'suena '+m.split('/').pop():'';}
let fUrl=null;
const fView=path=>fJob(async()=>{const b=await fGet(path);if(fUrl)URL.revokeObjectURL(fUrl);fUrl=URL.createObjectURL(b);
 $('#fdi').src=fUrl;$('#fdn').textContent=path.split('/').pop()+' · '+fKB(b.size);$('#fdm').textContent='';$('#fdr').onclick=()=>fShow(path);fSay('');$('#fdl').showModal();});
$('#fdc').onclick=()=>$('#fdl').close();
$('#fdl').onclick=e=>{if(e.target===$('#fdl'))$('#fdl').close();};
$('#fdl').onclose=()=>{$('#fdi').removeAttribute('src');if(fUrl)URL.revokeObjectURL(fUrl);fUrl=null;};
function fBtn(t,fn){const b=document.createElement('button');b.textContent=t;b.onclick=fn;b.disabled=filB;return b;}
function fRow(i,o,dir=fdir[i]){const r=document.createElement('div'),n=document.createElement('span'),path=dir+'/'+o.name,base=o.name.split('/').pop();r.className='fr';n.textContent=(o.dir?'📁 ':'')+o.name;r.append(n);
 if(o.dir){const g=document.createElement('div');g.className='fb';g.append(fBtn('Abrir',()=>{fdir[i]=path;fList(i);}));if(i===1)g.append(fBtn('▶ Poner',()=>fPlay(path+'/')));r.append(g);return r;}
 const s=document.createElement('small');s.textContent=fKB(o.size);
 const get=fBtn('Bajar',()=>fJob(async()=>{const b=await fGet(path),a=document.createElement('a'),u=URL.createObjectURL(b);a.href=u;a.download=base;document.body.append(a);a.click();a.remove();setTimeout(()=>URL.revokeObjectURL(u),60000);fSay('Bajado: '+o.name);}));
 const del=fBtn('Borrar',()=>{const no=fBtn('No',()=>r.replaceWith(fRow(i,o,dir)));r.replaceChildren(n,document.createTextNode('¿Borrar?'),fBtn('Sí, borrar',()=>fJob(async()=>{
   try{const j=await(await fetch('/sd/delete',fJson({path}))).json();if(!j.success)throw fErr(j);}catch(e){r.replaceWith(fRow(i,o,dir));throw e;}
   await fList(i);fSay('Borrado: '+o.name);})),no);no.focus();});
 const g=document.createElement('div');g.className='fb';if(i===0&&fJpg(o.name))g.append(fBtn('Ver',()=>fView(path)),fBtn('En el robot',()=>fShow(path)));if(i===1&&fMp3(o.name))g.append(fBtn('▶ Poner',()=>fPlay(path)));g.append(get,del);r.append(s,g);return r;}
async function fList(i){const box=$('#fl'+i),dir=fdir[i];$('#fp'+i).textContent=dir;
 try{const r=await fetch('/sd/list?dir='+encodeURIComponent(dir),{cache:'no-store'}),j=await r.json();if(dir!==fdir[i])return;
  if(!j.success&&r.status!==404)throw new Error(/no SD/.test(j.error)?FERR.no_card:FERR.sd_busy);
  const fs=(j.files||[]).filter(o=>!o.name.startsWith('.')).sort((a,b)=>(b.dir-a.dir)||a.name.localeCompare(b.name));
  // An album keeps its songs in Disc1/, Disc2/...: show them too, without going in.
  const ds=fs.filter(o=>o.dir);let more=i===1&&dir!==FROOT[1]&&ds.length>8;
  if(i===1&&dir!==FROOT[1])for(const s of ds.slice(0,8)){
   let k={};try{const q=await fetch('/sd/list?dir='+encodeURIComponent(dir+'/'+s.name),{cache:'no-store'});k=await q.json();}catch(e){}
   if(dir!==fdir[i])return;
   if(!k.success||k.files.length>=200)more=true;
   fs.push(...(k.files||[]).filter(o=>!o.dir&&fMp3(o.name)&&!o.name.startsWith('.')).sort((a,b)=>a.name.localeCompare(b.name)).map(o=>({...o,name:s.name+'/'+o.name})));}
  box.replaceChildren(...fs.map(o=>fRow(i,o)));
  if(dir!==FROOT[i])box.prepend(fBtn('← Volver',()=>{fdir[i]=dir.slice(0,dir.lastIndexOf('/'));fList(i);}));
  if(!fs.length)box.append('Vacía.');
  if((j.files||[]).length>=200)box.append('Solo se ven los primeros 200.');
  else if(more)box.append('Faltan canciones: abre cada subcarpeta para verlas todas.');
 }catch(e){box.replaceChildren(e.message+' ',fBtn('Reintentar',()=>fList(i)));}}
// The card is read only when the section comes into view.
new IntersectionObserver((es,ob)=>{if(es.some(e=>e.isIntersecting)){ob.disconnect();fList(0).then(()=>fList(1));}}).observe($('#fil'));
</script></body></html>)HTML";
