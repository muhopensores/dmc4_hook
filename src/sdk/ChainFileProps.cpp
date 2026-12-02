#include "ChainFileProps.hpp"
#include <spdlog/spdlog.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

namespace chain_file_props {

uintptr_t orig_xfs_load = 0, orig_skip = 0;

namespace {

constexpr uintptr_t kCnsChainDti = 0xE57538;   // rCnsChain::DTI
uintptr_t g_refill = 0x8C75F0;                 // MtDataReader::refill (esi = the reader; al = more data); a variable: inline asm calls through it

std::mutex g_lock;
std::unordered_map<uintptr_t, Props> g_props;  // rCnsChain resource -> its file's properties (guarded)
std::atomic<int> g_solver_files{ 0 };          // files in g_props with mHkSolver true

thread_local uintptr_t t_obj = 0;              // the rCnsChain deserializing on this thread
thread_local Props t_props;                    // its properties so far
thread_local bool t_any = false;

bool is_cns_chain(uintptr_t obj) {
    if (!obj) return false;
    using GetDti = uintptr_t(__thiscall*)(uintptr_t);
    return (*reinterpret_cast<GetDti**>(obj))[4](obj) == kCnsChainDti;
}

// MtDataReader (the deserializer's reader): +8 the buffer, +0xC the read position, +0x10 the filled length; vtable +8
// reads a u32
uint32_t rd_u32(uintptr_t r) {
    using Read = uint32_t(__thiscall*)(uintptr_t);
    return (*reinterpret_cast<Read**>(r))[2](r);
}

bool refill(uintptr_t r) {
    bool ok;
    __asm {
        push esi
        mov esi, r
        call g_refill
        pop esi
        mov ok, al
    }
    return ok;
}

uint8_t rd_u8(uintptr_t r) {
    uint32_t& pos = *reinterpret_cast<uint32_t*>(r + 0xC);
    if (pos >= *reinterpret_cast<uint32_t*>(r + 0x10) && !refill(r)) return 0;
    const uint8_t b = (*reinterpret_cast<uint8_t**>(r + 8))[pos];
    ++pos;
    return b;
}

float as_float(uint32_t u) { float f; std::memcpy(&f, &u, 4); return f; }

enum Kind { K_U32, K_S32, K_F32, K_LIST, K_BOOL };
struct Def { const char* name; Kind kind; uint32_t field; float lo, hi; };
// (name, kind, the setting, clamp) - the same clamps as a <physics> entry's attributes (ModelExtension parse_physics)
const Def kDefs[] = {
    { "mHkVersion", K_U32, 0, 0, 0 },
    { "mHkSolver", K_BOOL, 0, 0, 0 },
    { "mHkSubsteps", K_S32, F_SUBSTEPS, 1, 16 },
    { "mHkIterations", K_S32, F_ITERATIONS, 1, 8 },
    { "mHkStiffness", K_LIST, F_STIFFNESS, 0, 1 },
    { "mHkPin", K_LIST, F_PIN, 0, 1 },
    { "mHkLimit", K_LIST, F_LIMIT, 0, 180 },
    { "mHkDamping", K_LIST, F_DAMPING, 0, 1 },
    { "mHkRadius", K_LIST, F_RADIUS, 0, 1000 },
    { "mHkGravity", K_LIST, F_GRAVITY, -100, 100 },
    { "mHkInertia", K_F32, F_INERTIA, 0, 1 },
    { "mHkInertiaMove", K_F32, F_INERTIA_MOVE, 0, 1 },
    { "mHkInertiaTurn", K_F32, F_INERTIA_TURN, 0, 1 },
    { "mHkFriction", K_F32, F_FRICTION, 0, 1 },
    { "mHkDampTo", K_S32, F_DAMP_TO, 0, 1 },
    { "mHkGround", K_BOOL, F_GROUND, 0, 0 },
    { "mHkSelf", K_BOOL, F_SELF, 0, 0 },
    { "mHkBackstop", K_BOOL, F_BACKSTOP, 0, 0 },
    { "mHkAxis", K_S32, F_AXIS, 0, 5 },   // 0-5 = +x +y +z -x -y -z (the solver's own numbering)
};

uint8_t expected_type(Kind k) { return k == K_BOOL ? 0x03 : k == K_U32 ? 0x06 : k == K_S32 ? 0x0A : 0x0C; }
uint32_t expected_size(Kind k) { return k == K_BOOL ? 1u : 4u; }

void store(const Def& d, uint32_t count, const uint32_t* v, Props& p) {
    if (!std::strcmp(d.name, "mHkVersion")) { p.version = v[0]; return; }
    if (!std::strcmp(d.name, "mHkSolver")) { p.solver = v[0] != 0; return; }
    chain_solver::Settings& s = p.settings;
    const auto f = [&](int i) { return std::clamp(as_float(v[i]), d.lo, d.hi); };
    const auto n = [&](int i) { return std::clamp((int)v[i], (int)d.lo, (int)d.hi); };
    switch (d.field) {
    case F_SUBSTEPS: s.substeps = n(0); break;
    case F_ITERATIONS: s.iterations = n(0); break;
    case F_INERTIA: s.inertia = f(0); break;
    case F_INERTIA_MOVE: s.inertia_move = f(0); break;
    case F_INERTIA_TURN: s.inertia_turn = f(0); break;
    case F_FRICTION: s.friction = f(0); break;
    case F_DAMP_TO: s.damp_world = n(0) == 1; break;
    case F_GROUND: s.ground = v[0] != 0; break;
    case F_SELF: s.self = v[0] != 0; break;
    case F_BACKSTOP: s.backstop = v[0] != 0; break;
    case F_AXIS: s.axis = n(0); break;
    default: {   // the lists
        chain_solver::Curve c;
        c.n = (int)std::min<uint32_t>(count, 8);
        for (int i = 0; i < c.n; ++i) c.v[i] = f(i);
        chain_solver::Curve* dst = d.field == F_STIFFNESS ? &s.stiffness : d.field == F_PIN ? &s.pin
                                 : d.field == F_LIMIT ? &s.limit : d.field == F_DAMPING ? &s.damping
                                 : d.field == F_RADIUS ? &s.radius : &s.gravity;
        *dst = c;
    }
    }
    p.mask |= d.field;
}

// The deserializer is about to skip `prop` (an MtSerializer::PROPERTYDATA: +0 its name, the game didn't find it in the
// class; +4 type u8, attr u8, size:15). One of ours on an rCnsChain: its items read and kept, true (skipped here).
bool __stdcall on_skip(uintptr_t reader, uintptr_t prop) {
    if (!t_obj || !prop) return false;
    const char* name = *reinterpret_cast<const char**>(prop);
    if (!name || std::strncmp(name, "mHk", 3) != 0) return false;
    const uint32_t info = *reinterpret_cast<const uint32_t*>(prop + 4);
    const uint8_t type = (uint8_t)info;
    const uint32_t size = (info >> 16) & 0x7FFF;
    const Def* d = nullptr;
    for (const Def& x : kDefs)
        if (!std::strcmp(x.name, name)) { d = &x; break; }
    if (!d) {
        static bool logged = false;   // a newer file's property: the game's skip reads past it
        if (!logged) spdlog::info("ChainFileProps: chain file property {} isn't known to this build; skipped", name);
        logged = true;
        return false;
    }
    if (type != expected_type(d->kind) || size != expected_size(d->kind)) {
        spdlog::warn("ChainFileProps: chain file property {} has type 0x{:02x} size {} (expected 0x{:02x} size {}); skipped",
                     name, type, size, expected_type(d->kind), expected_size(d->kind));
        return false;
    }
    const uint32_t count = rd_u32(reader);
    uint32_t v[8] = {};
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t x = size == 1 ? rd_u8(reader) : rd_u32(reader);
        if (i < 8) v[i] = x;
    }
    if (count > 8 && d->kind == K_LIST)
        spdlog::warn("ChainFileProps: {} holds {} values (1 to 8 read)", name, count);
    if (count == 0) return true;   // auto / the default
    if (d->kind != K_LIST && count > 1)
        spdlog::warn("ChainFileProps: {} holds {} values (one read)", name, count);
    store(*d, count, v, t_props);
    t_any = true;
    return true;
}

} // namespace

