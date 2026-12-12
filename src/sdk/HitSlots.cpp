#include "HitSlots.hpp"
#include "OwnObject.hpp"
#include "PlayerClasses.hpp"
#include "uCollisionMgr.hpp"
#include "../utility/FunctionHook.hpp"
#include <spdlog/spdlog.h>
#include <cstddef>
#include <memory>

#undef naked
#define naked __declspec(naked)

namespace hit_slots {
namespace {

// uCollisionMgr::move's slot loop: the end test `cmp esi, 8 / jl 0x50CD5B` (5 bytes), esi = the next slot, edi = the
// manager; after it the loop leaves to 0x50CDC9. The loop has shifted both trigger masks by then, so slot 8's bit is
// bit 0 again when esi = 8.
constexpr uintptr_t kLoopEnd = 0x50CDC4;
constexpr uintptr_t kGetSequenceWork = 0x4A6CE0;   // uModel::getSequenceWork: eax = motion type, ecx = model; push index, page; retn 8
constexpr int kSeSlot = 8;
static_assert(offsetof(uCollisionMgr, mpSrcModel) == 0xE0, "uCollisionMgr::mpSrcModel");
static_assert(offsetof(uCollisionMgr, mMotType) == 0x298, "uCollisionMgr::mMotType");

uintptr_t g_loop_top = 0x50CD5B, g_loop_exit = 0x50CDC9;
std::unique_ptr<FunctionHook> g_hook;
int g_state = 0;   // 0 not tried, 1 in, -1 failed

uint16_t sequence_work(uintptr_t model, uint32_t motion_type, int index) {
    uint16_t work = 0;
    const uintptr_t fn = kGetSequenceWork;
    __asm {
        push index
        push 0
        mov eax, motion_type
        mov ecx, model
        call fn
        mov work, ax
    }
    return work;
}

// 1 = run slot 8 for this manager: an own object's (known by its class vtable before its fields are read), and the
// playing block names a row there
int __stdcall wants_se_slot(const uCollisionMgr* mgr) {
    const uintptr_t actor = reinterpret_cast<uintptr_t>(mgr->mpReportActor);
    if (!actor || player_classes::class_of(actor) < 0 || own_object::form(actor) < 0 || !mgr->mpSrcModel) {
        return 0;
    }
    return sequence_work(reinterpret_cast<uintptr_t>(mgr->mpSrcModel), mgr->mMotType, kSeSlot) != 0 ? 1 : 0;
}

naked void detour_loop_end() {
    __asm {
        cmp esi, 8
        jl next_slot
        jne done
        push edi
        call wants_se_slot
        test eax, eax
        jnz next_slot
    done:
        jmp dword ptr [g_loop_exit]
    next_slot:
        jmp dword ptr [g_loop_top]
    }
}

} // namespace

bool install() {
    if (g_state) {
        return g_state > 0;
    }
    auto hook = std::make_unique<FunctionHook>(kLoopEnd, (void*)&detour_loop_end);
    if (!hook->create()) {
        spdlog::error("HitSlots: no hook at {:x} (uCollisionMgr::move's slot loop)", kLoopEnd);
        g_state = -1;
        return false;
    }
    g_hook = std::move(hook);
    g_state = 1;
    spdlog::info("HitSlots: own objects run hit slot 8 (SE's)");
    return true;
}

} // namespace hit_slots
