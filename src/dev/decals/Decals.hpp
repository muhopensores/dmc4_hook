// Decals.hpp: marks on the drawn floor and walls (blood, scorches, bullet holes). The game's own (uAdhesion, Vibed\RE\uAdhesion.md)
// needs a model to stick to and lays its triangles on the collision, which isn't the drawn floor everywhere. These are drawn
// from the frame's depth texture: a box a mark, multiplied onto the finished solid scene, so they keep its light and shadow and
// lie on whatever is drawn there, steps included. Object IDs keep them off characters, or on one: a mark on a model's joint
// (a wound). Plan: Vibed\Blood\README.md
#pragma once
#include <cstdint>
#include <string>

namespace decals {

struct Decal {
    std::string texture;             // a .tex by its game path, without the extension; its alpha is the shape
    float uv[4] = {0, 0, 1, 1};      // the part of it: u0 v0 u1 v1
    float pos[3] = {};               // game cm
    float normal[3] = {0, 1, 0};     // out of the surface
    float along[3] = {0, 0, 1};      // the picture's top points this way (made square to the normal)
    float half[2] = {50, 50};        // cm: half its width and height
    float depth = 25;                // cm it reaches before and behind the surface
    float colour[3] = {1, 1, 1};     // the surface is multiplied by this (0-2) where the shape is whole
    float opacity = 1;
    float grow = 0;                  // frames it spreads from start_size to its size
    float start_size = 0.4f;
    float life = 1800, fade = 300;   // frames it stays, the last `fade` of them fading out
    uintptr_t model = 0;             // a uModel it lies on instead of the stage: it follows the joint, and only that model takes it
    int joint = -1;                  // ... by the joint's number
};

// game thread. > 0 = its number, 0 = no such texture. At most kMost: the oldest goes. All go with the room
constexpr int kMost = 160, kMostOnModel = 14;
int add(const Decal& decal);
void clear();
void forget_model(uintptr_t model);  // it goes: its marks go with it
bool install();
void on_reset();                     // before the device resets

} // namespace decals
