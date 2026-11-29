#include "SessionSave.hpp"

#include "../../utility/FunctionHook.hpp"

#include <cstring>
#include <memory>

namespace session_save {
namespace {

constexpr uintptr_t kSave = 0x00E558C8;     // sSave::mpInstance
constexpr uintptr_t kBegin = 0x20, kEnd = 0x2D0;   // after cSystem, up to Nero's data (the reads the game makes in it)
constexpr size_t kBytes = kEnd - kBegin;
constexpr uintptr_t kGetData = 0x0049F8F0;  // sSave::getData: eax = the kSaveData out, edx = sSave, retn
// kButtonData::mActBtn: the pad buttons of each action, Dante's at +0x130 and Nero's at +0x218 (what
// uPlayer::getInterfaceBtnInfo 0x7A96D0 tests the pad against)
constexpr uintptr_t kDanteButtons = 0x130, kNeroButtons = 0x218;
constexpr int kActions = 17;

uint8_t g_own[kBytes];       // this machine's, while the host's is in place
uint8_t g_session[kBytes];   // the session's, while getData runs on this machine's own
bool g_borrowed = false;
std::unique_ptr<FunctionHook> g_hook;
uintptr_t g_original = 0;

uint8_t* block()
{
    const uintptr_t save = *(const uintptr_t*)kSave;
    return save ? (uint8_t*)(save + kBegin) : nullptr;
}

void __stdcall swap_for_save(int own)
{
    uint8_t* b = block();
    if (!b || !g_borrowed) {
        return;
    }
    if (own) {
        std::memcpy(g_session, b, kBytes);
        std::memcpy(b, g_own, kBytes);
    } else {
        std::memcpy(b, g_session, kBytes);
    }
}

__declspec(naked) void get_data_detour()
{
    __asm {
        pushad
        push 1
        call swap_for_save
        popad
        call dword ptr [g_original]
        pushad
        push 0
        call swap_for_save
        popad
        ret
    }
}

int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

} // namespace

bool install()
{
    if (g_hook) {
        return true;
    }
    g_hook = std::make_unique<FunctionHook>(kGetData, (uintptr_t)&get_data_detour);
    if (!g_hook->create()) {
        g_hook.reset();
        return false;
    }
    g_original = (uintptr_t)g_hook->get_original();
    return true;
}

std::string own_text()
{
    const uint8_t* b = g_borrowed ? g_own : block();
    if (!b) {
        return {};
    }
    static const char* d = "0123456789abcdef";
    std::string out;
    out.reserve(kBytes * 2);
    for (size_t i = 0; i < kBytes; ++i) {
        out += d[b[i] >> 4];
        out += d[b[i] & 15];
    }
    return out;
}

bool apply(const std::string& text)
{
    uint8_t* b = block();
    if (!b || text.size() != kBytes * 2) {
        return false;
    }
    uint8_t host[kBytes];
    for (size_t i = 0; i < kBytes; ++i) {
        const int hi = hex_digit(text[2 * i]), lo = hex_digit(text[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        host[i] = (uint8_t)(hi << 4 | lo);
    }
    if (!g_borrowed) {
        std::memcpy(g_own, b, kBytes);
        g_borrowed = true;
    }
    std::memcpy(b, host, kBytes);
    return true;
}

void restore()
{
    uint8_t* b = block();
    if (!g_borrowed) {
        return;
    }
    if (b) {
        std::memcpy(b, g_own, kBytes);
    }
    g_borrowed = false;
}

bool borrowed()
{
    return g_borrowed;
}

void sync_mediator()
{
    const uintptr_t save = *(const uintptr_t*)kSave;
    const uintptr_t mediator = *(const uintptr_t*)0x00E558B8;   // sMediator::mpInstance
    if (save && mediator) {
        *(uint32_t*)(mediator + 0x114) = *(const uint32_t*)(save + 0x20);   // orbCount, the save's red orbs
    }
}

uint32_t to_host_layout(uint32_t buttons, bool nero)
{
    const uint8_t* b = block();
    if (!g_borrowed || !b || !buttons) {
        return buttons;
    }
    const uintptr_t at = (nero ? kNeroButtons : kDanteButtons) - kBegin;
    const uint32_t* own = (const uint32_t*)(g_own + at);
    const uint32_t* host = (const uint32_t*)(b + at);
    uint32_t own_bound = 0, host_bound = 0, out = 0;
    for (int i = 0; i < kActions; ++i) {
        own_bound |= own[i];
        host_bound |= host[i];
        if (own[i] && (buttons & own[i]) == own[i]) {
            out |= host[i];
        }
    }
    return out | (buttons & ~own_bound & ~host_bound);
}

} // namespace session_save
