// wifi_manager.cpp
//
// 连接优先级：
//   1. NVS 里用户配网存的凭证（Preferences, namespace "wifi"）
//   2. config.h 里的 WIFI_SSID_0 / WIFI_SSID_1（硬编码备用）
//
// 每个网络超时 15 秒。
// 全部失败返回 false，main.cpp 负责调用 runWifiPortal()。

#include <M5Unified.h>
#include <WiFi.h>
#include <Preferences.h>
#include "wifi_manager.h"
#include "config_loader.h"
#include "camera_service.h"
#include "dance_service.h"
#include "face_service.h"
#include "mic_service.h"
#include "playback_service.h"

#define WIFI_CONNECT_TIMEOUT_MS  15000   // 每个网络的超时（ms）
// serviceWiFi() 重连间隔. A connection scans every channel (about 2 s) and then
// needs DHCP; asking again every 5 s would restart it before it finishes.
#define WIFI_RECONNECT_INTERVAL_MS 15000

// Mesh networks: look for a stronger access point after a minute of weak
// signal, at most every 15 minutes (2 hours if the last try did not help) and
// never while speaking, recording, dancing or using the camera.
#define WIFI_WEAK_RSSI_DBM      -70
#define WIFI_WEAK_HOLD_MS       60000UL
#define WIFI_ROAM_INTERVAL_MS   (15UL * 60UL * 1000UL)
#define WIFI_ROAM_BACKOFF_MS    (2UL * 60UL * 60UL * 1000UL)

// 内部：尝试连接一个 SSID，超时 WIFI_CONNECT_TIMEOUT_MS。
// 返回 true = 连上。
// Last reason the station dropped or failed to join (WIFI_REASON_*), logged
// on a timeout so a wrong password (15 / 204) can be told from a radio problem.
static volatile int s_lastDiscReason = 0;

// Written by the Wi-Fi event task, read by the main loop (32-bit, no lock).
static volatile bool s_linkUp = false;
static volatile bool s_roaming = false;   // the next disconnect is our own
static volatile unsigned long s_drops = 0;
static volatile int s_lastDropReason = 0;
static volatile unsigned long s_lastDropMs = 0;
static volatile unsigned long s_connectedSinceMs = 0;
static unsigned long s_roams = 0;

static bool tryConnect(const char* ssid, const char* password) {
    if (!ssid || strlen(ssid) == 0) return false;
    static bool eventHooked = false;
    if (!eventHooked) {
        eventHooked = true;
        WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t info) {
            s_lastDiscReason = info.wifi_sta_disconnected.reason;
            // Failed attempts also land here: count only the loss of a live link.
            if (s_linkUp && !s_roaming) {
                s_drops = s_drops + 1;
                s_lastDropReason = info.wifi_sta_disconnected.reason;
                s_lastDropMs = millis();
            }
            s_linkUp = false;
            s_roaming = false;
        }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
        WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t) {
            s_linkUp = true;
            s_roaming = false;
            s_connectedSinceMs = millis();
        }, ARDUINO_EVENT_WIFI_STA_GOT_IP);
    }
    s_lastDiscReason = 0;

    Serial.printf("[WIFI] Trying: %s\n", ssid);
    WiFi.begin(ssid, (password && strlen(password) > 0) ? password : nullptr);

    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED) {
        if (millis() - start >= WIFI_CONNECT_TIMEOUT_MS) {
            const int reason = s_lastDiscReason;
            WiFi.disconnect(false);
            Serial.printf("[WIFI] Timeout: %s (last disconnect reason %d)\n", ssid, reason);
            return false;
        }
        delay(250);
        Serial.print(".");
    }
    Serial.printf("\n[WIFI] Connected: %s  IP: %s  AP: %s ch %d  %d dBm\n",
                  ssid, WiFi.localIP().toString().c_str(), WiFi.BSSIDstr().c_str(),
                  (int)WiFi.channel(), (int)WiFi.RSSI());
    // 连网成功toast：屏幕短暂显示SSID+IP（约3秒），随后被脸覆盖。
    // 出门/回国场景下让人一眼确认它上的是哪个网。
    // The face task draws the GIF on the same SPI bus: drawing here without
    // the display lock crashed the board (SPI mutex given by the wrong task).
    // Holding the lock for the 3 s also keeps the toast from being overdrawn.
    if (lockDisplayBus(2000)) {
        M5.Display.fillScreen(TFT_BLACK);
        M5.Display.setTextColor(0x07E0);  // 绿色
        M5.Display.setTextSize(2);
        M5.Display.setCursor(10, 90);
        M5.Display.printf("WiFi OK!\n\n  %s\n\n  %s", ssid, WiFi.localIP().toString().c_str());
        delay(3000);
        M5.Display.fillScreen(TFT_BLACK);  // clear the toast, then 1 s of black
        unlockDisplayBus();
    }
    endBootSplash(1000);  // the face starts 1 s after the toast is gone
    return true;
}

