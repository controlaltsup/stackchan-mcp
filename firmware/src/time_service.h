#ifndef TIME_SERVICE_H
#define TIME_SERVICE_H
#include <Arduino.h>
#include "config_loader.h"  // so config.h overrides take effect

// Local time from NTP (17-dic). Started after Wi-Fi; the clock is valid a
// moment later. Spain by default (CET/CEST with the summer change).
#ifndef STACKCHAN_TZ
#define STACKCHAN_TZ "CET-1CEST,M3.5.0,M10.5.0/3"
#endif
#ifndef STACKCHAN_NTP_SERVER
#define STACKCHAN_NTP_SERVER "pool.ntp.org"
#endif
// Quiet hours, same as the PC autopilot silence: from 23:00 to 08:00.
#ifndef STACKCHAN_QUIET_FROM_HOUR
#define STACKCHAN_QUIET_FROM_HOUR 23
#endif
#ifndef STACKCHAN_QUIET_TO_HOUR
#define STACKCHAN_QUIET_TO_HOUR 8
#endif

void initTimeService();
// True once NTP has set the clock (year >= 2024).
bool timeIsValid();
// Waits up to timeoutMs for the first NTP answer. True if the clock is valid.
bool waitForTime(uint32_t timeoutMs);
// Local hour 0-23, or -1 if the clock is not set yet.
int localHour();
// Local hour and minute. False if the clock is not set yet. Any task.
bool localClock(int* hour, int* minute);
// True between STACKCHAN_QUIET_FROM_HOUR and STACKCHAN_QUIET_TO_HOUR.
// False while the clock is unknown.
bool isQuietHours();

#endif
