#ifndef REMINDER_SERVICE_H
#define REMINDER_SERVICE_H
#include <Arduino.h>
#include <ArduinoJson.h>

// Reminders and pomodoro (17-dic), kept in the robot so they ring even with
// the PC off. In RAM only: a reboot clears them.
//  - Reminder: "in N minutes" or "at HH:MM" (needs the NTP clock). When due:
//    a card on the screen, a beep every few seconds and orange LEDs, for up
//    to 2 minutes. In quiet hours (23-8) the card and a dim LED only, no sound.
//  - Pomodoro: work / break cycles; a countdown under the face and an alarm
//    at each change.
//  - The alarm stops with a touch on the head or the screen, a shake, or
//    POST /reminders/stop.
static constexpr int REMINDER_MAX = 8;

// Returns the new id (>0), or 0 with *error set.
int addReminderIn(const char* text, uint32_t minutes, const char** error);
int addReminderAt(const char* text, int hour, int minute, const char** error);
bool cancelReminder(int id);   // id 0: all
void cancelAllReminders();
bool isAlarmRinging();
// Stops the ringing alarm (true if one was ringing).
bool stopAlarm(const char* reason);
bool startPomodoro(uint32_t workMin, uint32_t breakMin, uint32_t cycles, const char** error);
void stopPomodoro();
void remindersToJson(JsonObject out);
void pomodoroToJson(JsonObject out);
void updateReminders();  // call from loop()

#endif
