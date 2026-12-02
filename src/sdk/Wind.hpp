#pragma once

#include <glm/glm.hpp>

// The air's velocity anywhere in the room, shared by everything the wind moves (Vibed\Wind\README.md). Version 1: one
// global wind, a direction and speed with gusts (a wave travelling along the wind, the Grass shader's shape), calm unless
// set. Room winds and SE's wind units (uGrassWind point / direction / line / global, the uSynchroGrassWind* that follow a
// unit, keyed .grw winds spawned by effects) come in as more sources here, so every consumer (chains now; grass, effects
// later) feels the same air.
namespace wind {

struct Global {
    float yaw = 35.0f;          // degrees about up, from game +x: the way the air moves
    float speed = 0.0f;         // cm/s at a gust's peak (0 = calm)
    float wavelength = 1100.0f; // cm between gusts
    float travel = 260.0f;      // cm/s: how fast the gusts move along the wind
};
void set_global(const Global& g);
Global global();

// Once a frame (main thread): the wind clock steps by the game's frame time (it stops with the game).
void tick();
float time();                   // seconds on the wind clock

// The air's velocity at `p` (game cm) now, cm/s. Any thread.
glm::vec3 air(const glm::vec3& p);

} // namespace wind
