#ifndef PET_SERVICE_H
#define PET_SERVICE_H
#include <Arduino.h>
#include <ArduinoJson.h>

// The robot as a pet (30-dic): level by caresses, churus, clothes, being glad
// to see you after a day alone, and the soft hoot or purr when it is stroked
// with the owl, cat or otter face. Rules in pet_rules.h, drawings in pet_wear.h. Saved in NVS "pet".
// All of it from the main loop, except the two getters the face task uses.

// Call from loop().
void updatePet();

// A real caress (stroke on the head).
void petCaress();
// Somebody used the robot: a touch, a spoken order, a tool. Shows how glad it
// is if nobody had for a day or more.
void petSeen();

// What is done to its body, with the owl, cat or otter face (motion and touch
// services): a face, and a soft call when it may sound.
void petLifted(bool dozing);
void petTilted(uint32_t faceMs);
void petLevelAgain();
void petShaken();
void petWokenByTouch();         // only the face: the finger may be there to talk to it
void petHello();                // the end of the boot: its hello, or the usual chime

// Its own sounds (saved, on by default). Quiet hours silence them anyway.
bool arePetSoundsOn();
void setPetSounds(bool on);

// Gives a churu. False if it is full.
bool petChuru();
// Clothes by id (pet_rules.h). False with *error if unknown or not earned yet.
bool petWear(const char* id, const char** error);

int petLevel();
int petFullness();              // 0-100
uint32_t petPoints();
uint32_t petPointsForNext();    // points of the next level
void petToJson(JsonObject out);  // for /pet and /status.json

// For the face task.
uint8_t petWearNow();
float petChuruProgress();       // 0..1 while it is eating, negative otherwise

#endif
