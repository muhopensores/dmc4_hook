#include "ChainFileProps.hpp"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <spdlog/spdlog.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace chain_file_props {

uintptr_t orig_xfs_load = 0, orig_skip = 0;

namespace {

constexpr uintptr_t kCnsChainDti = 0xE57538;   // rCnsChain::DTI
uintptr_t g_refill = 0x8C75F0;                 // MtDataReader::refill (esi = the reader; al = more data); a variable: inline asm calls through it

std::mutex g_lock;
std::unordered_map<uintptr_t, Props> g_props;  // rCnsChain resource -> its file's properties (guarded)
std::atomic<int> g_solver_files{ 0 };          // files in g_props with mHkSolver true
std::atomic<uint32_t> g_generation{ 1 };       // bumped on every change a per-chain cache must see
std::unordered_map<uintptr_t, Props> g_live;   // the tuner's settings per resource (guarded)
std::atomic<int> g_live_count{ 0 };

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
    { "mHkMaxDistance", K_LIST, F_MAX_DISTANCE, 0, 1000 },   // cm, 0 = none (chain_solver.md V2.8)
    { "mHkOthers", K_BOOL, F_OTHERS, 0, 0 },                 // V2.9
    { "mHkDrag", K_LIST, F_DRAG, 0, 1 },                     // V2.10
};

uint8_t expected_type(Kind k) { return k == K_BOOL ? 0x03 : k == K_U32 ? 0x06 : k == K_S32 ? 0x0A : 0x0C; }
uint32_t expected_size(Kind k) { return k == K_BOOL ? 1u : 4u; }

void store(const Def& d, uint32_t count, const uint32_t* v, Props& p) {
    if (!std::strcmp(d.name, "mHkVersion")) { p.version = v[0]; return; }
    if (!std::strcmp(d.name, "mHkSolver")) { p.solver = v[0] != 0; p.mask |= F_SOLVER; return; }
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
    case F_OTHERS: s.others = v[0] != 0; break;
    case F_AXIS: s.axis = n(0); break;
    default: {   // the lists
        chain_solver::Curve c;
        c.n = (int)std::min<uint32_t>(count, 8);
        for (int i = 0; i < c.n; ++i) c.v[i] = f(i);
        chain_solver::Curve* dst = d.field == F_STIFFNESS ? &s.stiffness : d.field == F_PIN ? &s.pin
                                 : d.field == F_LIMIT ? &s.limit : d.field == F_DAMPING ? &s.damping
                                 : d.field == F_RADIUS ? &s.radius : d.field == F_MAX_DISTANCE ? &s.max_distance
                                 : d.field == F_DRAG ? &s.drag : &s.gravity;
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
            ++g_generation;
        }
        if (g_live.erase(obj)) {
            g_live_count = (int)g_live.size();
            ++g_generation;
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
        for (uint32_t m = t_props.mask & ~F_SOLVER; m; m &= m - 1) ++n;
        spdlog::info("ChainFileProps: {}: {} solver setting(s){}", std::string(path, strnlen(path, 64)), n,
                     t_props.solver ? ", the hook's solver on" : "");
        std::lock_guard<std::mutex> lock(g_lock);
        if (t_props.solver) ++g_solver_files;
        g_props[obj] = t_props;
        ++g_generation;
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
    if (mask & F_MAX_DISTANCE) dst.max_distance = src.max_distance;
    if (mask & F_OTHERS) dst.others = src.others;
    if (mask & F_DRAG) dst.drag = src.drag;
}

// ---- the tuner's live settings ----

void set_live(uintptr_t res, const Props& p) {
    if (!res) return;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_live[res] = p;
        g_live_count = (int)g_live.size();
    }
    ++g_generation;
}

bool get_live(uintptr_t res, Props& out) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto it = g_live.find(res);
    if (it == g_live.end()) return false;
    out = it->second;
    return true;
}

void clear_live(uintptr_t res) {
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_live.erase(res);
        g_live_count = (int)g_live.size();
    }
    ++g_generation;
}

bool any_live() { return g_live_count.load(std::memory_order_acquire) > 0; }
uint32_t generation() { return g_generation.load(std::memory_order_acquire); }

// ---- writing the properties into a loose chain file (XFS v5; the layout as dmc4_xml's xfs.py reads it) ----

