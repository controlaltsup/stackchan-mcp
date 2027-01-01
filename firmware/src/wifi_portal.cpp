// wifi_portal.cpp
// WiFi captive portal for Stack-chan CoreS3
//
// Runs when all known WiFi networks fail, or when BtnA is held at boot.
// Does NOT start face / camera / servo / env / http_server services.
// Blocks until the user saves new credentials, then calls ESP.restart().

#include "wifi_portal.h"

#include <M5Unified.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <esp_heap_caps.h>
#include <esp_attr.h>
#include "face_service.h"

static const char* PORTAL_AP_SSID     = "StackChan-Setup";
static const char* PORTAL_AP_PASSWORD = "";   // empty = open network
// Not a private address (192.168.x): some Android phones take a private answer
// to their internet check as "no internet" and never offer the sign-in page.
static const IPAddress PORTAL_IP(4, 3, 2, 1);

// Back to the saved network after this long without anyone using the page.
// The cap is for a phone that joins by itself and keeps probing forever.
static const uint32_t PORTAL_IDLE_MS = 5UL * 60UL * 1000UL;
static const uint32_t PORTAL_MAX_MS  = 20UL * 60UL * 1000UL;

// Browsers open spare connections and send nothing on them. WebServer serves
// one client at a time and waits 5 s for each, so the page seems dead: drop a
// silent client as soon as another one is waiting.
class PortalServer : public WebServer {
public:
    using WebServer::WebServer;
    void handleClient() override {
        if (_currentStatus == HC_WAIT_READ && !_currentClient.available() &&
            millis() - _statusChange > 1000 && _server.hasClient()) {
            _currentClient.stop();
            _currentStatus = HC_NONE;
        }
        WebServer::handleClient();
    }
};

// ---------------------------------------------------------------------------
// Screen display (ASCII only: the default font has no accents)
// ---------------------------------------------------------------------------

static void drawPortalTitle() {
    M5.Display.fillScreen(0x000F);            // dark-blue background
    M5.Display.setTextColor(0xFFFF);
    M5.Display.setTextSize(2);
    M5.Display.setCursor(10, 10);
    M5.Display.println("Configurar Wi-Fi");
    M5.Display.drawLine(0, 38, M5.Display.width(), 38, 0x7BEF);
}

static void drawScanScreen() {
    drawPortalTitle();
    M5.Display.setCursor(10, 100);
    M5.Display.println("Buscando redes...");
}

static void drawPortalScreen() {
    drawPortalTitle();

    M5.Display.setCursor(10, 50);
    M5.Display.println("1. Conecta el movil a");
    M5.Display.setTextColor(0xFFE0);          // AP name (yellow)
    M5.Display.setCursor(46, 74);
    M5.Display.println(PORTAL_AP_SSID);

    M5.Display.setTextColor(0xFFFF);
    M5.Display.setCursor(10, 106);
    M5.Display.println("2. Toca el aviso de");
    M5.Display.setCursor(46, 130);
    M5.Display.println("iniciar sesion");

    M5.Display.setCursor(10, 162);
    M5.Display.println("Si no sale, abre:");
    M5.Display.setTextColor(0x07FF);          // URL (cyan)
    M5.Display.setCursor(46, 186);
    M5.Display.print("http://");
    M5.Display.println(WiFi.softAPIP().toString());

    M5.Display.setTextSize(1);
    M5.Display.setTextColor(0xBDF7);
    M5.Display.setCursor(10, 220);
    M5.Display.println("Si no carga, apaga los datos moviles");
}

// ---------------------------------------------------------------------------
// HTML pages  (all ASCII — browser renders fine; device-side chars are ASCII)
// ---------------------------------------------------------------------------

static String escapeHtml(const String& value) {
    String escaped;
    escaped.reserve(value.length() + 16);
    for (size_t i = 0; i < value.length(); ++i) {
        switch (value[i]) {
            case '&':
                escaped += "&amp;";
                break;
            case '<':
                escaped += "&lt;";
                break;
            case '>':
                escaped += "&gt;";
                break;
            case '"':
                escaped += "&quot;";
                break;
            case '\'':
                escaped += "&#39;";
                break;
            default:
                escaped += value[i];
                break;
        }
    }
    return escaped;
}

