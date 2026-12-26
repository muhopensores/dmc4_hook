#include "NoPush.hpp"

#include <windows.h>

namespace push_pass {
namespace {
struct Window {
    uintptr_t actor;
    uint64_t until_ms;
};
constexpr int kSlots = 64;   // players (up to 4), their clones and enemies a plugin carries (NG3's tornadoes: up to 48)
Window windows[kSlots] = {};
}

void set(uintptr_t actor, int frames) {
    if (!actor) {
        return;
    }
    const uint64_t now = GetTickCount64();
    const uint64_t until = frames > 0 ? now + (uint64_t)frames * 1000 / 60 + 1 : 0;
    Window* free_slot = nullptr;
    for (Window& window : windows) {
        if (window.actor == actor) {
            window.until_ms = until;
            return;
        }
        if (!free_slot && (window.actor == 0 || window.until_ms <= now)) {
            free_slot = &window;
        }
    }
    if (free_slot && until) {
        *free_slot = {actor, until};
    }
}

bool active(uintptr_t actor) {
    if (!actor) {
        return false;
    }
    const uint64_t now = GetTickCount64();
    for (const Window& window : windows) {
        if (window.actor == actor && window.until_ms > now) {
            return true;
        }
    }
    return false;
}
}
