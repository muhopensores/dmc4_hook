#pragma once
// The sDevil4Main update/tail hooks and the FPS lock.
#include <optional>
#include <string>
#include "dev/netplay/CoopOnline.hpp"

extern bool g_native_tail_due;
extern double g_cost_wait_ms;
extern double g_cost_loop_ms;

std::optional<std::string> install_main_hooks(CoopOnline* mod);
void hold_fps_lock(bool hold);
