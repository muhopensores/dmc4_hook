#pragma once

#include "../../mod.hpp"

// MotionBlur (2026-11-30): the game's own motion blur in gameplay. DX9 has a complete velocity-based motion blur
// (uMotionBlurFilter, move line 4: camera blur from depth, plus a per-object pass for units whose trans mode has bit 0x20,
// from each model's previous world matrix) that only the m02_101s cutscene uses. This keeps one filter of ours alive in
// gameplay rooms (none while the room or a cutscene has its own) and gives players and enemies the object bit. The values
// are the filter's own defaults. Findings: Vibed\DXVK\README.md "The game's own motion blur".
namespace motion_blur {
// Keeps the filter up with its object pass for the next few frames whatever the switches say (the camera part stays as
// the user set it): AfterImage's smear asks for it every frame copies are out. Game thread.
void request_object_pass();
// The object pass may be asked for in this room (AfterImage with smear on): the filter is made and drawn for a few frames
// when the room starts, with nothing tagged. Its first draw costs ~35 ms of GPU (2560 x 1440), which otherwise landed ~30
// frames into the first dash, as the first copies faded. Call every frame it applies. Game thread.
void warm_up();
} // namespace motion_blur

class MotionBlur : public Mod {
public:
    MotionBlur() = default;
    std::string get_mod_name() override { return "MotionBlur"; };
    std::vector<std::string> get_search_terms() override { return {"motion blur", "blur", "velocity"}; }

    static bool camera_blur;   // the whole view's blur when the camera moves
    static bool object_blur;   // players and enemies blur when they move (each model as one piece)

    std::optional<std::string> on_initialize() override;
    void on_frame(fmilliseconds& dt) override;
    void on_gui_frame(int display) override;
    void on_config_load(const utility::Config& cfg) override;
    void on_config_save(utility::Config& cfg) override;
};
