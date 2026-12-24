#ifndef WIFI_MANAGER_H
#define WIFI_MANAGER_H

// WiFi 连接尝试。
// 返回 true  = 连上了某个网络。
// 返回 false = 全部失败，调用方应进入配网模式。
bool connectWiFi();

// 在 loop() 里调用：断线后自动重连。
void serviceWiFi();

// Link history since boot, shown on /status: a robot that stops answering with
// few drops here is not losing its Wi-Fi link.
struct WifiLinkStats {
    unsigned long drops;           // link lost without us asking for it
    int lastDropReason;            // WIFI_REASON_*, 0 = none yet
    unsigned long lastDropMs;      // millis() of that drop
    unsigned long roams;           // reconnections looking for a stronger AP
    unsigned long connectedSinceMs;
};
WifiLinkStats getWifiLinkStats();

#endif
