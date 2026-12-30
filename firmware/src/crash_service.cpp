#include "crash_service.h"

#include <esp_core_dump.h>
#include <esp_idf_version.h>

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 1, 0)

static esp_core_dump_summary_t s_crash;
static bool s_read = false;
static bool s_found = false;

static void addHex(JsonVariant v, uint32_t address) {
    char text[11];
    snprintf(text, sizeof(text), "0x%08lx", (unsigned long)address);
    v.set(text);  // ArduinoJson copies char arrays
}

void addLastCrash(JsonObject fw) {
    if (!s_read) {  // it cannot change while the robot is on
        s_read = true;
        // A crash saved by IDF 4.4 has another header: IDF 5 reads it as empty (no task).
        s_found = esp_core_dump_image_check() == ESP_OK && esp_core_dump_get_summary(&s_crash) == ESP_OK &&
                  s_crash.exc_tcb != 0;
    }
    if (!s_found) return;
    JsonObject crash = fw["last_crash"].to<JsonObject>();
    char task[sizeof(s_crash.exc_task) + 1] = {};
    memcpy(task, s_crash.exc_task, sizeof(s_crash.exc_task));
    crash["task"] = task;
    addHex(crash["pc"].to<JsonVariant>(), s_crash.exc_pc);
    crash["cause"] = s_crash.ex_info.exc_cause;
    addHex(crash["addr"].to<JsonVariant>(), s_crash.ex_info.exc_vaddr);
    JsonArray trace = crash["backtrace"].to<JsonArray>();
    const uint32_t depth = min((uint32_t)16, s_crash.exc_bt_info.depth);
    for (uint32_t i = 0; i < depth; i++) addHex(trace.add<JsonVariant>(), s_crash.exc_bt_info.bt[i]);
    if (s_crash.exc_bt_info.corrupted) crash["incomplete"] = true;
    char elf[17] = {};
    for (size_t i = 0; i + 1 < sizeof(elf) && i < APP_ELF_SHA256_SZ; i++) elf[i] = (char)s_crash.app_elf_sha256[i];
    crash["elf"] = elf;
}

#else
void addLastCrash(JsonObject) {}
#endif