bool __fastcall detour_xfs_load(uintptr_t obj, int edx, uintptr_t stream) {
    if (!is_cns_chain(obj))
        return ((bool(__fastcall*)(uintptr_t, int, uintptr_t))orig_xfs_load)(obj, edx, stream);
    // an rCnsChain (re)loading: its old properties go, the file's are gathered while it deserializes
    {
        std::lock_guard<std::mutex> lock(g_lock);
        auto it = g_props.find(obj);
        if (it != g_props.end()) {
            if (it->second.solver) --g_solver_files;
            g_props.erase(it);
        }
    }
    const uintptr_t prev_obj = t_obj;
    const Props prev_props = t_props;
    const bool prev_any = t_any;
    t_obj = obj;
    t_props = Props{};
    t_any = false;
    const bool ok = ((bool(__fastcall*)(uintptr_t, int, uintptr_t))orig_xfs_load)(obj, edx, stream);
    if (ok && t_any) {
        if (t_props.version > 1) {
            static bool logged = false;
            if (!logged) spdlog::info("ChainFileProps: a chain file has mHkVersion {} (this build knows 1); known properties read", t_props.version);
            logged = true;
        }
        const char* path = reinterpret_cast<const char*>(obj + 4);   // cResource's path
        int n = 0;
        for (uint32_t m = t_props.mask; m; m &= m - 1) ++n;
        spdlog::info("ChainFileProps: {}: {} solver setting(s){}", std::string(path, strnlen(path, 64)), n,
                     t_props.solver ? ", the hook's solver on" : "");
        std::lock_guard<std::mutex> lock(g_lock);
        if (t_props.solver) ++g_solver_files;
        g_props[obj] = t_props;
    }
    t_obj = prev_obj;
    t_props = prev_props;
    t_any = prev_any;
    return ok;
}