// Build the Wi-Fi selection form dynamically with scanned SSIDs.
static String buildIndexPage(int networkCount, const String ssidList[]) {
    String html;
    html += "<!DOCTYPE html>\n";
    html += "<html lang=\"es\">\n";
    html += "<head>\n";
    html += "<meta charset=\"utf-8\">\n";
    html += "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">\n";
    html += "<title>Wi-Fi de StackChan</title>\n";
    html += "<style>\n";
    html += "body{font-family:sans-serif;max-width:400px;margin:40px auto;padding:0 16px;background:#f0f4ff}\n";
    html += "h1{color:#334;font-size:1.4em}\n";
    html += "label{display:block;margin-top:16px;font-weight:bold;color:#445}\n";
    html += "select,input{width:100%;padding:10px;font-size:1em;border:1px solid #aac;border-radius:6px;box-sizing:border-box;margin-top:4px}\n";
    html += "button{margin-top:20px;width:100%;padding:12px;background:#3366cc;color:#fff;border:none;border-radius:6px;font-size:1em;cursor:pointer}\n";
    html += "button:active{background:#2244aa}\n";
    html += ".note{color:#888;font-size:0.85em;margin-top:8px}\n";
    html += "</style>\n";
    html += "</head>\n";
    html += "<body>\n";
    html += "<h1>Wi-Fi de StackChan</h1>\n";
    html += "<form method=\"POST\" action=\"/save\">\n";
    html += "  <label>Elige tu red</label>\n";
    html += "  <select name=\"ssid\">\n";

    for (int i = 0; i < networkCount; i++) {
        const String escapedSsid = escapeHtml(ssidList[i]);
        html += "    <option value=\"" + escapedSsid + "\">" + escapedSsid + "</option>\n";
    }

    html += "  </select>\n";
    html += "  <label>O escribe su nombre, si no sale en la lista</label>\n";
    html += "  <input name=\"other\" maxlength=\"32\" autocapitalize=\"none\" autocorrect=\"off\">\n";
    html += "  <label>Contrase&ntilde;a</label>\n";
    html += "  <input type=\"password\" name=\"pass\" placeholder=\"(vac&iacute;a si no tiene)\">\n";
    html += "  <p class=\"note\">El robot se reinicia y se conecta a esa red.</p>\n";
    html += "  <button type=\"submit\">Guardar y reiniciar</button>\n";
    html += "</form>\n";
    html += "</body>\n";
    html += "</html>\n";
    return html;
}

static const char SAVE_OK_PAGE[] =
    "<!DOCTYPE html>"
    "<html lang=\"es\">"
    "<head>"
    "<meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>Guardado</title>"
    "<style>"
    "body{font-family:sans-serif;max-width:400px;margin:60px auto;text-align:center;background:#f0f4ff}"
    "h1{color:#393}"
    "p{color:#555}"
    "</style>"
    "</head>"
    "<body>"
    "<h1>&#10003; Guardado</h1>"
    "<p>El robot se est&aacute; reiniciando.</p>"
    "<p>Tarda unos 30 segundos en conectarse a tu Wi-Fi.</p>"
    "</body>"
    "</html>";

// ---------------------------------------------------------------------------
// Main portal entry point
// ---------------------------------------------------------------------------

// Reboots caused by an AP without IP (RTC RAM keeps it across ESP.restart()).
RTC_NOINIT_ATTR static uint32_t s_noIpRestarts;

