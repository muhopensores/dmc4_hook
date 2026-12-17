#pragma once

#include <string>
#include <type_traits>
#include <vector>

namespace utility { class Config; }
struct dmc4_plugin;
typedef void (*dmc4_callback)(void* user);

// The plugin loader behind the Plugins mod: loads plugins\*.dll, gives each the dmc4_api table
// (plugin_sdk\include\dmc4_plugin.h) and runs their callbacks with crash isolation. Plan: Vibed\Plugins\README.md.
namespace plugins {

// startup (Plugins::on_config_load, the game's main thread before WinMain): loads every plugin once
void load_all(const char* folder, const utility::Config& cfg);

// game thread, once per game frame (the frame hook)
void frame();
uint64_t frame_number();   // game frames since the hook started (the plugins' frame callback count)

// the menu: one section per plugin with its status, log and the plugin's own panel
void draw();

// the plugins' settings and the list of plugins switched off
void save_config(utility::Config& cfg);

// For api functions that call back into a plugin (players->run_as): fn(user) with crash isolation. A crash stops `self`
// (its callbacks go, the reason is logged with `what`) and returns false.
bool run_guarded(dmc4_plugin* self, dmc4_callback fn, void* user, const char* what);
bool running(const dmc4_plugin* self);   // loaded and not stopped

// The same for a callback of any signature: `body` is a lambda that calls the plugin (and stores its result). Skipped
// once the plugin has stopped; a crash in it stops the plugin. Every callback a plugin registers goes through this,
// except its class's vtable slot functions, which the game calls directly.
template <typename Body> bool call_plugin(dmc4_plugin* self, const char* what, Body&& body) {
    using Stored = std::remove_reference_t<Body>;
    return run_guarded(self, [](void* user) { (*static_cast<Stored*>(user))(); }, (void*)&body, what);
}

// For the api tables in other files: a line in the plugin's log (as api->log), and its DLL's file name.
void plugin_log(dmc4_plugin* self, int level, const std::string& text);
std::string plugin_file(const dmc4_plugin* self);
// The DLL file ("vergil.dll", as plugin_file and session_check's "plugin <file> <hash>" lines) whose player class is
// that registry character; "" for the bases and characters no plugin registered (PluginPlayers.cpp)
std::string character_file(int character);

// What the hook knows of each plugin DLL found (the debug server's `plugins` tool, the menu's list).
struct Info {
    std::string file, name, version, author, description;
    std::string state;     // "off" (switched off), "failed", "running", "stopped" (crashed or quit)
    std::string error;
    bool enabled = true;   // the user's switch (takes effect at the next start)
    int hooks = 0;
    std::vector<std::string> log;   // its last log lines
};
std::vector<Info> list();

} // namespace plugins
