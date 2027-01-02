#ifndef DANCE_SERVICE_H
#define DANCE_SERVICE_H
#include <Arduino.h>

// Dances of this robot alone, run by the robot itself (no PC needed). The
// dances of the pair are run by the PC (mcp_server/dances.py) with /move.
//
// Servo safety (the owner's rule: the head never turns fast): every figure
// lasts as long as its path needs to stay under 36 deg/s, starts and stops
// softly, and stays within 16..64 deg of tilt around the middle pose.

// Dances:  mezcla (five figures at random, new every time), ola, remolino,
//          paseo, saludo
// Shows:   reloj, pajaros, marcianos, cohete: the ones of the pair
//          (mcp_server/dance_shows.py) for one robot, with lights and beeps.
//          The beeps are off in work hours, from 23 to 8 and while the clock is
//          unknown; then only the lights.
// Figures: balanceo, cabeceo, diagonal, zigzag, cuadro, reverencia, miradita,
//          circulo, ocho, serpiente, espiral
bool isDanceName(const char* name);

// Glide to the middle pose, dance, glide home; faces and moving lights
// meanwhile. Replaces a dance already running. False if the head cannot move.
bool startDance(const char* name);
// Ends the dance with a slow glide home. False if it was not dancing.
bool stopDance();

bool isDancing();
const char* getDanceName();      // "" when not dancing
uint32_t getDanceSecondsLeft();  // 0 when not dancing

// Call from loop(): puts the face and the lights back when the dance ends,
// also when another head command cut it short.
void updateDance();

#endif
