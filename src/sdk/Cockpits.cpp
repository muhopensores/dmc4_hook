#include "Cockpits.hpp"
#include "CharacterFiles.hpp"
#include "Devil4.hpp"
#include "Menus.hpp"
#include "PlayerClasses.hpp"
#include "PlayerTypes.hpp"
#include "../utility/Patch.hpp"
#include <spdlog/spdlog.h>
#include <cstring>
#include <string>
#include <vector>

namespace cockpits {

namespace {

// uCockpitDante's vtable (54 slots, shared by every Dante cockpit: player 1's from uCockpitMgr 0x507370, Coop's from
// 0x503210). Calling conventions (cockpit_dante.md 4): 0 deleting destructor thiscall(this, flags) retn 4; 6 move
// thiscall retn; 19 draw thiscall(this, cDraw*) retn 4; 25 / 45 / 46 / 47 / 49 thiscall(this, alpha) retn 4; 27
// thiscall(this, alpha, int) retn 8; 48 thiscall retn
constexpr uintptr_t kCockpitVtable = 0x00BC7448;
constexpr int kSlotDelete = 0, kSlotMove = 6, kSlotDraw = 19, kSlotHp = 25, kSlotDt = 27, kSlotStyle = 45,
              kSlotPandora = 46, kSlotGuard = 47, kSlotWeapons = 48, kSlotGoldOrb = 49;
constexpr int kSlotRank = 37;
// the lock-on reticle (uLockOnDante: a uDevilCock of its own, made by uCockpitMgr 0x507473; it has no player, it shows
// the game's player's target): its own vtable's draw slot wrapped, so `reticle` hides it while the game's player is a
// character that hides it (Nero-based characters' uLockOnCock 0xBDE4D0 isn't wrapped yet)
constexpr uintptr_t kReticleVtable = 0x00BDE470;
constexpr int kReticleSlotDraw = 9;   // uDevilCock::draw 0x532F50 (thiscall, cDraw*; retn 4)   // sub_5017E0: the style rank meter (D .. SSS) from sStylishCount, thiscall, no arguments

// the cockpit's show state (sub_4FEF60): +0x1D0 float frames left shown (120 on a change), +0x1D4 u8 shown, +0xEA u8
// alpha, +0x88 float fade frames (255 - 17 a frame after the hold)
constexpr uintptr_t kShowTimer = 0x1D0, kShown = 0x1D4, kAlpha = 0xEA, kFadeTimer = 0x88;

// A unit of its own, built like the cockpit's red-orb digits (uCockSuji, ctor 0x4FD6F0): UnitAllocator memory, the
// uDevilCock ctor, the digits' vtable (draw = uDevilCock::draw 0x532F50 -> transMain 0x532F80 over the prio-sorted
// mpDispSprMap; slot 0 = the deleting destructor 0x73FF20, which frees mpDispSprMap, calls delData (the layout, the
// cSprAnm with its texture, the sprite copies) and the memory; slot 13 (its reload of the digits' files) a no-op here)
constexpr uintptr_t kUnitAllocator = 0x00E1434C;   // vtbl +0x14 alloc(size, align)
constexpr uintptr_t kDevilCockCtor = 0x0085F6C0;   // edi = memory
constexpr uintptr_t kDigitsVtable = 0x00BC72B8;    // uCockSuji, 20 slots
constexpr int kUnitVtableSlots = 20, kUnitSlotReload = 13;
constexpr uint32_t kUnitSize = 0x54;               // as uCockSuji
constexpr uintptr_t kSprAnmLoad = 0x0045B3A0;      // esi = cSprAnm; push texture path, push anm path; retn 8
constexpr uintptr_t kResourceInstance = 0x00E552D0;   // sDevil4Resource*
constexpr uintptr_t kResourceCreate = 0x008DF530;     // eax = instance; push flags, path, DTI; retn 0Ch
constexpr uintptr_t kSprLayoutDti = 0x00E57D38;
constexpr uintptr_t kLoadResource = 0x00532E60;    // uDevilCock::loadResource (thiscall): sprite copies + prio sort
constexpr uintptr_t kTransBefore = 0x0085F960;     // uDevilCock::transBefore (thiscall): rotD += rotA
constexpr uintptr_t kDevilCockDraw = 0x00532F50;   // uDevilCock::draw (thiscall, cDraw*; retn 4)

struct Instance {
    uintptr_t cockpit = 0;
    uintptr_t player = 0;
    int character = -1;
    uint32_t hidden = 0;
    uintptr_t units[kMaxUnits] = {};
    int unit_count = 0;
};

struct Tick {
    int character;
    TickFn fn;
    void* user;
};

std::vector<Instance> g_instances;   // taken-over cockpits (a few at most)
std::vector<uintptr_t> g_plain;      // cockpits looked at and left alone, with the player they had
std::vector<uintptr_t> g_plain_player;
std::vector<Tick> g_ticks;
uintptr_t g_original[54] = {};
uintptr_t g_reticle_draw = 0;
uintptr_t g_unit_vtable[kUnitVtableSlots] = {};
std::vector<Patch::Ptr> g_patches;
int g_state = 0;   // 0 not yet, 1 in, -1 failed

template <typename T> T& at(uintptr_t base, uintptr_t offset) { return *reinterpret_cast<T*>(base + offset); }

Instance* find(uintptr_t cockpit) {
    for (Instance& instance : g_instances) {
        if (instance.cockpit == cockpit) return &instance;
    }
    return nullptr;
}

bool hidden(uintptr_t cockpit, uint32_t piece) {
    const Instance* instance = g_instances.empty() ? nullptr : find(cockpit);
    return instance && (instance->hidden & piece);
}

uint32_t piece_of(const std::string& name) {
    if (name == "hp") return kHp;
    if (name == "dt") return kDt;
    if (name == "style") return kStyle;
    if (name == "pandora") return kPandora;
    if (name == "guard") return kGuard;
    if (name == "weapons") return kWeapons;
    if (name == "goldorb") return kGoldOrb;
    if (name == "rank") return kRank;
    if (name == "reticle") return kReticle;
    return 0;
}

void __fastcall unit_reload_noop(uintptr_t, void*) {}

uintptr_t resource_create(uintptr_t dti, const char* path, uint32_t flags) {
    const uintptr_t resource_instance = *reinterpret_cast<const uintptr_t*>(kResourceInstance);
    uintptr_t resource = 0;
    if (!resource_instance) return 0;
    __asm {
        push flags
        push path
        push dti
        mov eax, resource_instance
        mov ecx, kResourceCreate
        call ecx
        mov resource, eax
    }
    return resource;
}

uintptr_t make_unit(const character_files::Files::CockpitUnit& files) {
    void* allocator = *reinterpret_cast<void**>(kUnitAllocator);
    if (!allocator) return 0;
    using AllocFn = void*(__fastcall*)(void* self, void* edx, uint32_t size, uint32_t align);
    const AllocFn alloc = reinterpret_cast<AllocFn>((*reinterpret_cast<uintptr_t**>(allocator))[5]);
    const uintptr_t unit = reinterpret_cast<uintptr_t>(alloc(allocator, nullptr, kUnitSize, 16));
    if (!unit) return 0;
    std::memset(reinterpret_cast<void*>(unit), 0, kUnitSize);
    __asm {
        push edi
        mov edi, unit
        mov eax, kDevilCockCtor
        call eax
        pop edi
    }
    at<uintptr_t>(unit, 0) = reinterpret_cast<uintptr_t>(g_unit_vtable);
    at<uint32_t>(unit, 0x2C) = 3;   // mStatus, as the digits' ctor sets it
    const uintptr_t sprite_anim = at<uintptr_t>(unit, 0x20);   // the cSprAnm the ctor made
    const char* anm_path = files.anm.c_str();
    const char* texture_path = files.texture.c_str();
    if (sprite_anim) {
        __asm {
            push esi
            mov esi, sprite_anim
            push texture_path
            push anm_path
            mov eax, kSprAnmLoad
            call eax
            pop esi
        }
    }
    at<uintptr_t>(unit, 0x18) = resource_create(kSprLayoutDti, files.layout.c_str(), 1);
    __asm {
        mov ecx, unit
        mov eax, kLoadResource
        call eax
    }
    // loadResource ends with setResourcePrio2(0x190), which gives every sprite prio 400: a unit of ours keeps its file's
    // draw order instead (a LOWER prio is drawn on top; at 400 Vergil's HP bars covered their frames' dividers)
    const uDevilCock* devil_cock = reinterpret_cast<const uDevilCock*>(unit);
    if (devil_cock->mpResource && devil_cock->mpResource->mpSprMap && devil_cock->mpData) {
        for (uint32_t index = 0; index < devil_cock->mpResource->mSprMapHead.sprNum; ++index) {
            devil_cock->mpData[index].prio = devil_cock->mpResource->mpSprMap[index].prio;
        }
    } else {
        spdlog::warn("Cockpits: the layout {} didn't load (unit drawn empty)", files.layout);
    }
    return unit;
}

void delete_unit(uintptr_t unit) {
    if (!unit) return;
    using DeleteFn = void*(__fastcall*)(uintptr_t self, void* edx, int flags);
    reinterpret_cast<DeleteFn>(g_unit_vtable[0])(unit, nullptr, 1);
}

void drop(uintptr_t cockpit) {
    for (size_t index = 0; index < g_instances.size(); ++index) {
        if (g_instances[index].cockpit != cockpit) continue;
        for (int unit_index = 0; unit_index < g_instances[index].unit_count; ++unit_index) {
            delete_unit(g_instances[index].units[unit_index]);
        }
        g_instances.erase(g_instances.begin() + index);
        break;
    }
    for (size_t index = 0; index < g_plain.size(); ++index) {
        if (g_plain[index] != cockpit) continue;
        g_plain.erase(g_plain.begin() + index);
        g_plain_player.erase(g_plain_player.begin() + index);
        break;
    }
}

// The cockpit's player now (its context: Coop swaps sMediator::mpPlayer around players 2-4's cockpits): take the cockpit
// over for a character with a <cockpit>, give it back when the player changes
void refresh(uintptr_t cockpit) {
    const uintptr_t player = reinterpret_cast<uintptr_t>(devil4_sdk::get_local_player());
    if (const Instance* instance = find(cockpit)) {
        if (instance->player == player) return;
    } else {
        for (size_t index = 0; index < g_plain.size(); ++index) {
            if (g_plain[index] == cockpit && g_plain_player[index] == player) return;
        }
    }
    drop(cockpit);
    const character_files::Files* files = player ? player_classes::files_of(player) : nullptr;
    if (!files || !files->cockpit.present) {
        g_plain.push_back(cockpit);
        g_plain_player.push_back(player);
        return;
    }
    Instance instance;
    instance.cockpit = cockpit;
    instance.player = player;
    instance.character = player_types::of(player);
    for (const std::string& name : files->cockpit.hide) {
        const uint32_t piece = piece_of(name);
        if (!piece) spdlog::warn("Cockpits: unknown piece \"{}\" in hide= (hp dt style pandora guard weapons goldorb rank reticle)", name);
        instance.hidden |= piece;
    }
    for (const auto& unit_files : files->cockpit.units) {
        if (instance.unit_count >= kMaxUnits) break;
        if (const uintptr_t unit = make_unit(unit_files)) instance.units[instance.unit_count++] = unit;
    }
    spdlog::info("Cockpits: cockpit {:#x} shows character {} ({} unit(s), hidden pieces {:#x})", cockpit, instance.character,
                 instance.unit_count, instance.hidden);
    g_instances.push_back(instance);
}

using MoveFn = void(__fastcall*)(uintptr_t, void*);
using AlphaFn = void(__fastcall*)(uintptr_t, void*, int);
using DtFn = void(__fastcall*)(uintptr_t, void*, int, int);
using DrawFn = int(__fastcall*)(uintptr_t, void*, uintptr_t);
using DeleteFn = void*(__fastcall*)(uintptr_t, void*, int);

void* __fastcall cockpit_delete(uintptr_t cockpit, void*, int flags) {
    drop(cockpit);
    return reinterpret_cast<DeleteFn>(g_original[kSlotDelete])(cockpit, nullptr, flags);
}

void __fastcall cockpit_move(uintptr_t cockpit, void*) {
    refresh(cockpit);
    reinterpret_cast<MoveFn>(g_original[kSlotMove])(cockpit, nullptr);
    Instance* instance = find(cockpit);
    if (!instance) return;
    for (int unit_index = 0; unit_index < instance->unit_count; ++unit_index) {
        const uintptr_t unit = instance->units[unit_index];
        __asm {
            mov ecx, unit
            mov eax, kTransBefore
            call eax
        }
    }
    for (const Tick& tick : g_ticks) {
        if (tick.character == instance->character && tick.fn) {
            tick.fn(instance->player, cockpit, at<uint8_t>(cockpit, kShown) == 1, at<uint8_t>(cockpit, kAlpha), tick.user);
        }
    }
}

int __fastcall cockpit_draw(uintptr_t cockpit, void*, uintptr_t draw) {
    const Instance* instance = g_instances.empty() ? nullptr : find(cockpit);
    // a character's own units are drawn over the pause menu (the game's HUD lies dimmed under it): nothing of it while paused
    if (instance && devil4_sdk::is_paused()) return 0;
    const int result = reinterpret_cast<DrawFn>(g_original[kSlotDraw])(cockpit, nullptr, draw);
    if (instance) {
        for (int unit_index = 0; unit_index < instance->unit_count; ++unit_index) {
            const uintptr_t unit = instance->units[unit_index];
            __asm {
                push draw
                mov ecx, unit
                mov eax, kDevilCockDraw
                call eax
            }
        }
    }
    return result;
}

void __fastcall cockpit_hp(uintptr_t cockpit, void*, int alpha) {
    if (!hidden(cockpit, kHp)) reinterpret_cast<AlphaFn>(g_original[kSlotHp])(cockpit, nullptr, alpha);
}
void __fastcall cockpit_dt(uintptr_t cockpit, void*, int alpha, int extra) {
    if (!hidden(cockpit, kDt)) reinterpret_cast<DtFn>(g_original[kSlotDt])(cockpit, nullptr, alpha, extra);
}
void __fastcall cockpit_style(uintptr_t cockpit, void*, int alpha) {
    if (!hidden(cockpit, kStyle)) reinterpret_cast<AlphaFn>(g_original[kSlotStyle])(cockpit, nullptr, alpha);
}
void __fastcall cockpit_pandora(uintptr_t cockpit, void*, int alpha) {
    if (!hidden(cockpit, kPandora)) reinterpret_cast<AlphaFn>(g_original[kSlotPandora])(cockpit, nullptr, alpha);
}
void __fastcall cockpit_guard(uintptr_t cockpit, void*, int alpha) {
    if (!hidden(cockpit, kGuard)) reinterpret_cast<AlphaFn>(g_original[kSlotGuard])(cockpit, nullptr, alpha);
}
void __fastcall cockpit_weapons(uintptr_t cockpit, void*) {
    if (!hidden(cockpit, kWeapons)) reinterpret_cast<MoveFn>(g_original[kSlotWeapons])(cockpit, nullptr);
}
int __fastcall reticle_draw(uintptr_t reticle, void*, uintptr_t draw) {
    const uintptr_t player = reinterpret_cast<uintptr_t>(devil4_sdk::get_local_player());
    for (const Instance& instance : g_instances) {
        if (player && instance.player == player && (instance.hidden & kReticle)) return 0;
    }
    return reinterpret_cast<DrawFn>(g_reticle_draw)(reticle, nullptr, draw);
}
void __fastcall cockpit_rank(uintptr_t cockpit, void*) {
    if (!hidden(cockpit, kRank)) reinterpret_cast<MoveFn>(g_original[kSlotRank])(cockpit, nullptr);
}
void __fastcall cockpit_gold_orb(uintptr_t cockpit, void*, int alpha) {
    if (!hidden(cockpit, kGoldOrb)) reinterpret_cast<AlphaFn>(g_original[kSlotGoldOrb])(cockpit, nullptr, alpha);
}

Patch::Ptr slot_patch(uintptr_t slot_address, uintptr_t function) {
    std::vector<int16_t> bytes;
    for (int byte_index = 0; byte_index < 4; ++byte_index) bytes.push_back((int16_t)((function >> (8 * byte_index)) & 0xFF));
    return Patch::create(slot_address, bytes, true);
}

const uDevilCock* unit_of(uintptr_t cockpit, int unit) {
    if (unit == 0) return find(cockpit) ? reinterpret_cast<const uDevilCock*>(cockpit) : nullptr;
    const Instance* instance = find(cockpit);
    if (!instance || unit < 1 || unit > instance->unit_count) return nullptr;
    return reinterpret_cast<const uDevilCock*>(instance->units[unit - 1]);
}

} // namespace

bool install() {
    if (g_state != 0) return g_state == 1;
    std::memcpy(g_unit_vtable, reinterpret_cast<const void*>(kDigitsVtable), sizeof(g_unit_vtable));
    g_unit_vtable[kUnitSlotReload] = reinterpret_cast<uintptr_t>(&unit_reload_noop);
    const struct { int slot; uintptr_t function; } wraps[] = {
        {kSlotDelete, (uintptr_t)&cockpit_delete}, {kSlotMove, (uintptr_t)&cockpit_move},
        {kSlotDraw, (uintptr_t)&cockpit_draw},     {kSlotHp, (uintptr_t)&cockpit_hp},
        {kSlotDt, (uintptr_t)&cockpit_dt},         {kSlotStyle, (uintptr_t)&cockpit_style},
        {kSlotPandora, (uintptr_t)&cockpit_pandora}, {kSlotGuard, (uintptr_t)&cockpit_guard},
        {kSlotWeapons, (uintptr_t)&cockpit_weapons}, {kSlotGoldOrb, (uintptr_t)&cockpit_gold_orb},
        {kSlotRank, (uintptr_t)&cockpit_rank},
    };
    for (const auto& wrap : wraps) {
        const uintptr_t slot_address = kCockpitVtable + wrap.slot * 4;
        g_original[wrap.slot] = *reinterpret_cast<const uintptr_t*>(slot_address);   // OwnObject's guards on 46-48 chain
        g_patches.push_back(slot_patch(slot_address, wrap.function));
    }
    const uintptr_t reticle_slot = kReticleVtable + kReticleSlotDraw * 4;
    g_reticle_draw = *reinterpret_cast<const uintptr_t*>(reticle_slot);
    g_patches.push_back(slot_patch(reticle_slot, (uintptr_t)&reticle_draw));
    spdlog::info("Cockpits: Dante's cockpit slots wrapped (characters with a <cockpit> get their own HUD)");
    g_state = 1;
    return true;
}

void set_tick(int character, TickFn fn, void* user) {
    for (Tick& tick : g_ticks) {
        if (tick.character == character) { tick.fn = fn; tick.user = user; return; }
    }
    g_ticks.push_back({character, fn, user});
}

uintptr_t of_player(uintptr_t player) {
    for (const Instance& instance : g_instances) {
        if (instance.player == player) return instance.cockpit;
    }
    return 0;
}

sprMap* sprite(uintptr_t cockpit, int unit, int index) {
    const uDevilCock* devil_cock = unit_of(cockpit, unit);
    if (!devil_cock || !devil_cock->mpResource || !devil_cock->mpData || index < 0 ||
        (uint32_t)index >= devil_cock->mpResource->mSprMapHead.sprNum) {
        return nullptr;
    }
    return &devil_cock->mpData[index];
}

int sprite_count(uintptr_t cockpit, int unit) {
    const uDevilCock* devil_cock = unit_of(cockpit, unit);
    return devil_cock && devil_cock->mpResource && devil_cock->mpData ? (int)devil_cock->mpResource->mSprMapHead.sprNum : 0;
}

ANM_SPRITE* frame_part(uintptr_t cockpit, int unit, int frame, int part) {
    const uDevilCock* devil_cock = unit_of(cockpit, unit);
    const cSprAnm* sprite_anim = devil_cock ? devil_cock->mpSprAnm : nullptr;
    if (!sprite_anim) return nullptr;
    const cAnmSprData& data = sprite_anim->mAnmSprData;
    if (!data.mpAnmHead || !data.mppAnmSprList || !data.mpPartsNumList || frame < 0 ||
        frame >= data.mpAnmHead->m_numSpriteGroup || part < 0 || (uint32_t)part >= data.mpPartsNumList[frame]) {
        return nullptr;
    }
    return data.mppAnmSprList[frame] + part;
}

int frame_part_count(uintptr_t cockpit, int unit, int frame) {
    const uDevilCock* devil_cock = unit_of(cockpit, unit);
    const cSprAnm* sprite_anim = devil_cock ? devil_cock->mpSprAnm : nullptr;
    if (!sprite_anim) return 0;
    const cAnmSprData& data = sprite_anim->mAnmSprData;
    if (!data.mpAnmHead || !data.mpPartsNumList || frame < 0 || frame >= data.mpAnmHead->m_numSpriteGroup) return 0;
    return (int)data.mpPartsNumList[frame];
}

void keep_shown(uintptr_t cockpit) {
    if (!find(cockpit)) return;
    at<float>(cockpit, kShowTimer) = 120.0f;
    at<uint8_t>(cockpit, kShown) = 1;
    at<uint8_t>(cockpit, kAlpha) = 255;
    at<float>(cockpit, kFadeTimer) = 0.0f;
}

} // namespace cockpits
