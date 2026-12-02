#include "Wind.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>

namespace wind {
namespace {
constexpr uintptr_t kDevil4Main = 0xE5574C;     // sDevil4Main::mpInstance, +0x68 mDeltaTime (60 fps frames)

std::mutex g_lock;
Global g_global;
std::atomic<float> g_time{ 0.0f };
} // namespace

void set_global(const Global& g) {
    std::lock_guard<std::mutex> lock(g_lock);
    g_global = g;
}

Global global() {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_global;
}

void tick() {
    const uintptr_t main = *reinterpret_cast<uintptr_t*>(kDevil4Main);
    const float frames = main ? std::clamp(*reinterpret_cast<float*>(main + 0x68), 0.0f, 4.0f) : 0.0f;
    g_time.store(g_time.load(std::memory_order_relaxed) + frames / 60.0f, std::memory_order_relaxed);
}

float time() { return g_time.load(std::memory_order_relaxed); }

glm::vec3 air(const glm::vec3& p) {
    const Global g = global();
    if (g.speed <= 0.0f) return glm::vec3(0.0f);
    const float yaw = glm::radians(g.yaw);
    const glm::vec2 dir(std::cos(yaw), std::sin(yaw));          // on the ground: game x, z
    // the Grass shader's gust: a wave travelling along the wind, 0..1 (grass.inc)
    const float phase = (glm::dot(glm::vec2(p.x, p.z), dir) - time() * g.travel) * (6.2831853f / std::max(g.wavelength, 1.0f));
    const float gust = 0.5f + 0.5f * std::sin(phase) * std::sin(phase * 0.37f + 1.3f);
    return glm::vec3(dir.x, 0.0f, dir.y) * (g.speed * (0.25f + 0.75f * gust));
}

} // namespace wind