bool connectWiFi() {
    Serial.println("\n[WIFI] Starting connection sequence");
    WiFi.mode(WIFI_STA);
    // Several mesh nodes share the SSID. The default (fast scan) joins the
    // first one it hears, even a far one; scan all channels, take the strongest.
    WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
    WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
    // Always powered from USB: no modem sleep, it delays incoming requests.
    WiFi.setSleep(false);

    // ── 1. NVS 保存的用户凭证（优先）────────────────────────────────────────
    String deferredSsid, deferredPass;  // NVS network tried after config.h
    {
        Preferences prefs;
        prefs.begin("wifi", true);   // read-only
        String nvsSsid = prefs.getString("ssid", "");
        String nvsPass = prefs.getString("pass", "");
        prefs.end();

        // Same SSID as a network in config.h: try config.h's password first and
        // the saved one only if that fails (an outdated or empty saved password
        // cost 15 s at every boot, reason 210).
        bool inConfig = false;
#if WIFI_NETWORK_COUNT >= 1
        if (nvsSsid == WIFI_SSID_0) inConfig = true;
#endif
#if WIFI_NETWORK_COUNT >= 2
        if (nvsSsid == WIFI_SSID_1) inConfig = true;
#endif
#if WIFI_NETWORK_COUNT >= 3
        if (nvsSsid == WIFI_SSID_2) inConfig = true;
#endif
        if (inConfig) {
            Serial.printf("[WIFI] NVS SSID %s is also in config.h; trying config.h first\n", nvsSsid.c_str());
            deferredSsid = nvsSsid;
            deferredPass = nvsPass;
        } else if (nvsSsid.length() > 0) {
            Serial.printf("[WIFI] NVS credentials found: %s\n", nvsSsid.c_str());
            if (tryConnect(nvsSsid.c_str(), nvsPass.c_str())) {
                return true;
            }
            Serial.println("[WIFI] NVS credentials failed, trying hardcoded networks");
        } else {
            Serial.println("[WIFI] No NVS credentials");
        }
    }

    // ── 2. config.h の硬编码网络（依次尝试）────────────────────────────────

    struct NetEntry { const char* ssid; const char* pass; };
    static const NetEntry NETWORKS[WIFI_NETWORK_COUNT] = {
#if WIFI_NETWORK_COUNT >= 1
        { WIFI_SSID_0, WIFI_PASSWORD_0 },
#endif
#if WIFI_NETWORK_COUNT >= 2
        { WIFI_SSID_1, WIFI_PASSWORD_1 },
#endif
#if WIFI_NETWORK_COUNT >= 3
        { WIFI_SSID_2, WIFI_PASSWORD_2 },
#endif
    };

    for (int i = 0; i < WIFI_NETWORK_COUNT; i++) {
        if (tryConnect(NETWORKS[i].ssid, NETWORKS[i].pass)) {
            return true;
        }
    }

    if (deferredSsid.length() > 0 && tryConnect(deferredSsid.c_str(), deferredPass.c_str())) {
        return true;
    }

    // ── 全部失败 ──────────────────────────────────────────────────────────────
    Serial.println("[WIFI] All networks failed");
    return false;
}

WifiLinkStats getWifiLinkStats() {
    return {s_drops, s_lastDropReason, s_lastDropMs, s_roams, s_connectedSinceMs};
}

// True when it asked for a reconnection to find a stronger access point.
static bool roamIfWeak(unsigned long now) {
    static unsigned long weakSinceMs = 0;
    static unsigned long lastRoamMs = 0;
    static unsigned long lastCheckMs = 0;
    static bool stillWeakAfterRoam = false;
    if (now - lastCheckMs < 5000) return false;
    lastCheckMs = now;

    const int rssi = WiFi.RSSI();
    if (rssi == 0 || rssi >= WIFI_WEAK_RSSI_DBM) {
        weakSinceMs = 0;
        if (rssi != 0) stillWeakAfterRoam = false;
        return false;
    }
    if (weakSinceMs == 0) weakSinceMs = now;
    if (now - weakSinceMs < WIFI_WEAK_HOLD_MS) return false;
    const unsigned long wait = stillWeakAfterRoam ? WIFI_ROAM_BACKOFF_MS : WIFI_ROAM_INTERVAL_MS;
    if (lastRoamMs != 0 && now - lastRoamMs < wait) return false;
    if (isPlaybackBusy() || isPlaybackActive() || isMicRecordingActive() ||
        isCameraSessionActive() || isDancing()) return false;

    lastRoamMs = now;
    weakSinceMs = 0;
    stillWeakAfterRoam = true;   // cleared as soon as the signal is good
    s_roams++;
    Serial.printf("[WIFI] Weak signal (%d dBm, AP %s): looking for a stronger one\n",
                  rssi, WiFi.BSSIDstr().c_str());
    s_roaming = true;
    if (!WiFi.reconnect()) s_roaming = false;
    return true;
}

void serviceWiFi() {
    static unsigned long lastReconnectMs = 0;
    static bool wasConnected = false;

    // s_linkUp too: after a drop with reason 2 (AUTH_EXPIRE) the 2.0.x library
    // keeps saying "connected" and never reconnects by itself.
    if (WiFi.status() == WL_CONNECTED && s_linkUp) {
        if (!wasConnected) {
            Serial.printf("[WIFI] Connected: %s  AP: %s ch %d  %d dBm\n",
                          WiFi.localIP().toString().c_str(), WiFi.BSSIDstr().c_str(),
                          (int)WiFi.channel(), (int)WiFi.RSSI());
        }
        wasConnected = true;
        if (roamIfWeak(millis())) lastReconnectMs = millis();
        return;
    }

    unsigned long now = millis();
    if (wasConnected) {
        // Just dropped: the Wi-Fi library is already reconnecting by itself.
        wasConnected = false;
        lastReconnectMs = now;
        Serial.printf("[WIFI] Link lost (reason %d)\n", (int)s_lastDiscReason);
    }
    if (now - lastReconnectMs < WIFI_RECONNECT_INTERVAL_MS) {
        return;
    }
    lastReconnectMs = now;

    Serial.println("[WIFI] Disconnected. Reconnect requested.");
    WiFi.reconnect();
}
