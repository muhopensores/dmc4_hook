#include "ResourceHooks.hpp"
#include "../utility/FunctionHook.hpp"
#include <Windows.h>
#include <spdlog/spdlog.h>
#include <cstring>
#include <memory>

namespace resource_hooks {
namespace {

constexpr uintptr_t kCreate = 0x008DF530;
const uint8_t kEntry[] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8};   // push ebp; mov ebp, esp; and esp, -8

constexpr int kMax = 8;
Before g_before[kMax] = {};
After g_after[kMax] = {};
volatile long g_before_count = 0;   // read by the detour: a slot is filled before the count covers it
volatile long g_after_count = 0;
uintptr_t g_original = 0;
std::unique_ptr<FunctionHook> g_hook;
int g_state = 0;   // 0 not tried, 1 in, -1 failed

void __stdcall run_before(uintptr_t* args)
{
    const long n = g_before_count;
    for (long i = 0; i < n; ++i) {
        g_before[i](args);
    }
}

void __stdcall run_after(uintptr_t resource)
{
    const long n = g_after_count;
    for (long i = 0; i < n; ++i) {
        g_after[i](resource);
    }
}

// The listeners around the original: eax (the sResource) is kept for the call, its result for the caller.
__declspec(naked) void detour()
{
    __asm {
        cmp dword ptr [g_before_count], 0
        je call_original
        pushad
        lea ecx, [esp + 36]           // pushad (32) + the return address: the DTI
        push ecx
        call run_before
        popad
    call_original:
        push dword ptr [esp + 0x0C]   // flags
        push dword ptr [esp + 0x0C]   // path
        push dword ptr [esp + 0x0C]   // DTI
        call dword ptr [g_original]   // eax = the sResource, as called; pops its three
        cmp dword ptr [g_after_count], 0
        je done
        pushad
        push eax
        call run_after
        popad
    done:
        ret 0x0C
    }
}

} // namespace

bool add_before(Before fn)
{
    if (!fn || g_before_count >= kMax) {
        return false;
    }
    g_before[g_before_count] = fn;
    InterlockedIncrement(&g_before_count);
    return true;
}

bool add_after(After fn)
{
    if (!fn || g_after_count >= kMax) {
        return false;
    }
    g_after[g_after_count] = fn;
    InterlockedIncrement(&g_after_count);
    return true;
}

bool install()
{
    if (g_state) {
        return g_state > 0;
    }
    g_state = -1;
    if (std::memcmp((const void*)kCreate, kEntry, sizeof kEntry) != 0) {
        spdlog::error("ResourceHooks: sResource::create ({:x}) is already hooked by something else", kCreate);
        return false;
    }
    g_hook = std::make_unique<FunctionHook>(kCreate, (uintptr_t)&detour);
    g_original = (uintptr_t)g_hook->get_original();
    if (!g_original || !g_hook->create()) {
        spdlog::error("ResourceHooks: failed to hook sResource::create ({:x})", kCreate);
        g_hook.reset();
        g_original = 0;
        return false;
    }
    g_state = 1;
    return true;
}

bool installed()
{
    return g_state > 0;
}

} // namespace resource_hooks
