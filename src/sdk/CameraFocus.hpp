#pragma once
// camera_focus - more than the player for the follow camera to keep in view (a character's clone, a summoned partner).
//
// The follow camera sets its target (cCameraPlayer mEndTar +0x210) and its place (mEndPos +0x220) every frame and eases
// toward both: the free camera in main00 (0x419130, this in edi) on sMediator's player, the lock-on camera in main01
// (0x419840, stdcall this; its mode comes from the camera's own rules, not from holding lock-on: in room 400 with a
// Scarecrow locked on it stayed in main00). While a provider names points for the camera's player, after either one the
// camera backs off along its own view direction until every point is within the view's half height at its depth
// (kMargin), never closer than the game put it and at most kMaxPull further. Its target and direction stay the game's:
// moving the target toward the points (the first versions) kept the camera turning. The extra distance eases toward
// what is wanted (kEaseOut / kEaseIn a tick, kHold of slack) and back to none when the points go.
//
// Providers run inside the camera's update, a simulated step: they must read game state only (under rollback netplay
// both machines then frame the same points; the camera turns the stick's direction, so it is gameplay).
#include <cstdint>

namespace camera_focus {

struct Point {
    float position[3];   // game cm, at the body's middle
    float weight;        // > 0: framed; 0: ignored
};
// how many points it wrote (at most max) for this player's camera
using Provider = int (*)(uintptr_t player, Point* out, int max, void* user);

constexpr float kMargin = 1.35f;        // a point's distance off the view line x this = the view's half height at its depth
constexpr float kMaxPull = 1200.0f;     // cm past the game's distance at most
// share of the gap the extra distance closes per camera update, backing off / coming back in (the update ran about
// twice a frame in room 400: 0.02 brought it in from 330 cm in about half a second)
constexpr float kEaseOut = 0.025f;
constexpr float kEaseIn = 0.01f;
constexpr float kHold = 60.0f;          // cm: a wanted distance this close to the shown one changes nothing

bool add_provider(Provider provider, void* user);   // installs the hooks on first use
// the follow camera of `player` (the main view's, sMediator's player) holds still for the next `frames` frames (1/60 s
// each, real time): its target and place stay what they were the update before the hold began, then the game eases it
// back to him. Renew it every tick of the move (NG3's warp slashes: its camera doesn't track Ryu through the warps).
// follow (0-1): how much of the game's own move of the camera it keeps (0 = still; 0.5 = half way toward where the game
// would put it, each update). 0 frames = off now. false = no hooks
bool hold(uintptr_t player, int frames, float follow = 0.0f);
// while `player`'s camera is held: it glides sideways, up or down, its direction and distance kept, until `point3` (game cm)
// is in its middle, closing `share` (0-1) of the gap each update. For this frame's hold only: renew it with hold(), which
// drops it
bool hold_centre(uintptr_t player, const float* point3, float share);

} // namespace camera_focus
