#pragma once

#include "../../mod.hpp"

// Grass (2026-11-30): blades of grass from SE-format grass files, drawn into the main scene. SE carries the MT
// Framework grass library (rGrass .grs, sGrass, uGrassWind) but no renderer, shaders or data for it
// (Vibed\RE\grass_se.md); this draws the format with a renderer and shaders of its own. Plan and results:
// Vibed\Grass\README.md.
//
// Always on: a room with a grass file has grass (the user, 2026-12-29: it isn't the player's to switch off). The tuning
// panel shows with the debug server's Dev tools only; test switch DMC4_GRASS=0 = off for that run.
// Files: nativePC\grass\st<room>.grs (the room number, 3 digits), loaded when the room changes; made with Albam
// (Object Properties > DMC4 Grass). SE's GRASS_INPUT (mUseComp 0,
// stride 52, 8 vertices per blade) or dmc4_hook's compact blades (mUseComp 2, 16 bytes per blade, Vibed\Grass\README.md
// "Compact blade format"; the GPU keeps those for both); clusters of at most 8190 blades (16-bit indices).
// Drawing: PostFX's opaque callback (the first main-scene tag of the TRANSPARENT pass): a copy of the scene's target
// (StretchRect), the clusters in view and nearer than the fade end, one indexed draw each, depth tested and written. The
// blades are in default-pool vertex buffers of at most 8 MB (whole clusters each; a reset reads the file again). The
// view-projection is the last opaque draw's gXfViewProj (vertex constants c0-c3), so the blades sit in the same frame
// as the ground (sCamera's matrices are the next frame's). The blade's colour is the lit ground at its root, read from
// the copy (grass.inc).
class Grass : public Mod {
public:
    Grass() = default;
    std::string get_mod_name() override { return "Grass"; };
    std::vector<std::string> get_search_terms() override { return {"grass", "blades", "foliage", "wind", "plants"}; }

    std::optional<std::string> on_initialize() override;
    void on_frame(fmilliseconds& dt) override;
    void on_gui_frame(int display) override;
    void on_config_load(const utility::Config& cfg) override;
    void on_reset() override;
};
