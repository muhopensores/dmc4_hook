#pragma once

#include "../mod.hpp"

// Trickster's Air Trick to a Grim Grip (the user, 2026-12-30: "should also give dante grim trick", for grips that join
// the platforms of added rooms). The move and its input are the game's; a grip as the target is ours, and takes no trick.
class GrimTrick : public Mod {
public:
    GrimTrick() = default;

    static bool mod_enabled;

    std::string get_mod_name() override { return "GrimTrick"; };
    std::vector<std::string> get_search_terms() override {
        return {
            "grim trick, grim grip, air trick",
        };
    }
    std::optional<std::string> on_initialize() override;

    void on_config_load(const utility::Config& cfg) override;
    void on_config_save(utility::Config& cfg) override;

    void on_gui_frame(int display) override;

private:
    std::unique_ptr<FunctionHook> air_trick_hook;
    std::unique_ptr<FunctionHook> trick_row_hook;
    std::unique_ptr<FunctionHook> setup_hook;
    std::unique_ptr<FunctionHook> dtor_hook;
};
