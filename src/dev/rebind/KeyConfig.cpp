// KeyConfig: the game's key-config screens with a page per character (Vibed/Rebinding/README.md R3; hook sites
// Vibed/RE/key_config_hooks.md, screens Vibed/RE/key_config.md).
//
// Nero's and Dante's pages are the game's own code. A page of another registered character (SE Vergil) is built as its
// base's screen with a row table of ours: the base's rows without the slots its character file marks unused, then its
// actions (sdk/Bindings R2). Our frame table in the screen's +0x6C marks such a page. A page longer than the screen's
// arrays (keyboard 25 rows, pad 15) scrolls through them as a window: the page keeps every row's value, the screen holds
// rows [base, base + window), re-centred on the visible rows before each moveCursor (whose one-row scroll then always
// has room), and the scroll bar is set from the whole page. A stock row the character file renames (<slot index
// label>) is drawn as text like an action row. Its rows are read from / written to sdk/Bindings (the character's own set, saved to
// dmc4_hook_bindings.ini), with our duplicate rule, Default and capture (chords for actions: a button pressed while
// buttons of the page's game actions are held binds "those actions + it"; a modifier pressed alone binds itself on its
// release); its action rows are labelled in the label font, and the character row reads its name. The hub's character
// row cycles Nero -> Dante -> every other registered character.
#include "KeyConfig.hpp"
#include "../../sdk/Bindings.hpp"
#include "../../sdk/CharacterFiles.hpp"
#include "../../sdk/Devil4.hpp"
#include "../../sdk/Menus.hpp"
#include "../../sdk/Pad.hpp"
#include "../../sdk/PlayerTypes.hpp"
#include "../../utility/FunctionHook.hpp"
#include "../../utility/Patch.hpp"
#include <spdlog/spdlog.h>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#undef naked
#define naked __declspec(naked)