// skipProperty: eax = the reader, [esp+4] = the property, retn 4
__declspec(naked) void detour_skip() {
    __asm {
        push eax                    // the reader, for the game's own skip
        push dword ptr [esp + 8]    // the property
        push eax
        call on_skip                // __stdcall: pops its two
        test al, al
        pop eax
        jnz handled
        jmp dword ptr [orig_skip]
    handled:
        retn 4
    }
}

bool get(uintptr_t res, Props& out) {
    if (!res) return false;
    std::lock_guard<std::mutex> lock(g_lock);
    auto it = g_props.find(res);
    if (it == g_props.end()) return false;
    out = it->second;
    return true;
}

bool any_solver() { return g_solver_files.load(std::memory_order_acquire) > 0; }

void merge(uint32_t mask, const chain_solver::Settings& src, chain_solver::Settings& dst) {
    if (mask & F_SUBSTEPS) dst.substeps = src.substeps;
    if (mask & F_ITERATIONS) dst.iterations = src.iterations;
    if (mask & F_STIFFNESS) dst.stiffness = src.stiffness;
    if (mask & F_PIN) dst.pin = src.pin;
    if (mask & F_LIMIT) dst.limit = src.limit;
    if (mask & F_DAMPING) dst.damping = src.damping;
    if (mask & F_RADIUS) dst.radius = src.radius;
    if (mask & F_GRAVITY) dst.gravity = src.gravity;
    if (mask & F_INERTIA) dst.inertia = src.inertia;
    if (mask & F_INERTIA_MOVE) dst.inertia_move = src.inertia_move;
    if (mask & F_INERTIA_TURN) dst.inertia_turn = src.inertia_turn;
    if (mask & F_FRICTION) dst.friction = src.friction;
    if (mask & F_DAMP_TO) dst.damp_world = src.damp_world;
    if (mask & F_GROUND) dst.ground = src.ground;
    if (mask & F_SELF) dst.self = src.self;
    if (mask & F_BACKSTOP) dst.backstop = src.backstop;
    if (mask & F_AXIS) dst.axis = src.axis;
}

} // namespace chain_file_props
