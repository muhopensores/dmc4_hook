#include "VibrationFix.hpp"
#include <windows.h>
#include <cstdio>
#include <cstdint>

uintptr_t VibrationFix::jmp_ret = NULL;

namespace {

// A clamped fade names its callers once per chain in dmc4_hook_vibration_log.txt (the game folder): the code addresses
// on the stack (the game's, or module+offset for a DLL), so the request with the bad time can be found (2026-12-19:
// a rumble with no time crashed the game while Ryu's shurikens hit cloaked Mephistos; the source isn't known yet).
constexpr int kStackWords = 96;
constexpr int kChainLength = 8;
constexpr int kChainsKept = 64;
uint32_t g_logged[kChainsKept];
int g_logged_count = 0;

bool code_module(uint32_t address, HMODULE* module_out) {
    HMODULE module = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(static_cast<uintptr_t>(address)), &module) || !module)
        return false;
    MEMORY_BASIC_INFORMATION memory{};
    if (!VirtualQuery(reinterpret_cast<void*>(static_cast<uintptr_t>(address)), &memory, sizeof memory)) return false;
    const DWORD executable = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if (!(memory.Protect & executable)) return false;
    *module_out = module;
    return true;
}

void __stdcall log_short_fade(const uint32_t* stack, int32_t milliseconds) {
    uint32_t chain[kChainLength];
    HMODULE modules[kChainLength];
    int found = 0;
    for (int word = 0; word < kStackWords && found < kChainLength; ++word) {
        HMODULE module = nullptr;
        if (code_module(stack[word], &module)) {
            chain[found] = stack[word];
            modules[found] = module;
            ++found;
        }
    }
    uint32_t key = 2166136261u;
    for (int index = 0; index < found; ++index) key = (key ^ chain[index]) * 16777619u;
    for (int index = 0; index < g_logged_count; ++index)
        if (g_logged[index] == key) return;
    if (g_logged_count < kChainsKept) g_logged[g_logged_count++] = key;
    FILE* file = nullptr;
    if (fopen_s(&file, "dmc4_hook_vibration_log.txt", "a") != 0 || !file) return;
    SYSTEMTIME now{};
    GetLocalTime(&now);
    fprintf(file, "%04d-%02d-%02d %02d:%02d:%02d rumble fade of %d ms held at 1, callers:", now.wYear, now.wMonth, now.wDay,
            now.wHour, now.wMinute, now.wSecond, milliseconds);
    const HMODULE game = GetModuleHandleA(nullptr);
    for (int index = 0; index < found; ++index) {
        if (modules[index] == game) {
            fprintf(file, " %08X", chain[index]);
        } else {
            char name[MAX_PATH] = {};
            GetModuleFileNameA(modules[index], name, MAX_PATH);
            const char* base = name;
            for (const char* cursor = name; *cursor; ++cursor)
                if (*cursor == '\\' || *cursor == '/') base = cursor + 1;
            fprintf(file, " %s+%X", base, chain[index] - static_cast<uint32_t>(reinterpret_cast<uintptr_t>(modules[index])));
        }
    }
    fprintf(file, "\n");
    fclose(file);
}

} // namespace

// 0x4861D3: cvttss2si eax, xmm0 (the fade's milliseconds); mov [ecx+8], eax (its time left); the change over it is
// divided by [ecx+8] at 0x4861E8
naked void vibration_fade_detour() {
    _asm {
        cvttss2si eax, xmm0
        cmp eax, 1
        jge store
        pushad
        pushfd
        push eax                // the milliseconds it came to
        lea edx, [esp + 40]     // the stack as the fade saw it (past the pushes)
        push edx
        call log_short_fade
        popfd
        popad
        mov eax, 1
    store:
        mov [ecx+8], eax
        jmp [VibrationFix::jmp_ret]
    }
}

std::optional<std::string> VibrationFix::on_initialize() {
    if (!install_hook_absolute(0x4861D3, hook, &vibration_fade_detour, &jmp_ret, 7)) {
        spdlog::error("Failed to init VibrationFix\n");
        return "Failed to init VibrationFix";
    }
    return Mod::on_initialize();
}