namespace key_config {
namespace {

template <typename T> T& at(uintptr_t p, uintptr_t off) { return *reinterpret_cast<T*>(p + off); }

static_assert(offsetof(sKeyboard, mState) == 0x120 && offsetof(sKeyboard, mState.trg) == 0x160);
constexpr uintptr_t kKeyboard = 0xE559C0, kPad = 0xE559C4;   // sKeyboard / sDevil4Pad::mpInstance

// ---- the screens' fields (key_config_hooks.md 2) ----
struct Screen {
    bool keys;              // uOptionConfigKey, else uOptionConfigPad
    uintptr_t count;        // mActIdTblNum
    uintptr_t values;       // mKeyTbl / mBtnTbl
    uintptr_t glyphs;       // mIconFontIdTbl (K: font ids) / mIconSprIdTbl (P: frames)
    uintptr_t mode;         // mMode
    int capacity;           // rows the object holds
    int label_sprite;       // sprite of visible row 0's label
    int glyph_sprite;       // P: sprite of visible row 0's glyph (K: font 30 + r)
    int switch_sprite;      // the character row
    int switch_desc_font;   // its description for Dante's page
};
constexpr Screen kKey{true, 0x144, 0x7C, 0xE0, 0x148, 25, 8, -1, 15, 20};
constexpr Screen kPadScreen{false, 0xF4, 0x7C, 0xB8, 0xF8, 15, 15, 8, 22, 18};
constexpr uintptr_t kNowChar = 0x74, kTopId = 0x78, kFrameTbl = 0x6C, kCursor = 0x40;
constexpr int kVisible = 7, kActionFrame = 18;

// ---- the stock rows (by label frame) and their binding slots ----
const int kDanteFrames[] = {2, 3, 4, 8, 13, 5, 14, 15, 1, 16, 17, 9, 11, 12, 10, 19, 20, 21, 22, 23, 24, 25, 26};
const int kNeroFrames[] = {2, 3, 4, 6, 13, 5, 7, 1, 16, 17, 19, 20, 21, 22, 23, 24, 25, 26};
int key_slot(int frame) { return frame <= 15 ? frame - 1 : frame == 16 ? 23 : frame == 17 ? 24 : frame - 4; }
int pad_slot(int frame) { return frame <= 15 ? frame - 1 : frame == 16 ? 15 : 16; }
bool on_pad(int frame) { return frame <= 17; }
// a slot's game action as an interface bit (for chords): melee gun jump taunt lockon target dt change_melee change_gun
// style grab; 0 = none
uint32_t key_slot_bit(int s) {
    switch (s) {
    case 0: return 0x8; case 1: return 0x1; case 2: return 0x2; case 3: return 0x4; case 4: return 0x10;
    case 5: return 0x400; case 7: return 0x200; case 12: return 0x40; case 13: return 0x100; case 14: return 0x80;
    case 23: return 0x20; default: return 0;
    }
}
uint32_t pad_slot_bit(int s) { return s == 15 ? 0x20 : s == 16 ? 0 : key_slot_bit(s); }

struct Row {
    int frame;    // label frame (kActionFrame for an action)
    int slot;     // stock: the binding slot; action: its index
    bool action;
    std::string label;   // a stock row the character file renames (else the game's art); actions: unused
};
struct Page {
    int character = -1;
    std::vector<Row> rows;
    std::vector<uint32_t> with;     // per row (actions): the held game actions
    std::vector<uint32_t> values;   // per row: its binding (pad mask / VK code); the screen holds a window of them
    std::vector<uint32_t> filled_values, filled_with;   // both as the page was filled (opened, or after Default)
    int base = 0;                   // the page row in the screen's array slot 0
    int window = 0;                 // rows in the screen's arrays (its count): at most its capacity
    int frames[25] = {};            // the window's label frames (the marker in +0x6C)
};
Page g_key_page, g_pad_page;   // our pages (one screen of each kind at a time); frames = the marker in +0x6C
int g_page = player_types::kNero;   // the page the hub opens next / shows

bool own_page(int character) { return character != player_types::kNero && character != player_types::kDante; }

Page* page_of(uintptr_t screen, bool keys) {
    Page& p = keys ? g_key_page : g_pad_page;
    return screen && at<int*>(screen, kFrameTbl) == p.frames ? &p : nullptr;
}

const Screen& screen_kind(bool keys) { return keys ? kKey : kPadScreen; }

void build(Page& p, int character, bool keys) {
    p = Page{};
    p.character = character;
    const int capacity = keys ? kKey.capacity : kPadScreen.capacity;
    const bool nero = player_types::is_nero_base(player_types::base(character));
    const int* frames = nero ? kNeroFrames : kDanteFrames;
    const int n = nero ? (int)(sizeof kNeroFrames / sizeof *kNeroFrames) : (int)(sizeof kDanteFrames / sizeof *kDanteFrames);
    character_files::Files f;   // its unused slots (the defaults in sdk/Bindings drop them too)
    character_files::load(player_types::name(character), player_types::base(character), f);
    for (int i = 0; i < n; ++i) {
        if (!keys && !on_pad(frames[i])) continue;
        const int slot = keys ? key_slot(frames[i]) : pad_slot(frames[i]);
        bool unused = false;
        for (const int u : f.buttons_unused) unused = unused || u == slot;
        if (unused) continue;
        std::string label;
        for (const character_files::Files::SlotLabel& l : f.button_labels)
            if (l.slot == slot) label = l.label;
        p.rows.push_back({frames[i], slot, false, label});
    }
    const int actions = bindings::action_count(character);
    for (int i = 0; i < actions; ++i)
        if (bindings::action(character, i)->bindable) p.rows.push_back({kActionFrame, i, true, {}});
    p.with.assign(p.rows.size(), 0);
    p.values.assign(p.rows.size(), 0);
    for (size_t r = 0; r < p.rows.size(); ++r)
        if (p.rows[r].action) p.with[r] = bindings::action(character, p.rows[r].slot)->with;
    p.window = (int)p.rows.size() < capacity ? (int)p.rows.size() : capacity;
    for (int i = 0; i < p.window; ++i) p.frames[i] = p.rows[i].frame;
}

uint32_t key_glyph(uint32_t vk) {   // getKeyFontId 0x793DB0: ecx = VK -> eax (clobbers edx)
    uint32_t r;
    __asm {
        mov ecx, vk
        mov eax, 0x793DB0
        call eax
        mov r, eax
    }
    return r;
}
uint32_t pad_glyph(uint32_t mask) {   // getButtonSprId 0x796350: ecx = mask -> eax; bit 0x1 is the callers' (57)
    if (mask & 1) return 57;
    uint32_t r;
    __asm {
        mov ecx, mask
        mov eax, 0x796350
        call eax
        mov r, eax
    }
    return r;
}

// ---- the window: the screen's arrays <-> the page's rows ----
uint32_t glyph_of(bool keys, uint32_t v) { return keys ? key_glyph(v) : pad_glyph(v); }
void pull(Page& p, uintptr_t screen, bool keys) {   // the screen's values (the game's capture writes them) into the page
    const Screen& s = screen_kind(keys);
    for (int i = 0; i < p.window; ++i) p.values[p.base + i] = at<uint32_t>(screen, s.values + 4 * i);
}
void push(Page& p, uintptr_t screen, bool keys) {   // the page's rows from base into the screen's arrays
    const Screen& s = screen_kind(keys);
    for (int i = 0; i < p.window; ++i) {
        const uint32_t v = p.values[p.base + i];
        at<uint32_t>(screen, s.values + 4 * i) = v;
        at<uint32_t>(screen, s.glyphs + 4 * i) = glyph_of(keys, v);
        p.frames[i] = p.rows[p.base + i].frame;
    }
}

// ---- ctor: the row table and count of our page ----
void __stdcall after_ctor(uintptr_t screen, int keys) {
    if (!own_page(g_page)) return;
    Page& p = keys ? g_key_page : g_pad_page;
    build(p, g_page, keys != 0);
    const Screen& s = keys ? kKey : kPadScreen;
    at<uint32_t>(screen, s.count) = (uint32_t)p.window;
    at<int*>(screen, kFrameTbl) = p.frames;
    for (int i = 0; i < s.capacity; ++i) at<int32_t>(screen, s.values + 4 * i) = -1;
}
naked void ctor_key() {   // at the ctor calls: eax = char, esi = memory, [esp + 4] = mode; returns eax, ret 4
    __asm {
        push dword ptr [esp + 4]
        mov ecx, 0x7917E0
        call ecx
        push eax
        push 1
        push eax
        call after_ctor
        pop eax
        ret 4
    }
}
naked void ctor_pad() {
    __asm {
        push dword ptr [esp + 4]
        mov ecx, 0x794220
        call ecx
        push eax
        push 0
        push eax
        call after_ctor
        pop eax
        ret 4
    }
}

// ---- init's row fill ----
bool __stdcall fill(uintptr_t screen, int keys) {
    Page* p = page_of(screen, keys != 0);
    if (!p) return false;
    const bindings::Set* set = bindings::of_character(p->character);
    for (size_t r = 0; r < p->rows.size(); ++r) {
        const Row& row = p->rows[r];
        uint32_t v = 0;
        if (row.action) {
            const bindings::Action* a = bindings::action(p->character, row.slot);
            v = a ? (keys ? a->key : a->pad) : 0;
            p->with[r] = a ? a->with : 0;
        } else if (set) {
            v = keys ? set->keys[row.slot] : set->pad[row.slot];
        }
        p->values[r] = v;
    }
    p->filled_values = p->values;
    p->filled_with = p->with;
    push(*p, screen, keys != 0);
    return true;
}
uintptr_t g_setup_key_nero = 0x7936C0, g_setup_key_dante = 0x7939D0, g_setup_pad_nero = 0x795F00,
          g_setup_pad_dante = 0x7960C0;
naked void fill_key_nero() {   // edi = K
    __asm {
        push 1
        push edi
        call fill
        test al, al
        jnz done
        jmp dword ptr [g_setup_key_nero]
    done:
        ret
    }
}
naked void fill_key_dante() {
    __asm {
        push 1
        push edi
        call fill
        test al, al
        jnz done
        jmp dword ptr [g_setup_key_dante]
    done:
        ret
    }
}
naked void fill_pad_nero() {   // esi = P
    __asm {
        push 0
        push esi
        call fill
        test al, al
        jnz done
        jmp dword ptr [g_setup_pad_nero]
    done:
        ret
    }
}
naked void fill_pad_dante() {
    __asm {
        push 0
        push esi
        call fill
        test al, al
        jnz done
        jmp dword ptr [g_setup_pad_dante]
    done:
        ret
    }
}

// ---- write-back (setActionButton, stdcall(this)) ----
using WriteFn = void(__stdcall*)(uintptr_t);
WriteFn g_write_key = nullptr, g_write_pad = nullptr;
bool write(uintptr_t screen, bool keys) {
    Page* p = page_of(screen, keys);
    if (!p) return false;
    pull(*p, screen, keys);
    bindings::Set* set = bindings::of_character(p->character);
    for (size_t r = 0; r < p->rows.size(); ++r) {
        const Row& row = p->rows[r];
        const uint32_t v = p->values[r];
        if (row.action) {
            const bindings::Action* a = bindings::action(p->character, row.slot);
            if (a) bindings::set_action(p->character, row.slot, keys ? a->pad : v, keys ? v : a->key, p->with[r]);
        } else if (set) {
            (keys ? set->keys : set->pad)[row.slot] = v;
        }
    }
    bindings::save();
    return true;
}
void __stdcall write_key(uintptr_t screen) {
    if (!write(screen, true)) g_write_key(screen);
}
void __stdcall write_pad(uintptr_t screen) {
    if (!write(screen, false)) g_write_pad(screen);
}

// ---- duplicates (checkButtonConflict, ecx = this -> al) ----
using ConflictFn = bool(__fastcall*)(uintptr_t, void*);
ConflictFn g_conflict_key = nullptr, g_conflict_pad = nullptr;
bool conflict(Page& p, uintptr_t screen, bool keys) {
    pull(p, screen, keys);
    // nothing changed: always free to leave (a clash that was there before, e.g. from an edited file, mustn't lock the
    // player in the page)
    if (p.values == p.filled_values && p.with == p.filled_with) return false;
    // two rows clash when they'd fire together: equal values, both plain or both the same chord (a chord on a game
    // action's button is meant to share it); unbound rows never clash
    for (size_t i = 0; i < p.rows.size(); ++i) {
        const uint32_t a = p.values[i];
        if (!a) continue;
        for (size_t j = i + 1; j < p.rows.size(); ++j) {
            if (p.values[j] != a) continue;
            const uint32_t wa = p.rows[i].action ? p.with[i] : 0, wb = p.rows[j].action ? p.with[j] : 0;
            if (wa == wb) return true;
        }
    }
    return false;
}
bool __fastcall conflict_key(uintptr_t screen, void*) {
    Page* p = page_of(screen, true);
    return p ? conflict(*p, screen, true) : g_conflict_key(screen, nullptr);
}
bool __fastcall conflict_pad(uintptr_t screen, void*) {
    Page* p = page_of(screen, false);
    return p ? conflict(*p, screen, false) : g_conflict_pad(screen, nullptr);
}

// ---- Default (the reset calls in main mode 8; eax = sSave, K in esi / P in ebp; init follows) ----
bool __stdcall reset(uintptr_t screen, int keys) {
    Page* p = page_of(screen, keys != 0);
    if (!p) return false;
    bindings::reset(p->character);
    bindings::save();
    return true;
}
uintptr_t g_reset_nero = 0x4A3D20, g_reset_dante = 0x4A3E90;
naked void reset_key_nero() {
    __asm {
        push eax
        push 1
        push esi
        call reset
        test al, al
        pop eax
        jnz done
        jmp dword ptr [g_reset_nero]
    done:
        ret
    }
}
naked void reset_key_dante() {
    __asm {
        push eax
        push 1
        push esi
        call reset
        test al, al
        pop eax
        jnz done
        jmp dword ptr [g_reset_dante]
    done:
        ret
    }
}
naked void reset_pad_nero() {
    __asm {
        push eax
        push 0
        push ebp
        call reset
        test al, al
        pop eax
        jnz done
        jmp dword ptr [g_reset_nero]
    done:
        ret
    }
}
naked void reset_pad_dante() {
    __asm {
        push eax
        push 0
        push ebp
        call reset
        test al, al
        pop eax
        jnz done
        jmp dword ptr [g_reset_dante]
    done:
        ret
    }
}

// ---- capture (mode 4; K esi / P edx -> al): our own on action rows, for chords ----
struct Capture {
    uintptr_t screen = 0;
    int row = -1;
    uint32_t start_held[8] = {};   // keys / pad bits already down when it began (the decide press): ignored
    uint32_t pending = 0;          // a modifier pressed alone: bound by itself on release
    uint32_t pending_with = 0;
};
Capture g_capture;

// the page's game-action rows: value -> interface bit (a held one makes a chord)
uint32_t held_with(const Page& p, uintptr_t, bool keys, const uint32_t* on, uint32_t pad_on, uint32_t except) {
    uint32_t with = 0;
    for (size_t r = 0; r < p.rows.size(); ++r) {
        if (p.rows[r].action) continue;
        const uint32_t bit = keys ? key_slot_bit(p.rows[r].slot) : pad_slot_bit(p.rows[r].slot);
        const uint32_t v = p.values[r];
        if (!bit || !v || v == except) continue;
        const bool down = keys ? (v < 256 && ((on[v >> 5] >> (v & 31)) & 1)) : (pad_on & v) == v;
        if (down) with |= bit;
    }
    return with;
}
bool is_modifier(const Page& p, uintptr_t, bool keys, uint32_t v) {
    for (size_t r = 0; r < p.rows.size(); ++r) {
        if (p.rows[r].action) continue;
        const uint32_t bit = keys ? key_slot_bit(p.rows[r].slot) : pad_slot_bit(p.rows[r].slot);
        if (bit && p.values[r] == v) return true;
    }
    return false;
}

void commit(Page& p, uintptr_t screen, bool keys, int row, uint32_t v, uint32_t with) {   // row: the page's
    const Screen& s = keys ? kKey : kPadScreen;
    const int slot = row - p.base;   // its place in the screen's arrays
    if (slot >= 0 && slot < p.window) {
        at<uint32_t>(screen, s.values + 4 * slot) = v;
        at<uint32_t>(screen, s.glyphs + 4 * slot) = keys ? key_glyph(v) : pad_glyph(v);
    }
    p.values[row] = v;
    p.with[row] = with;
    g_capture = Capture{};
}

// 2 = not ours (the game's capture runs), 1 = captured, 0 = still waiting
int __stdcall capture(uintptr_t screen, int keys) {
    Page* p = page_of(screen, keys != 0);
    if (!p) return 2;
    const int row = p->base + at<int>(screen, kCursor) + at<int>(screen, kTopId);   // the page's row
    if (row < 0 || row >= (int)p->rows.size() || !p->rows[row].action) return 2;
    pull(*p, screen, keys != 0);
    uint32_t on[8] = {}, trg[8] = {};
    uint32_t pad_on = 0, pad_trg = 0;
    if (keys) {
        const sKeyboard* kb = *reinterpret_cast<sKeyboard**>(kKeyboard);
        if (!kb) return 0;
        std::memcpy(on, kb->mState.on, sizeof on);
        std::memcpy(trg, kb->mState.trg, sizeof trg);
    } else {
        const sDevil4Pad* pad = *reinterpret_cast<sDevil4Pad**>(kPad);
        if (!pad) return 0;
        pad_on = pad->mPadInfo[0].mBtn.on;
        pad_trg = pad->mPadInfo[0].mBtn.trg;
    }
    if (g_capture.screen != screen || g_capture.row != row) {   // a new capture
        g_capture = Capture{};
        g_capture.screen = screen;
        g_capture.row = row;
        if (keys) std::memcpy(g_capture.start_held, on, sizeof on);
        else g_capture.start_held[0] = pad_on;
        return 0;
    }
    // what was held at the start no longer counts once let go
    if (keys) {
        for (int i = 0; i < 8; ++i) g_capture.start_held[i] &= on[i];
    } else {
        g_capture.start_held[0] &= pad_on;
    }
    // a new press: keyboard keys with a glyph (not Esc); pad bits but Start
    uint32_t pressed = 0;
    if (keys) {
        for (uint32_t vk = 8; vk < 256 && !pressed; ++vk) {
            const bool t = (trg[vk >> 5] >> (vk & 31)) & 1, held0 = (g_capture.start_held[vk >> 5] >> (vk & 31)) & 1;
            if (t && !held0 && vk != 0x1B && key_glyph(vk)) pressed = vk;
        }
    } else {
        const uint32_t bits = pad_trg & ~g_capture.start_held[0] & 0xFFF7u;
        for (uint32_t b = 1; b <= 0x8000 && !pressed; b <<= 1) {
            if (bits & b) pressed = b;
        }
    }
    if (pressed) {
        const uint32_t with = held_with(*p, screen, keys != 0, on, pad_on, pressed);
        if (!with && is_modifier(*p, screen, keys != 0, pressed) && !g_capture.pending) {
            g_capture.pending = pressed;   // maybe the first half of a chord: wait
            return 0;
        }
        commit(*p, screen, keys != 0, row, pressed, with);
        return 1;
    }
    if (g_capture.pending) {   // a modifier let go with nothing else pressed: itself
        const uint32_t v = g_capture.pending;
        const bool down = keys ? ((on[v >> 5] >> (v & 31)) & 1) : (pad_on & v) != 0;
        if (!down) {
            commit(*p, screen, keys != 0, row, v, 0);
            return 1;
        }
    }
    return 0;
}
uintptr_t g_capture_key = 0x793420, g_capture_pad = 0x795D30;
naked void capture_key() {   // esi = K -> al
    __asm {
        push 1
        push esi
        call capture
        cmp eax, 2
        jne done
        jmp dword ptr [g_capture_key]
    done:
        ret
    }
}
naked void capture_pad() {   // edx = P -> al
    __asm {
        push edx
        push 0
        push edx
        call capture
        pop edx
        cmp eax, 2
        jne done
        jmp dword ptr [g_capture_pad]
    done:
        ret
    }
}

// ---- the hub (key_config_hooks.md 1): which page opens, and the character row's cycle ----
int screen_for(int character, bool keys) {
    const bool nero = player_types::is_nero_base(player_types::base(character));
    return (keys ? 4 : 6) + (nero ? 0 : 1);
}
// H1: the top list's keyboard (cursor 4) / pad (5): title -> Nero; pause -> the playing character
int __stdcall open_page(uintptr_t hub, int cursor) {
    int c = player_types::kNero;
    if (at<int>(hub, 0x3C) == 1) {
        if (const uintptr_t pl = reinterpret_cast<uintptr_t>(devil4_sdk::get_local_player())) c = player_types::of(pl);
    }
    g_page = c;
    return screen_for(c, cursor == 4);
}
naked void hub_open() {   // ebp = hub, ecx = cursor
    __asm {
        mov [ebp + 0x48], ecx
        push edx
        push ecx
        push ebp
        call open_page
        pop edx
        mov [ebp + 0x40], eax
        mov eax, 0x78DE8D
        jmp eax
    }
}
// H2 / H3: a page returned with result 7: the next character's
int following(int c) {   // Nero -> Dante -> the other registered characters -> Nero
    const int n = player_types::count();
    if (c == player_types::kNero) return player_types::kDante;
    if (c == player_types::kDante) return n > 2 ? 2 : player_types::kNero;
    return c + 1 < n ? c + 1 : player_types::kNero;
}
int __stdcall next_page(int keys) {
    g_page = following(g_page);
    return screen_for(g_page, keys != 0);
}
naked void hub_key_back() {   // ebp = hub, eax = old screen
    __asm {
        cmp dword ptr [ebp + 0x44], 7
        je cycle
        mov ecx, 0x78DE2D
        jmp ecx
    cycle:
        push edx
        push 1
        call next_page
        pop edx
        mov [ebp + 0x40], eax
        mov eax, 0x78DE8D
        jmp eax
    }
}
naked void hub_pad_back() {
    __asm {
        cmp dword ptr [ebp + 0x44], 7
        je cycle
        mov ecx, 0x78DE51
        jmp ecx
    cycle:
        push edx
        push 0
        call next_page
        pop edx
        mov [ebp + 0x40], eax
        mov eax, 0x78DE8D
        jmp eax
    }
}

// ---- moveCursor (thiscall, ecx = the screen): a long page's window re-centred on the visible rows first ----
using MoveFn = void(__fastcall*)(uintptr_t, void*);
MoveFn g_move_key = nullptr, g_move_pad = nullptr;
void recentre(uintptr_t screen, bool keys) {
    Page* p = page_of(screen, keys);
    if (!p || (int)p->rows.size() <= p->window) return;
    const int seen = p->base + at<int>(screen, kTopId);   // the page's first visible row
    const int slack = (p->window - kVisible) / 2;          // rows kept above and below the visible ones
    int base = seen - slack;
    const int last = (int)p->rows.size() - p->window;
    base = base < 0 ? 0 : base > last ? last : base;
    if (base == p->base) return;
    pull(*p, screen, keys);
    p->base = base;
    at<int>(screen, kTopId) = seen - base;
    push(*p, screen, keys);
}
void __fastcall move_key(uintptr_t screen, void*) {
    recentre(screen, true);
    g_move_key(screen, nullptr);
}
void __fastcall move_pad(uintptr_t screen, void*) {
    recentre(screen, false);
    g_move_pad(screen, nullptr);
}

// the scroll bar for the whole page: the screen's own bar function (eax = the screen; keyboard 0x793F80 / pad
// 0x796410: y = top / (count - 7) x range, its sprite placed) run once more with the page's top and count, and the
// range as init sets it from a count (200 - 7 / count x 200)
void scroll_bar(Page& p, uintptr_t screen, bool keys) {
    const int rows = (int)p.rows.size();
    if (rows <= p.window) return;
    const Screen& s = screen_kind(keys);
    const uintptr_t range_at = keys ? 0x150 : 0x100, bar_fn = keys ? 0x793F80 : 0x796410;
    const int top = at<int>(screen, kTopId);
    const uint32_t count = at<uint32_t>(screen, s.count);
    at<int>(screen, range_at) = 200 - (int)(7.0f / (float)rows * 200.0f);
    at<int>(screen, kTopId) = p.base + top;
    at<uint32_t>(screen, s.count) = (uint32_t)rows;
    __asm {
        mov eax, screen
        call bar_fn
    }
    at<int>(screen, kTopId) = top;
    at<uint32_t>(screen, s.count) = count;
}

// ---- after main (vtable slot 17): labels, glyphs, descriptions, the character row ----
constexpr const char* kFont = "dmc4_hook\\label_font";   // nativePC\dmc4_hook\label_font.msg / .tex: dmc4_hook's own data (data\nativePC)
constexpr int kPrio = 100;
constexpr float kScale = 0.75f;                 // the option screens' lettering against the label font (screenshot)
constexpr int kLabelLeft = 145, kSwitchLeft = 126;   // the stock lettering's left edge from the sprites' anchors
constexpr int kKeyGlyphLeft = 772, kPadGlyphLeft = 596;   // the button column's left edge (keyboard / pad screen)
constexpr float kModScale = 0.55f;
constexpr int kSelectedShift = 30;   // a selected row's lettering, right of its normal place (the ornament)                         // a chord's game action, beside the button
using MainFn = void(__fastcall*)(uintptr_t, void*);
MainFn g_main_key = nullptr, g_main_pad = nullptr;

sprMap* sprite(uintptr_t screen, int n) {   // 0x7397C0 fastcall(layout, index) -> sprMap*
    return reinterpret_cast<sprMap*(__fastcall*)(uintptr_t, int)>(0x7397C0)(screen, n);
}
fontMap* font(uintptr_t screen, int n) {
    const uSprLayout* l = reinterpret_cast<const uSprLayout*>(screen);
    if (!l->mpFontData || !l->mpResource || n < 0 || n >= (int)l->mpResource->mSprMapHead.fontNum) return nullptr;
    return &l->mpFontData[n];
}

const char* with_text(uint32_t with) {
    switch (with) {
    case 0: return nullptr;
    case 0x1: return "Melee";
    case 0x2: return "Gun";
    case 0x4: return "Jump";
    case 0x8: return "Taunt";
    case 0x10: return "Lock-on";
    case 0x20: return "Target";
    case 0x40: return "D.t.";
    case 0x200: return "Style";
    default: return "Combo";
    }
}

// the label font: ours, else the practice package's copy
bool label_font() {
    return menus::load_label_font(kFont) || menus::load_label_font("practice\\label_font");
}

// The character row names the page it goes to (Nero's: "Dante"): ours, and Dante's when his row leads to another
// character than Nero
void switch_row(uintptr_t screen, const Screen& s, int page, bool font_ok) {
    sprMap* sw = sprite(screen, s.switch_sprite);
    if (!sw || !sw->isDisp) return;
    const int cursor = at<int>(screen, kCursor);
    sw->color.a = 0;
    if (cursor == 7) {   // the stock description ("Nero's controls" / "Dante's")
        if (fontMap* d = font(screen, s.switch_desc_font - (page == player_types::kNero ? 1 : 0))) d->isDisp = false;
    }
    if (!font_ok) return;
    const MtColor bright{0xFF, 0xFF, 0xFF, 0xFF}, dim{0x68, 0x68, 0x68, 0xFF};
    // selected, the row's ornament takes the first letters' place: the stock selected names start further right
    const int x = sw->posHDTV.x - kSwitchLeft + (cursor == 7 ? kSelectedShift : 0);
    menus::print_label_scaled(x, sw->posHDTV.y - 20, kScale, cursor == 7 ? bright : dim, kPrio,
                              player_types::name(following(page)));
}

void after_main(uintptr_t screen, bool keys) {
    Page* p = page_of(screen, keys);
    if (!p) {   // a stock page: Dante's row when it leads to a third character
        if (at<int>(screen, kNowChar) == 0 && following(player_types::kDante) != player_types::kNero) {
            const bool font_ok = label_font();
            switch_row(screen, keys ? kKey : kPadScreen, player_types::kDante, font_ok);
        }
        return;
    }
    if (at<uint32_t>(screen, (keys ? kKey : kPadScreen).mode) != 4) g_capture = Capture{};
    const Screen& s = keys ? kKey : kPadScreen;
    const bool font_ok = label_font();
    const int top = at<int>(screen, kTopId), cursor = at<int>(screen, kCursor);
    const MtColor bright{0xFF, 0xFF, 0xFF, 0xFF}, dim{0x68, 0x68, 0x68, 0xFF};
    bool text_selected = false;
    for (int r = 0; r < kVisible; ++r) {
        const int slot = top + r;          // in the screen's arrays
        const int i = p->base + slot;      // the page's row
        sprMap* label = sprite(screen, s.label_sprite + r);
        if (slot >= p->window || i >= (int)p->rows.size() || !label) continue;
        const Row& row = p->rows[i];
        const bool as_text = row.action || !row.label.empty();
        label->color.a = as_text ? 0 : 0xFF;
        const uint32_t v = at<uint32_t>(screen, s.values + 4 * slot);
        if (keys) {
            if (fontMap* g = font(screen, 30 + r)) {
                if (!v) g->isDisp = false;
            }
        } else if (sprMap* g = sprite(screen, s.glyph_sprite + r)) {
            g->color.a = v ? 0xFF : 0;
        }
        if (as_text) {
            const bindings::Action* a = row.action ? bindings::action(p->character, row.slot) : nullptr;
            const char* text = row.action ? (a ? &a->label[0] : nullptr) : row.label.c_str();
            if (font_ok && text) {
                // the stock labels' letters start 145 px left of the sprite's anchor, at about 0.75 of the font; a
                // chord's game action goes just left of the button, smaller, and a label too long for what's left
                // shrinks to fit
                const MtColor col = r == cursor ? bright : dim;
                const int y = label->posHDTV.y - 20, x = label->posHDTV.x - kLabelLeft;
                int right = keys ? kKeyGlyphLeft : kPadGlyphLeft;
                if (const char* w = with_text(p->with[i])) {
                    const int ww = (int)(menus::label_width(w) * kModScale);
                    right -= ww + 8;
                    menus::print_label_scaled(right, y, kModScale, col, kPrio, w);
                }
                const int lw = menus::label_width(text);
                const float room = (float)(right - 12 - x);
                const float scale = lw > 0 && lw * kScale > room ? (room / lw > 0.45f ? room / lw : 0.45f) : kScale;
                menus::print_label_scaled(x, y, scale, col, kPrio, text);
            }
            if (r == cursor) text_selected = true;
        }
    }
    // the description switch shows Melee's for a frame it doesn't know, and a renamed row's would describe the game's
    // action
    if (text_selected) {
        if (fontMap* d = font(screen, 0)) d->isDisp = false;
    }
    scroll_bar(*p, screen, keys);
    switch_row(screen, s, p->character, font_ok);
}
void __fastcall main_key(uintptr_t screen, void*) {
    g_main_key(screen, nullptr);
    after_main(screen, true);
}
void __fastcall main_pad(uintptr_t screen, void*) {
    g_main_pad(screen, nullptr);
    after_main(screen, false);
}

// ---- installing ----
std::vector<std::unique_ptr<Patch>> g_patches;
std::vector<std::unique_ptr<FunctionHook>> g_hooks;

void patch_dword(uintptr_t at_addr, uintptr_t value) {
    std::vector<int16_t> b(4);
    for (int i = 0; i < 4; ++i) b[i] = (int16_t)((value >> (8 * i)) & 0xFF);
    g_patches.push_back(std::unique_ptr<Patch>(Patch::create_raw(at_addr, b, true)));
}
// a call site (e8 rel32) re-aimed at `to`; `expect` = its stock target, checked
bool patch_call(uintptr_t site, uintptr_t expect, void* to) {
    if (*reinterpret_cast<uint8_t*>(site) != 0xE8 || site + 5 + *reinterpret_cast<int32_t*>(site + 1) != expect) {
        spdlog::error("KeyConfig: the call at {:x} isn't to {:x}; not patched", site, expect);
        return false;
    }
    patch_dword(site + 1, reinterpret_cast<uintptr_t>(to) - (site + 5));
    return true;
}
template <typename Fn> bool hook_fn(uintptr_t at_addr, void* detour, Fn& original) {
    auto h = std::make_unique<FunctionHook>(at_addr, detour);
    if (!h->create()) {
        spdlog::error("KeyConfig: no hook at {:x}", at_addr);
        return false;
    }
    original = reinterpret_cast<Fn>(h->get_original());
    g_hooks.push_back(std::move(h));
    return true;
}
template <typename Fn> void swap_slot(uintptr_t slot_at, void* fn, Fn& original) {
    original = *reinterpret_cast<Fn*>(slot_at);
    patch_dword(slot_at, reinterpret_cast<uintptr_t>(fn));
}

bool g_installed = false;

} // namespace

bool install() {
    if (g_installed) return true;
    if (!bindings::install()) return false;
    bool ok = true;
    // hub: H1 (jump table 0x78E130 [4] [5]), H2 (0x78E108 [4] [5]), H3 ([6] [7])
    patch_dword(0x78E140, (uintptr_t)&hub_open);
    patch_dword(0x78E144, (uintptr_t)&hub_open);
    patch_dword(0x78E118, (uintptr_t)&hub_key_back);
    patch_dword(0x78E11C, (uintptr_t)&hub_key_back);
    patch_dword(0x78E120, (uintptr_t)&hub_pad_back);
    patch_dword(0x78E124, (uintptr_t)&hub_pad_back);
    // the screens' constructors (Nero's and Dante's calls)
    ok = patch_call(0x78E024, 0x7917E0, (void*)&ctor_key) && ok;
    ok = patch_call(0x78E051, 0x7917E0, (void*)&ctor_key) && ok;
    ok = patch_call(0x78E07F, 0x794220, (void*)&ctor_pad) && ok;
    ok = patch_call(0x78E0A9, 0x794220, (void*)&ctor_pad) && ok;
    // init's row fill
    ok = patch_call(0x792816, 0x7936C0, (void*)&fill_key_nero) && ok;
    ok = patch_call(0x79281D, 0x7939D0, (void*)&fill_key_dante) && ok;
    ok = patch_call(0x7952AE, 0x795F00, (void*)&fill_pad_nero) && ok;
    ok = patch_call(0x7952B5, 0x7960C0, (void*)&fill_pad_dante) && ok;
    // Default
    ok = patch_call(0x79303B, 0x4A3D20, (void*)&reset_key_nero) && ok;
    ok = patch_call(0x793042, 0x4A3E90, (void*)&reset_key_dante) && ok;
    ok = patch_call(0x795A20, 0x4A3D20, (void*)&reset_pad_nero) && ok;
    ok = patch_call(0x795A27, 0x4A3E90, (void*)&reset_pad_dante) && ok;
    // capture
    ok = patch_call(0x792C63, 0x793420, (void*)&capture_key) && ok;
    ok = patch_call(0x795711, 0x795D30, (void*)&capture_pad) && ok;
    // write-back, duplicates
    ok = hook_fn(0x793140, (void*)&write_key, g_write_key) && ok;
    ok = hook_fn(0x795B20, (void*)&write_pad, g_write_pad) && ok;
    ok = hook_fn(0x793390, (void*)&conflict_key, g_conflict_key) && ok;
    ok = hook_fn(0x795CA0, (void*)&conflict_pad, g_conflict_pad) && ok;
    // moveCursor (vtable slot 23): long pages scroll
    ok = hook_fn(0x7924A0, (void*)&move_key, g_move_key) && ok;
    ok = hook_fn(0x794F20, (void*)&move_pad, g_move_pad) && ok;
    // main (vtable slot 17)
    swap_slot(0xBE17FC, (void*)&main_key, g_main_key);
    swap_slot(0xBE198C, (void*)&main_pad, g_main_pad);
    g_installed = ok;
    if (!ok) spdlog::error("KeyConfig: some hooks failed; the key-config screens may misbehave");
    return ok;
}

} // namespace key_config