void runWifiPortal() {
    Serial.println("[PORTAL] Starting WiFi captive portal");

    // The library would keep retrying the lost network, and every retry takes
    // the radio away from the access point's channel.
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(true);
    delay(100);

    // Scan before the access point exists: a scan changes channels for several
    // seconds and would cut off a phone that has just joined.
    // The portal only ends with a restart: keep the display lock for good so
    // the face task (if running) neither overdraws the portal nor races it
    // on the SPI bus. Without a face task the lock is a no-op.
    const bool ownsDisplay = lockDisplayBus(2000);
    if (ownsDisplay) drawScanScreen();
    WiFi.mode(WIFI_STA);
    int n = WiFi.scanNetworks();
    String ssids[32];
    int ssidCount = 0;
    for (int i = 0; i < n && ssidCount < 32; i++) {
        String s = WiFi.SSID(i);
        if (s.length() == 0) continue;
        bool dup = false;
        for (int j = 0; j < ssidCount; j++) {
            if (ssids[j] == s) { dup = true; break; }
        }
        if (!dup) ssids[ssidCount++] = s;
    }
    Serial.printf("[PORTAL] Scanned %d unique SSIDs\n", ssidCount);
    WiFi.scanDelete();

    // Access point only (the station goes off), its address set before phones
    // can see the network. DNS = the robot, so phones find the page by themselves.
    WiFi.mode(WIFI_AP);
    if (!WiFi.softAPConfig(PORTAL_IP, PORTAL_IP, IPAddress(255, 255, 255, 0),
                           IPAddress(4, 3, 2, 2), PORTAL_IP)) {
        Serial.println("[PORTAL] softAPConfig() failed!");
    }
    bool apOk = WiFi.softAP(PORTAL_AP_SSID, PORTAL_AP_PASSWORD);
    if (!apOk) {
        Serial.println("[PORTAL] softAP() failed!");
    }
    delay(200);

    // No AP address means the Wi-Fi driver could not start (usually out of
    // internal RAM): say so and reboot instead of showing a dead portal.
    if (s_noIpRestarts > 3) s_noIpRestarts = 0;  // garbage after power-on
    if (!apOk || WiFi.softAPIP() == IPAddress(0, 0, 0, 0)) {
        // Survives ESP.restart(): at most 3 reboots, then stay on the error.
        const bool giveUp = ++s_noIpRestarts > 3;
        Serial.printf("[PORTAL] AP has no IP (internal heap %u B); %s\n",
                      (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                      giveUp ? "giving up" : "restarting in 5 s");
        if (ownsDisplay) {
            M5.Display.fillScreen(TFT_BLACK);
            M5.Display.setTextSize(2);
            M5.Display.setTextColor(TFT_RED, TFT_BLACK);
            M5.Display.setCursor(10, 90);
            M5.Display.println("Wi-Fi error: no memory?");
            M5.Display.setCursor(10, 130);
            M5.Display.println(giveUp ? "Power-cycle the robot" : "Restarting...");
        }
        if (giveUp) {
            s_noIpRestarts = 0;  // a power cycle starts over
            for (;;) delay(1000);
        }
        delay(5000);
        ESP.restart();
    }
    s_noIpRestarts = 0;

    Serial.printf("[PORTAL] AP up: SSID=%s  IP=%s\n",
                  PORTAL_AP_SSID, WiFi.softAPIP().toString().c_str());

    // Every name resolves to the robot: the phone's "is there internet?" check
    // lands here, and it offers the page ("sign in to the network").
    DNSServer dns;
    if (!dns.start(53, "*", PORTAL_IP)) Serial.println("[PORTAL] DNS failed");

    // Serve the portal
    PortalServer portalServer(80);
    const uint32_t portalStartMs = millis();
    uint32_t lastUseMs = portalStartMs;

    portalServer.on("/", HTTP_GET, [&]() {
        lastUseMs = millis();
        portalServer.sendHeader("Cache-Control", "no-store");
        portalServer.send(200, "text/html", buildIndexPage(ssidCount, ssids));
    });

    // Captive-portal redirect: phones probe random URLs to detect a portal
    portalServer.onNotFound([&]() {
        portalServer.sendHeader("Cache-Control", "no-store");
        portalServer.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
        portalServer.send(302, "text/plain", "");
    });

    portalServer.on("/save", HTTP_POST, [&]() {
        String ssid = portalServer.arg("other");
        ssid.trim();
        if (ssid.length() == 0) ssid = portalServer.arg("ssid");
        if (ssid.length() == 0) {  // nothing chosen: back to the form
            portalServer.sendHeader("Location", "/", true);
            portalServer.send(303, "text/plain", "");
            return;
        }
        String pass = portalServer.arg("pass");

        Serial.printf("[PORTAL] Saving credentials: ssid=%s\n", ssid.c_str());

        Preferences prefs;
        prefs.begin("wifi", false);
        prefs.putString("ssid", ssid);
        prefs.putString("pass", pass);
        prefs.end();

        portalServer.send(200, "text/html", SAVE_OK_PAGE);
        delay(2000);
        ESP.restart();
    });

    portalServer.begin();
    Serial.println("[PORTAL] HTTP server started on port 80");

    // Only now: what the screen asks for already works.
    if (ownsDisplay) drawPortalScreen();

    // Block here — no other tasks running, so no scheduling conflicts.
    // After 5 min without anyone opening the page, reboot and retry the saved
    // network (the router may simply have come back later than the robot).
    while (true) {
        const uint32_t now = millis();
        if (now - lastUseMs > PORTAL_IDLE_MS || now - portalStartMs > PORTAL_MAX_MS) {
            Serial.println("[PORTAL] Nobody is using the page; restarting to retry Wi-Fi");
            ESP.restart();
        }
        portalServer.handleClient();
        M5.update();
        delay(10);
    }
    // Never reached; /save handler calls ESP.restart()
}
