#pragma once
// config_file - the file the mods' settings are read from and saved to: dmc4_hook.cfg (Config.hpp's CONFIG_FILENAME). In
// a test run the test switch DMC4_CONFIG_FILE=<file> names another one (a player's own config, kept under another name)
// and nothing is saved, so a test plays with that config without changing it.
#include "../Config.hpp"
#include "TestSwitch.hpp"

namespace config_file {

inline const char* name()
{
    static const char* const file = [] {
        const char* v = test_switch("DMC4_CONFIG_FILE");
        return v && *v ? v : CONFIG_FILENAME;
    }();
    return file;
}

inline bool writable()
{
    static const bool test = test_switch("DMC4_CONFIG_FILE") != nullptr;
    return !test;
}

} // namespace config_file
