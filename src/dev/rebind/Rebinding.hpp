#pragma once

#include "../../mod.hpp"

// Rebinding: a button set per character and the game's key-config screens with a page per character (Vibed/Rebinding/
// README.md). sdk/Bindings holds the sets (Nero's / Dante's in the save, the others in dmc4_hook_bindings.ini) and the
// characters' own actions; KeyConfig.cpp extends the Options' keyboard / controller screens: the character row cycles
// Nero -> Dante -> every other character, whose page lists its own rows and actions.
class Rebinding : public Mod {
public:
    Rebinding() = default;
    std::string get_mod_name() override { return "Rebinding"; };
    std::vector<std::string> get_search_terms() override { return {"rebind", "binding", "buttons", "keys", "controls", "key config"}; }

    static bool mod_enabled;

    std::optional<std::string> on_initialize() override;
    void on_gui_frame(int display) override;
    void on_config_load(const utility::Config& cfg) override;
    void on_config_save(utility::Config& cfg) override;
};
