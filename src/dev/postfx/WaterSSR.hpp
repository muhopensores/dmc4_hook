#pragma once

#include <string>

// water_ssr: screen-space reflections on the game's water (PostFX's reflections, Vibed\PostFX\README.md "Reflections on
// water"). The three water surface pixel shaders the rooms draw with (XfWater ps 0 and ps 1: uWater / uOceanWater, the
// Fortuna sea in rooms 105, 400, 401; XfFlowingWater: uFlowingWater, rooms 203, 400) are replaced by ports of them
// (water.inc: computing exactly what the game's do, checked with an interpreter) whose cube reflection gives way to the
// screen-space trace where it finds the scene. They're found by the hash of the game's bytecode in any technique's pixel
// shader records, compiled with each original's registers, and bound with what the trace reads by post_fx::ssr::on_bind.
// Follows PostFX's reflections switch (with it off, or under RTX Remix, the game's shaders are back).
namespace water_ssr {

struct Status {
    bool        found = false;      // the game's water shaders were found
    int         targets = 0;
    int         replaced = 0;
    int         failed = 0;
    bool        compiling = false;
    bool        from_file = false;
    std::string error;
    std::string waiting;
};

void init();                // the pixel shader bind listener (once)
void update(bool on);       // render thread, every frame
Status status();

} // namespace water_ssr
