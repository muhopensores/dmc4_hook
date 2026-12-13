#include "PlayerExt.hpp"
#include "uPlayer.hpp"
#include "Rollback.hpp"
#include "PlayerTypes.hpp"
#include <cstddef>
#include <cstring>
#include <mutex>
#include <unordered_map>

#define naked __declspec(naked)

namespace player_ext {

static_assert(offsetof(DanteExt, jdc_flag) == kJdcFlag && offsetof(DanteExt, jdc_ready) == kJdcReady &&
              offsetof(DanteExt, jdc_pos) == kJdcPos && offsetof(DanteExt, jdc_hits_left) == kJdcHitsLeft &&
              offsetof(DanteExt, jdc_offset) == kJdcOffset, "DanteExt offsets");
static_assert(offsetof(UPlayerExt, tps) == kTps && offsetof(TpsAim, cam_ms) == 0x80 && offsetof(TpsAim, pad_93) == 0x93,
              "UPlayerExt offsets");

// the slots are the HOOK_* members of the SDK's player structs (sdk/uPlayer.hpp)
static_assert(kPlayerSlot == player_mod_bytes::kUPlayerExt && kDanteSlot == player_mod_bytes::kDanteExt &&
              kNeroSlot == player_mod_bytes::kNeroExt, "player_ext slots: the HOOK_ members in sdk/uPlayer.hpp");

bool hook_installed = false;
uintptr_t jmp_ret_setup = 0;
uintptr_t jmp_ret_dtor = 0;

namespace {

constexpr uintptr_t kPlayerId = 0x1494;   // uPlayer::mPlayerID: 0 Dante, 1 Nero

struct Blocks {
    UPlayerExt* player = nullptr;
    DanteExt* dante = nullptr;
    NeroExt* nero = nullptr;
};

std::mutex g_mutex;
std::unordered_map<uintptr_t, Blocks>& registry() { static std::unordered_map<uintptr_t, Blocks> m; return m; }

template <class T> T* fresh(T* p) {
    if (p) { *p = T{}; return p; }
    return new T{};
}

template <class T> inline T& slot(uintptr_t player, uintptr_t off) { return *reinterpret_cast<T*>(player + off); }

void save_blocks(std::vector<uint8_t>& out);
void load_blocks(const uint8_t* in, size_t bytes);
extern bool g_rollback_added;

void __stdcall on_setup(uintptr_t player) {
    if (!player) return;
    if (!g_rollback_added) {
        g_rollback_added = true;
        rollback::add("player_ext blocks", &save_blocks, &load_blocks);
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    Blocks& b = registry()[player];
    b.player = fresh(b.player);
    slot<UPlayerExt*>(player, kPlayerSlot) = b.player;
    // the character blocks live in uPlayerDante's / uPlayerNero's padding: a class on its own object (sdk/OwnObject: a
    // plain uPlayer plus its own blocks, Vergil in Dante's role) has no such member, and +0x14DF8 / +0xCD84 fall past its
    // end or inside its coat. Writing the pointer there corrupted whatever followed it: a co-op Dante's coat pin got a
    // heap pointer as its offset's z, and his coat tail was thrown tens of metres (the stretched bar, 2026-12-13)
    if (!player_types::has_base_object(player)) return;
    switch (slot<int32_t>(player, kPlayerId)) {
    case 0:
        b.dante = fresh(b.dante);
        slot<DanteExt*>(player, kDanteSlot) = b.dante;
        break;
    case 1:
        b.nero = fresh(b.nero);
        slot<NeroExt*>(player, kNeroSlot) = b.nero;
        break;
    default:
        break;
    }
}

void __stdcall on_destroy(uintptr_t player) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = registry().find(player);
    if (it == registry().end()) return;
    slot<UPlayerExt*>(player, kPlayerSlot) = nullptr;
    if (it->second.dante) slot<DanteExt*>(player, kDanteSlot) = nullptr;
    if (it->second.nero) slot<NeroExt*>(player, kNeroSlot) = nullptr;
    delete it->second.player;
    delete it->second.dante;
    delete it->second.nero;
    registry().erase(it);
}

const Blocks* find(uintptr_t player) {
    auto it = registry().find(player);
    return it == registry().end() ? nullptr : &it->second;
}

// Rollback netplay: the blocks are this DLL's, outside the game's heaps, so a rewind left them as the mispredicted frames
// had them (DanteJdc's cut, ThirdPersonAim's charge and turn state). Each block goes with the frames; a player whose
// blocks are gone (destroyed since) is skipped, one set up since keeps its fresh ones.
template <class T> void put_block(std::vector<uint8_t>& out, const T* b) {
    out.push_back(b ? 1 : 0);
    if (b) out.insert(out.end(), (const uint8_t*)b, (const uint8_t*)b + sizeof(T));
}
template <class T> bool take_block(const uint8_t*& at, const uint8_t* end, T* b) {
    if (at >= end) return false;
    const bool has = *at++ != 0;
    if (!has) return true;
    if ((size_t)(end - at) < sizeof(T)) return false;
    if (b) std::memcpy(b, at, sizeof(T));
    at += sizeof(T);
    return true;
}
void save_blocks(std::vector<uint8_t>& out) {
    std::lock_guard<std::mutex> lock(g_mutex);
    const uint32_t n = (uint32_t)registry().size();
    out.insert(out.end(), (const uint8_t*)&n, (const uint8_t*)&n + 4);
    for (const auto& [player, b] : registry()) {
        out.insert(out.end(), (const uint8_t*)&player, (const uint8_t*)&player + sizeof player);
        put_block(out, b.player);
        put_block(out, b.dante);
        put_block(out, b.nero);
    }
}
void load_blocks(const uint8_t* in, size_t bytes) {
    std::lock_guard<std::mutex> lock(g_mutex);
    const uint8_t* at = in;
    const uint8_t* end = in + bytes;
    if (bytes < 4) return;
    uint32_t n = 0;
    std::memcpy(&n, at, 4);
    at += 4;
    for (uint32_t i = 0; i < n && (size_t)(end - at) >= sizeof(uintptr_t); ++i) {
        uintptr_t player = 0;
        std::memcpy(&player, at, sizeof player);
        at += sizeof player;
        auto it = registry().find(player);
        Blocks* b = it == registry().end() ? nullptr : &it->second;
        if (!take_block(at, end, b ? b->player : (UPlayerExt*)nullptr) || !take_block(at, end, b ? b->dante : (DanteExt*)nullptr) ||
            !take_block(at, end, b ? b->nero : (NeroExt*)nullptr)) {
            return;
        }
    }
}
bool g_rollback_added = false;

} // namespace

UPlayerExt* player(uintptr_t p) {
    std::lock_guard<std::mutex> lock(g_mutex);
    const Blocks* b = find(p);
    return b ? b->player : nullptr;
}

DanteExt* dante(uintptr_t p) {
    std::lock_guard<std::mutex> lock(g_mutex);
    const Blocks* b = find(p);
    return b ? b->dante : nullptr;
}

NeroExt* nero(uintptr_t p) {
    std::lock_guard<std::mutex> lock(g_mutex);
    const Blocks* b = find(p);
    return b ? b->nero : nullptr;
}

naked void detour_setup() {
    __asm {
        pushad
        push ecx
        call on_setup               // __stdcall: pops its argument
        popad
        push ebp                    // the replaced bytes
        mov ebp, esp
        and esp, 0xFFFFFFF0
        jmp dword ptr [jmp_ret_setup]
    }
}

naked void detour_dtor() {
    __asm {
        pushad
        push ecx
        call on_destroy
        popad
        push ecx                    // the replaced bytes
        push ebx
        push ebp
        push esi
        mov esi, ecx
        jmp dword ptr [jmp_ret_dtor]
    }
}

} // namespace player_ext
