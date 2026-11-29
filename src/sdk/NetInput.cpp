#include "NetInput.hpp"
#include "FrameHooks.hpp"
#include "Players.hpp"
#include "TestSwitch.hpp"
#include <cstdio>

namespace net_input {
namespace {

struct Key {
    const char* owner = nullptr;
    KeyFn sample = nullptr;
    int index = 0;
};
Key g_keys[32];
int g_key_count = 0;
AimFn g_aim = nullptr;
Record g_applied[kPlayers];   // each player's recorded values for the tick being simulated
int g_local = -1;             // this machine's player under netplay (the last capture's)

int control_of(uintptr_t player)
{
    const int i = player_info::index_of(player);
    return i >= 0 && i < kPlayers ? i : -1;
}

} // namespace

int add_key(const char* owner, KeyFn sample, int index)
{
    if (g_key_count >= 32 || !sample) {
        return -1;
    }
    g_keys[g_key_count] = Key{owner, sample, index};
    return g_key_count++;
}

bool held(uintptr_t player, int bit)
{
    if (bit < 0 || bit >= g_key_count) {
        return false;
    }
    if (frame_hooks::ticks_driven()) {
        const int c = control_of(player);
        return c >= 0 && (g_applied[c].keys >> bit & 1u) != 0;
    }
    return player_info::has_keyboard(player) && g_keys[bit].sample(g_keys[bit].index);
}

void set_aim_source(AimFn sample)
{
    g_aim = sample;
}

bool aim(uintptr_t player, Aim& out)
{
    if (!frame_hooks::ticks_driven()) {
        return false;
    }
    const int c = control_of(player);
    out = c >= 0 ? g_applied[c].aim : Aim{};
    return true;
}

bool devices(uintptr_t player)
{
    if (frame_hooks::ticks_driven()) {
        return g_local >= 0 && control_of(player) == g_local;
    }
    return player_info::has_keyboard(player);
}

void capture(int local_control, uintptr_t local_player, Record& out)
{
    g_local = local_control;
    out = Record{};
    for (int b = 0; b < g_key_count; ++b) {
        if (g_keys[b].sample(g_keys[b].index)) {
            out.keys |= 1u << b;
        }
    }
    // test switch DMC4_TEST_NET_KEYS=<hex bits>:<every>:<frames>: those keys held <frames> of every <every> captures, as
    // if this machine's player pressed them (the keys' bits: their add_key order, logged at the first capture)
    static unsigned test_bits = 0, test_every = 0, test_frames = 0, captures = 0;
    static bool parsed = false;
    if (!parsed) {
        parsed = true;
        if (const char* v = test_switch("DMC4_TEST_NET_KEYS")) {
            sscanf_s(v, "%x:%u:%u", &test_bits, &test_every, &test_frames);
            for (int b = 0; b < g_key_count; ++b) {
                std::printf("net_input: key bit %d = %s %d\n", b, g_keys[b].owner, g_keys[b].index);
            }
        }
    }
    if (test_every && captures++ % test_every < test_frames) {
        out.keys |= test_bits;
    }
    if (g_aim && local_player) {
        g_aim(local_player, out.aim);
    }
}

void apply(int control, const Record& in)
{
    if (control >= 0 && control < kPlayers) {
        g_applied[control] = in;
    }
}

} // namespace net_input
