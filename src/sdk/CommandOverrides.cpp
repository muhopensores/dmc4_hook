#include "CommandOverrides.hpp"
#include "PlayerClasses.hpp"
#include "../utility/FunctionHook.hpp"
#include <spdlog/spdlog.h>
#include <atomic>
#include <memory>
#include <vector>

#define naked __declspec(naked)

namespace command_overrides {
namespace {

// uPlayer::kCmdHead / kCmdData (16 bytes each)
struct CmdData {
    uint32_t type;        // 1 BTN, 2 LEVER, 3 TAME, 4 RENDA
    uint32_t button;
    uint16_t mode;
    uint16_t lever;       // LEVER: the direction; TAME: the frames to fill (checkCmdTame 0x805F60 `movzx eax, [esi+0Ah]`)
    int16_t timer;
    uint16_t pad;
};
struct CmdHead {
    uint16_t steps;
    uint16_t pad0;
    uint32_t condition;
    int16_t active;
    uint16_t pad1;
    const CmdData* data;
};
static_assert(sizeof(CmdData) == 16 && sizeof(CmdHead) == 16, "the game's layouts");
constexpr uint32_t kCmdTypeTame = 3;

const CmdHead* const kCommandTable = reinterpret_cast<const CmdHead*>(0xC3E328);   // uPlayer::commandTbl
// executeCommandCheck's loop top: `mov edx, [ebx+0Ch]; mov eax, ebx; add ebx, 10h` (8 bytes; ebx = the head, ebp =
// the command's index, esi = the player), then `cmp word ptr [eax], 0` at 0x80594D
constexpr uintptr_t kLoopTop = 0x805945;

struct Override {
    CmdHead head;
    std::vector<CmdData> data;
};
constexpr int kMaxCharacters = 64;
std::atomic<const CmdHead*> g_heads[kMaxCharacters][kCommands] = {};
std::atomic<bool> g_any{false};
std::vector<std::unique_ptr<Override>> g_kept;   // never freed: a player update may be reading one
std::unique_ptr<FunctionHook> g_hook;
uintptr_t g_return = 0;
int g_state = 0;   // 0 not tried, 1 in, -1 failed

const CmdHead* __stdcall head_for(uintptr_t player, int command, const CmdHead* game_head) {
    if (!g_any.load(std::memory_order_relaxed) || command < 0 || command >= kCommands) {
        return game_head;
    }
    const int character = player_classes::class_of(player);
    if (character < 0 || character >= kMaxCharacters) {
        return game_head;
    }
    const CmdHead* head = g_heads[character][command].load(std::memory_order_acquire);
    return head ? head : game_head;
}

// xmm0 stays 0 through the loop (the reset of a failed command writes it): set again after the C call
naked void detour() {
    __asm {
        push ebx
        push ebp
        push esi
        call head_for
        xorps xmm0, xmm0
        mov edx, [eax + 0Ch]
        add ebx, 10h
        jmp dword ptr [g_return]
    }
}

bool install() {
    if (g_state) {
        return g_state > 0;
    }
    auto hook = std::make_unique<FunctionHook>(kLoopTop, (void*)&detour);
    if (!hook->create()) {
        spdlog::error("CommandOverrides: no hook at {:x} (executeCommandCheck's loop)", kLoopTop);
        g_state = -1;
        return false;
    }
    g_return = kLoopTop + 8;
    g_hook = std::move(hook);
    g_state = 1;
    return true;
}

} // namespace

bool set_hold(int character, int command, int frames) {
    if (character < 0 || character >= kMaxCharacters || command < 0 || command >= kCommands || frames < 0 || frames > 0xFFFF) {
        return false;
    }
    if (!frames) {
        g_heads[character][command].store(nullptr, std::memory_order_release);
        return true;
    }
    if (!install()) {
        return false;
    }
    const CmdHead& game = kCommandTable[command];
    auto copy = std::make_unique<Override>();
    copy->head = game;
    copy->data.assign(game.data, game.data + game.steps);
    bool charge = false;
    for (CmdData& step : copy->data) {
        if (step.type == kCmdTypeTame) {
            step.lever = (uint16_t)frames;
            charge = true;
        }
    }
    if (!charge) {
        return false;
    }
    copy->head.data = copy->data.data();
    g_heads[character][command].store(&copy->head, std::memory_order_release);
    g_kept.push_back(std::move(copy));
    g_any.store(true, std::memory_order_relaxed);
    spdlog::info("CommandOverrides: character {}'s command {} charges in {} frames", character, command, frames);
    return true;
}

} // namespace command_overrides