namespace {

struct XProp { std::string name; uint8_t type, attr; uint16_t size_word; uint32_t extra[4]; };   // extra: getter .. setcount
struct XLayout { uint32_t dti; uint16_t word; uint16_t reserved; std::vector<XProp> props; };

bool rd(const std::vector<uint8_t>& d, size_t at, uint32_t& v) {
    if (at + 4 > d.size()) return false;
    std::memcpy(&v, d.data() + at, 4);
    return true;
}

bool cstring(const std::vector<uint8_t>& d, size_t& at, std::string* out) {
    size_t e = at;
    while (e < d.size() && d[e]) ++e;
    if (e >= d.size()) return false;
    if (out) out->assign((const char*)d.data() + at, e - at);
    at = e + 1;
    return true;
}

// the end of the chunk at `at` (u32 word, u32 size counted from the size field)
bool chunk_end(const std::vector<uint8_t>& d, size_t at, size_t& end) {
    uint32_t size;
    if (!rd(d, at + 4, size)) return false;
    end = at + 4 + size;
    return end <= d.size();
}

// one property's data in an object (u32 count, then the items) from `at`: its end in `end`
bool prop_span(const std::vector<uint8_t>& d, const XProp& p, size_t at, size_t& end) {
    uint32_t n;
    if (!rd(d, at, n)) return false;
    at += 4;
    for (uint32_t i = 0; i < n; ++i) {
        if (p.type == 0x01 || p.type == 0x02) {          // objects: nested chunks
            size_t e;
            if (!chunk_end(d, at, e)) return false;
            at = e;
        } else if (p.type == 0x0E) {                     // string
            if (!cstring(d, at, nullptr)) return false;
        } else if (p.type == 0x3A) {                     // resource: a flag, then class and path when set
            if (at >= d.size()) return false;
            const uint8_t flag = d[at++];
            if (flag && (!cstring(d, at, nullptr) || !cstring(d, at, nullptr))) return false;
        } else {
            at += p.size_word & 0x7FFF;
        }
        if (at > d.size()) return false;
    }
    end = at;
    return true;
}

void put32(std::vector<uint8_t>& o, uint32_t v) { const uint8_t* b = (const uint8_t*)&v; o.insert(o.end(), b, b + 4); }
void put16(std::vector<uint8_t>& o, uint16_t v) { const uint8_t* b = (const uint8_t*)&v; o.insert(o.end(), b, b + 2); }
uint32_t fbits(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }

// our properties for `p` (definition + data), in kDefs order
void build_props(const Props& p, std::vector<XProp>& props, std::vector<std::vector<uint8_t>>& data) {
    const chain_solver::Settings& s = p.settings;
    auto add = [&](const char* name, Kind k, const std::vector<uint32_t>& items) {
        XProp x{ name, expected_type(k), (uint8_t)(k == K_LIST ? 0x20 : 0x00), (uint16_t)expected_size(k), { 0, 0, 0, 0 } };
        std::vector<uint8_t> blob;
        put32(blob, (uint32_t)items.size());
        for (uint32_t v : items) {
            if (k == K_BOOL) blob.push_back((uint8_t)(v != 0));
            else put32(blob, v);
        }
        props.push_back(x);
        data.push_back(std::move(blob));
    };
    auto list = [&](const chain_solver::Curve& c) {
        std::vector<uint32_t> v;
        if (c.unset()) return v;   // auto: no items
        for (int i = 0; i < c.n; ++i) v.push_back(fbits(c.v[i]));
        return v;
    };
    auto scalar = [&](float f) { return f < 0.0f ? std::vector<uint32_t>{} : std::vector<uint32_t>{ fbits(f) }; };
    add("mHkVersion", K_U32, { 1u });
    if (p.mask & F_SOLVER) add("mHkSolver", K_BOOL, { p.solver ? 1u : 0u });
    if (p.mask & F_SUBSTEPS) add("mHkSubsteps", K_S32, { (uint32_t)s.substeps });
    if (p.mask & F_ITERATIONS) add("mHkIterations", K_S32, { (uint32_t)s.iterations });
    if (p.mask & F_STIFFNESS) add("mHkStiffness", K_LIST, list(s.stiffness));
    if (p.mask & F_PIN) add("mHkPin", K_LIST, list(s.pin));
    if (p.mask & F_LIMIT) add("mHkLimit", K_LIST, list(s.limit));
    if (p.mask & F_DAMPING) add("mHkDamping", K_LIST, list(s.damping));
    if (p.mask & F_RADIUS) add("mHkRadius", K_LIST, list(s.radius));
    if (p.mask & F_GRAVITY) add("mHkGravity", K_LIST, list(s.gravity));
    if (p.mask & F_INERTIA) add("mHkInertia", K_F32, scalar(s.inertia));
    if (p.mask & F_INERTIA_MOVE) add("mHkInertiaMove", K_F32, scalar(s.inertia_move));
    if (p.mask & F_INERTIA_TURN) add("mHkInertiaTurn", K_F32, scalar(s.inertia_turn));
    if (p.mask & F_FRICTION) add("mHkFriction", K_F32, { fbits(s.friction) });
    if (p.mask & F_DAMP_TO) add("mHkDampTo", K_S32, { s.damp_world ? 1u : 0u });
    if (p.mask & F_GROUND) add("mHkGround", K_BOOL, { s.ground ? 1u : 0u });
    if (p.mask & F_SELF) add("mHkSelf", K_BOOL, { s.self ? 1u : 0u });
    if (p.mask & F_BACKSTOP) add("mHkBackstop", K_BOOL, { s.backstop ? 1u : 0u });
    if (p.mask & F_AXIS) add("mHkAxis", K_S32, s.axis < 0 ? std::vector<uint32_t>{} : std::vector<uint32_t>{ (uint32_t)s.axis });
    if (p.mask & F_MAX_DISTANCE) add("mHkMaxDistance", K_LIST, list(s.max_distance));
    if (p.mask & F_OTHERS) add("mHkOthers", K_BOOL, { s.others ? 1u : 0u });
    if (p.mask & F_DRAG) add("mHkDrag", K_LIST, list(s.drag));
}

// `in` (an XFS file) with the root object's mHk* properties replaced by `p`'s
bool rewrite(const std::vector<uint8_t>& in, const Props& p, std::vector<uint8_t>& out, std::string& error) {
    if (in.size() < 0x10 || std::memcmp(in.data(), "XFS\0", 4) != 0) { error = "not an XFS file"; return false; }
    uint32_t count, data_ofs;
    std::memcpy(&count, in.data() + 8, 4);
    std::memcpy(&data_ofs, in.data() + 12, 4);
    if (count == 0 || count > 64 || 0x10 + 4 * (size_t)count > in.size()) { error = "bad class table"; return false; }
    std::vector<XLayout> layouts(count);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t pos;
        rd(in, 0x10 + 4 * i, pos);
        size_t at = (size_t)pos + 0x10;
        if (at + 8 > in.size()) { error = "bad layout offset"; return false; }
        XLayout& l = layouts[i];
        std::memcpy(&l.dti, in.data() + at, 4);
        std::memcpy(&l.word, in.data() + at + 4, 2);
        std::memcpy(&l.reserved, in.data() + at + 6, 2);
        const int n = l.word & 0x7FFF;
        for (int k = 0; k < n; ++k) {
            const size_t q = at + 8 + 24 * (size_t)k;
            if (q + 24 > in.size()) { error = "bad layout"; return false; }
            XProp x;
            uint32_t name_ofs;
            std::memcpy(&name_ofs, in.data() + q, 4);
            size_t na = (size_t)name_ofs + 0x10;
            if (!cstring(in, na, &x.name)) { error = "bad property name"; return false; }
            x.type = in[q + 4];
            x.attr = in[q + 5];
            std::memcpy(&x.size_word, in.data() + q + 6, 2);
            std::memcpy(x.extra, in.data() + q + 8, 16);
            l.props.push_back(x);
        }
    }
    // the root object: each of its properties' data span
    const size_t root = (size_t)data_ofs + 0x10;
    uint32_t word;
    size_t root_end;
    if (!rd(in, root, word) || !chunk_end(in, root, root_end) || root_end != in.size()) { error = "bad root object"; return false; }
    const uint32_t rl = (word >> 1) & 0x7FFF;
    if (rl >= count) { error = "bad root layout"; return false; }
    if (layouts[rl].dti != 0x4D990996) { error = "not a chain file (the root object isn't an rCnsChain)"; return false; }
    std::vector<std::pair<size_t, size_t>> spans;
    size_t at = root + 8;
    for (const XProp& x : layouts[rl].props) {
        size_t e;
        if (!prop_span(in, x, at, e)) { error = "can't read the root object's " + x.name; return false; }
        spans.push_back({ at, e });
        at = e;
    }
    if (at != root_end) { error = "the root object's size doesn't match its properties"; return false; }
    // keep everything but our old properties, then ours
    std::vector<XProp> props;
    std::vector<std::vector<uint8_t>> blobs;
    for (size_t k = 0; k < layouts[rl].props.size(); ++k) {
        if (layouts[rl].props[k].name.compare(0, 3, "mHk") == 0) continue;
        props.push_back(layouts[rl].props[k]);
        blobs.emplace_back(in.begin() + spans[k].first, in.begin() + spans[k].second);
    }
    std::vector<XProp> ours;
    std::vector<std::vector<uint8_t>> our_blobs;
    build_props(p, ours, our_blobs);
    props.insert(props.end(), ours.begin(), ours.end());
    blobs.insert(blobs.end(), our_blobs.begin(), our_blobs.end());
    layouts[rl].props = props;
    layouts[rl].word = (uint16_t)((layouts[rl].word & 0x8000) | (props.size() & 0x7FFF));
    // names: one copy of each, in the order the layouts use them
    std::vector<std::string> names;
    std::vector<size_t> name_at;
    size_t layouts_size = 0;
    for (const XLayout& l : layouts) layouts_size += 8 + 24 * l.props.size();
    const size_t names_base = 0x10 + 4 * (size_t)count + layouts_size;
    std::vector<uint8_t> pool;
    auto name_ofs = [&](const std::string& s) -> uint32_t {
        for (size_t i = 0; i < names.size(); ++i)
            if (names[i] == s) return (uint32_t)(names_base + name_at[i] - 0x10);
        names.push_back(s);
        name_at.push_back(pool.size());
        pool.insert(pool.end(), s.begin(), s.end());
        pool.push_back(0);
        return (uint32_t)(names_base + name_at.back() - 0x10);
    };
    std::vector<uint32_t> ofs;
    for (const XLayout& l : layouts)
        for (const XProp& x : l.props) ofs.push_back(name_ofs(x.name));
    while (pool.size() % 4) pool.push_back(0);
    const size_t data_at = names_base + pool.size();
    // write
    out.clear();
    out.insert(out.end(), in.begin(), in.begin() + 8);   // magic, version
    put32(out, count);
    put32(out, (uint32_t)(data_at - 0x10));
    size_t lpos = 0x10 + 4 * (size_t)count;
    for (const XLayout& l : layouts) {
        put32(out, (uint32_t)(lpos - 0x10));
        lpos += 8 + 24 * l.props.size();
    }
    size_t oi = 0;
    for (const XLayout& l : layouts) {
        put32(out, l.dti);
        put16(out, l.word);
        put16(out, l.reserved);
        for (const XProp& x : l.props) {
            put32(out, ofs[oi++]);
            out.push_back(x.type);
            out.push_back(x.attr);
            put16(out, x.size_word);
            for (uint32_t e : x.extra) put32(out, e);
        }
    }
    out.insert(out.end(), pool.begin(), pool.end());
    std::vector<uint8_t> body;
    for (const auto& b : blobs) body.insert(body.end(), b.begin(), b.end());
    put32(out, word);
    put32(out, (uint32_t)(body.size() + 4));
    out.insert(out.end(), body.begin(), body.end());
    return true;
}

} // namespace

