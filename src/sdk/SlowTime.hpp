#pragma once
// slow_time - a witch time any character can start (plugin API 26 players->slow_time; the Vergil plugin starts it on a
// perfect dodge, sdk/PerfectDodge, but nothing ties it to dodges). Two phases, each with its own setting (the Plugins panel; players who don't like
// slow motion turn them off):
// - universal: for kUniversalFrames everything runs at kUniversalRate, the dodger included (sWorkRate's player, enemy
//   and room rates: players, their shells and weapons, enemies and their shells, stage sets);
// - world: until kTotalFrames the enemies and the stage stay at kWorldRate (the enemy and room rates, as the game's
//   time-slow stage set does) while the players run at full speed, except the dodger's own plugin shells (his
//   projectiles), which are slowed one by one; the dodger leaves an after-image (mods/AfterImage) every
//   kTrailInterval frames.
// A colour grade comes with it (the game's uHSVFilter + uColorSpaceFilter on the filter line): a strong cool, washed
// out grade at the freeze (its impact), easing to a lighter blue tint over the world phase's first kGradeEase frames,
// fading out over its last kGradeEase frames.
// Enemy effects: some spawns test an LMT event bit's level, not its rising edge (uModel::updateFrame keeps
// mSequence = the runs under the tick's span), so at a low rate they fire on every tick the bit stays on (about 21 x
// per event at 0.05, 8 x at 0.15; the stock time slow's 0.2 already gives ~6): uEnemy::setFootEffect (20 callers, a
// line cast each: the user's stutter), uEmAngelo::setEffectFromMotSeq's bits 29-31 (Angelo Bianco / Alto, Credo's
// ground slam), uEm018's bit 31. While slow time runs
// they fire only on ticks where the enemy's motion crosses a whole frame (a run of n frames then fires n times, as at
// normal speed). Normal play is untouched. About 70 other readers of mSequence weren't classified.
// The rates it found at the start are put back at the end, on a room change or when the dodger goes. A new start while
// one runs starts the phases again (one at a time, whoever started it last). Frames are game ticks, not slowed ones.
// Not with other players in (co-op, PvP, netplay; the user, 2026-12-31: "should also not slow down on perfect dodge"): start
// and start_freeze return false then, the dodge itself and what it pays stay.
// Netplay (only the test switch DMC4_TEST_SLOW starts one there now): the simulation (phases, the speed rates, the
// shells' speed) runs once per simulated tick (TICK_START while frame_hooks::ticks_driven, re-simulated ticks too, else
// FRAME_END) and goes back with the frames (rollback, with the three rates it writes); the grade and the after-images
// are presentation (FRAME_END). The two settings must be the same on every machine: netplay writes the host's into
// universal_enabled / world_enabled for the session.
#include <cstdint>

namespace slow_time {

constexpr float kUniversalFrames = 15.0f, kUniversalRate = 0.05f;   // the freeze
constexpr float kTotalFrames = 180.0f, kWorldRate = 0.15f;
constexpr float kTrailInterval = 4.0f;
// the grade: saturation added (-1 = grey) and the R / G / B scale, at the freeze and in the world phase
constexpr float kFreezeSaturation = -0.6f, kFreezeScale[3] = {0.8f, 0.92f, 1.25f};
constexpr float kWorldSaturation = -0.3f, kWorldScale[3] = {0.88f, 0.95f, 1.12f};
constexpr float kGradeEase = 15.0f;

extern bool universal_enabled;   // the universal phase (default on)
extern bool world_enabled;       // the world phase (default on)

bool start(uintptr_t player);    // false when both phases are off, others play too or no frame hook
bool start_freeze(uintptr_t player);   // the universal phase alone (no world phase after it); false when it's off
void stop();                     // ends it now (rates back)
void install_test();             // DMC4_TEST_SLOW=<ticks>[:<player>] (dev builds): a start every <ticks> session ticks
bool active();

} // namespace slow_time