bool save_to_file(const std::string& path, const Props& p, std::string& error) {
    std::vector<uint8_t> in;
    {
        FILE* f = nullptr;
        if (fopen_s(&f, path.c_str(), "rb") || !f) { error = "can't open " + path; return false; }
        std::fseek(f, 0, SEEK_END);
        const long n = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        in.resize(n > 0 ? (size_t)n : 0);
        const size_t got = in.empty() ? 0 : std::fread(in.data(), 1, in.size(), f);
        std::fclose(f);
        if (got != in.size()) { error = "can't read " + path; return false; }
    }
    std::vector<uint8_t> out;
    if (!rewrite(in, p, out, error)) return false;
    const std::string bak = path + ".bak";
    if (FILE* b = nullptr; fopen_s(&b, bak.c_str(), "rb") || !b) {   // the first save keeps the original
        FILE* w = nullptr;
        if (fopen_s(&w, bak.c_str(), "wb") || !w) { error = "can't write " + bak; return false; }
        std::fwrite(in.data(), 1, in.size(), w);
        std::fclose(w);
    } else {
        std::fclose(b);
    }
    const std::string tmp = path + ".tmp";
    FILE* w = nullptr;
    if (fopen_s(&w, tmp.c_str(), "wb") || !w) { error = "can't write " + tmp; return false; }
    const size_t put = std::fwrite(out.data(), 1, out.size(), w);
    std::fclose(w);
    if (put != out.size() || !MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::remove(tmp.c_str());
        error = "can't replace " + path;
        return false;
    }
    spdlog::info("ChainFileProps: saved {} ({} bytes)", path, out.size());
    return true;
}

} // namespace chain_file_props
