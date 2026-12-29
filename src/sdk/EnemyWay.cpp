#include "EnemyWay.hpp"
#include "Devil4.hpp"
#include "FrameHooks.hpp"
#include "NavGrid.hpp"
#include "TestSwitch.hpp"
#include "../utility/FunctionHook.hpp"
#include "sMediator.hpp"
#include <Windows.h>
#include <spdlog/spdlog.h>
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <memory>

namespace enemy_way {
namespace {

template <typename T> T& at(uintptr_t object, uintptr_t offset) { return *reinterpret_cast<T*>(object + offset); }

// ---- the game's ----
constexpr uintptr_t kEnemyMove = 0x7308B0;      // uEnemy::move, slot 6 of every class below
constexpr int kMoveSlot = 6;
constexpr uintptr_t kNearestNode = 0x475C00;    // the node nearest to a point: edi = the route, xmm0 = how far, stack: point, ray test
constexpr uintptr_t kPos = 0x30, kTargetUnit = 0x14B4, kUnitFlags = 0x04, kState = 0x14, kActorStatus = 0xEA8;
// uCollisionMgr::mFall: the stage step 0x513B60 leaves the ledge walls (special 0x10000000) out. It looks for them along the
// last movement, 10 / distance^2 long: one that hardly moves under a porch finds the wall of the porch's edge over its head,
// is held by it, moves even less and stays there. The grid's way keeps to the floor, so it isn't needed on it
constexpr uintptr_t kOverLedges = 0x3C;

enum Link : uint32_t { WALK = 0, DOWN = 1, DOWN_4M = 2, UP_4M = 4, UP_10M = 8 };   // SE's ROUTE_LINK_ATTRIBUTE

struct Routed {
    uintptr_t vtable;
    uintptr_t route;            // its rRouteNode pointer
    uintptr_t stage;            // its uCollisionMgr (body for the stage, radius x height as read: +0x140, +0x150, +0x160)
    uint32_t abilities;
    Link down, up_low, up_high; // what its code jumps at (its link mask)
    uint8_t walking[3];         // the states it walks its way in (+0x14)
};
constexpr uint32_t kHigh = nav_grid::LEAP, kLow = nav_grid::LEAP_DOWN | nav_grid::LEAP_LOW, kScarecrow = nav_grid::LEAP_DOWN | nav_grid::PAUSES;
constexpr Routed kRouted[] = {
    {0xBC9D68, 0x1B80, 0x1600, kScarecrow, DOWN, WALK, WALK, {70, 72}},  // em000 Scarecrow (leg), 70 x 170
    {0xBCA960, 0x1B80, 0x1600, kScarecrow, DOWN, WALK, WALK, {70, 72}},  // em001 Scarecrow (arm), 70 x 170
    {0xBCAF30, 0x1B80, 0x1600, kScarecrow | nav_grid::WIDE | nav_grid::TALL, DOWN, WALK, WALK, {70, 72}},   // em003 Mega Scarecrow, 120 x 360
    {0xBCB6A8, 0x3A18, 0x1840, kHigh | nav_grid::WIDE | nav_grid::FLIES, DOWN, UP_4M, UP_10M, {18, 19, 35}},  // em005 Bianco Angelo, 60 x 250
    {0xBCC658, 0x3A18, 0x1840, kHigh | nav_grid::WIDE | nav_grid::FLIES, DOWN, UP_4M, UP_10M, {18, 19, 35}},  // em006 Alto Angelo, 60 x 250
    {0xBCEA90, 0x1FF8, 0x1720, kHigh | nav_grid::WIDE, DOWN, UP_4M, UP_10M, {32}},        // em011 Assault, 75 x 175
    {0xBD11B0, 0x8244, 0x7BD0, kLow, DOWN_4M, UP_4M, UP_4M, {10, 13}},   // em017 Basilisk, 50 x 100
};
constexpr uint8_t kWanders = 78;                // a Scarecrow nobody has found yet, from node to node of its room (0x55AEA0)
constexpr float kLowLeap = 400.0f;              // up to here the lower of its two jumps

// ---- a route of two nodes in the game's layout ----
struct Node {                                   // rRouteNode::nodeData, 0x140
    uint8_t head[0x10];
    float low[4], high[4];
    uint16_t links, id;
    int32_t hit_flag, attribute;
    struct { uint32_t flags; float cost; uint16_t to, pad; uint32_t attribute; } link[16];
    uint8_t rest[4];
};
static_assert(sizeof(Node) == 0x140 && offsetof(Node, link) == 0x3C);
struct alignas(16) Route {                      // the parts of rRouteNode its readers use
    uint8_t head[0x70];
    uint32_t nodes;                             // +0x70
    uint8_t between[0x10];
    Node* data;                                 // +0x84
    uint8_t rest[0x08];
    // ours
    Node node[2];
    uintptr_t enemy;
    uint64_t used;
    float own[3];
    bool direct;
    bool walks;                                 // it walks the grid's way
    bool round;                                 // there is no straight way to the target, and it is far off
};
static_assert(offsetof(Route, nodes) == 0x70 && offsetof(Route, data) == 0x84);
constexpr int kRoutes = 64;
Route g_routes[kRoutes];

bool ours(const void* route) {
    return reinterpret_cast<uintptr_t>(route) - reinterpret_cast<uintptr_t>(&g_routes[0]) < sizeof(g_routes);
}

Route* route_of(uintptr_t enemy, uint64_t now) {
    Route* oldest = nullptr;
    for (Route& route : g_routes) {
        if (route.enemy == enemy && now - route.used <= 60) return &route;
        // (a request for a route may still wait in the game's queue for a few frames)
        if (now - route.used > 60 || !route.enemy) if (!oldest || route.used < oldest->used) oldest = &route;
    }
    if (!oldest) return nullptr;
    *oldest = Route{};
    oldest->enemy = enemy;
    oldest->nodes = 2;
    oldest->data = oldest->node;
    for (uint16_t index = 0; index < 2; ++index) {
        oldest->node[index].id = index;
        oldest->node[index].hit_flag = 2;       // RN_CONTACT_GROUND, as in every file
    }
    return oldest;
}

void place(Node& node, const float* floor, float reach, float below, float above) {
    node.low[0] = floor[0] - reach;  node.high[0] = floor[0] + reach;
    node.low[1] = floor[1] - below;  node.high[1] = floor[1] + above;
    node.low[2] = floor[2] - reach;  node.high[2] = floor[2] + reach;
}

const float* target_of(uintptr_t enemy) {       // uEnemy::getTargetEnemyPos 0x7360C0
    if (const uintptr_t unit = at<uintptr_t>(enemy, kTargetUnit)) {
        const uint32_t life = at<uint32_t>(unit, kUnitFlags) & 7;
        if (life != 1 && life != 2) return &at<float>(unit, kPos);
    }
    const sMediator* mediator = devil4_sdk::get_sMediator();
    return mediator && mediator->player_ptr ? &at<float>((uintptr_t)mediator->player_ptr, kPos) : nullptr;
}

// ---- the node nearest to a point, on a route of ours: its own (0) or the next one (1) ----
// The game's takes the nearest box with nothing between, up to 10 m off; the player is farther here, or behind a wall
int __cdecl nearest_id(Route* route, const float* point) {
    const float across = std::hypot(point[0] - route->own[0], point[2] - route->own[2]);
    const bool own = across < 100.0f && std::fabs(point[1] - route->own[1]) < 300.0f;
    return own || route->direct ? 0 : 1;
}

uintptr_t g_first_route = 0, g_past_routes = 0;
uintptr_t g_nearest_original = 0;
std::unique_ptr<FunctionHook> g_nearest_hook;
__declspec(naked) void nearest_detour() {
    __asm {
        cmp  edi, g_first_route
        jb   games
        cmp  edi, g_past_routes
        jae  games
        push ecx
        push edx
        mov  eax, [esp + 0Ch]                   // the point
        push eax
        push edi
        call nearest_id
        add  esp, 8
        pop  edx
        pop  ecx
        ret  8
    games:
        jmp  g_nearest_original
    }
}

using Move = void(__thiscall*)(uintptr_t enemy);

const Routed* routed(uintptr_t enemy) {
    const uintptr_t vtable = at<uintptr_t>(enemy, 0);
    for (const Routed& entry : kRouted) if (entry.vtable == vtable) return &entry;
    return nullptr;
}

bool walks(uintptr_t enemy, const Routed& kind) {
    const uint8_t state = at<uint8_t>(enemy, kState);
    return state && std::find(std::begin(kind.walking), std::end(kind.walking), state) != std::end(kind.walking);
}

// the grid's way as its route for this move. nullptr = the room's own
Route* route_for(uintptr_t enemy, const Routed& kind, uint64_t now) {
    const float* target = target_of(enemy);
    if (!target) return nullptr;
    Route* route = route_of(enemy, now);
    if (!route) return nullptr;
    float next[3] = {};
    const uint8_t state = at<uint8_t>(enemy, kState);
    if (state == kWanders && (kind.abilities & nav_grid::PAUSES)) return nullptr;
    const bool walking = walks(enemy, kind);
    nav_grid::Way way = nav_grid::way_to(enemy, target, kind.abilities | (walking ? 0u : nav_grid::STANDS), next);
    static const bool log = test_switch("DMC4_ENEMY_WAY_LOG") != nullptr;
    if (log && now % 30 == 0)
        spdlog::info("EnemyWay: {:x} state {} way {} from {:.0f} {:.0f} {:.0f} to {:.0f} {:.0f} {:.0f} by {:.0f} {:.0f} {:.0f}", enemy, state, static_cast<int>(way),
                     at<float>(enemy, kPos), at<float>(enemy, kPos + 4), at<float>(enemy, kPos + 8), target[0], target[1], target[2], next[0], next[1], next[2]);
    const float* own = &at<float>(enemy, kPos);
    if (way != nav_grid::DIRECT && way != nav_grid::WALK && way != nav_grid::LEAP_TO) {
        // Without a route a Scarecrow hangs about, but the others' runs end only with their route: they would run on the spot
        // for good. The node it is at = the target's: the route is over, and so is the run
        if (!walking || (kind.abilities & nav_grid::PAUSES)) return nullptr;
        way = nav_grid::DIRECT;
        std::copy(own, own + 3, next);
        route->walks = false;
    } else {
        route->walks = walking;
    }
    if ((kind.abilities & nav_grid::FLIES) && at<uint32_t>(enemy, kActorStatus) == 2) {   // in the air: over that floor, no leap
        next[1] = std::max(next[1] + 150.0f, std::min(own[1], next[1] + 400.0f));
        if (way == nav_grid::LEAP_TO) way = nav_grid::WALK;
    }
    route->used = now;
    std::copy(own, own + 3, route->own);
    route->direct = way == nav_grid::DIRECT;
    route->round = !route->direct && std::hypot(target[0] - own[0], target[2] - own[2]) > 800.0f;
    place(route->node[1], next, 75.0f, 0.0f, 100.0f);
    // Walking, the node it is at holds it but has its middle at the next one: while a request waits in the queue they head
    // for the middle of their own node (sub_55D680), and a Scarecrow keeps that heading for the whole step. Leaping, it is where
    // it stands: it has reached it, and the link's kind makes it leap
    Node& from = route->node[0];
    if (way == nav_grid::LEAP_TO) place(from, own, 150.0f, 50.0f, 150.0f);
    else {
        for (int axis = 0; axis < 3; axis += 2) {
            const float reach = std::fabs(own[axis] - next[axis]) + 150.0f;
            from.low[axis] = next[axis] - reach;
            from.high[axis] = next[axis] + reach;
        }
        const bool flies = (kind.abilities & nav_grid::FLIES) != 0;   // the Angelos head for a box's floor
        from.low[1] = flies ? next[1] : std::min(own[1], next[1]) - 50.0f;
        from.high[1] = std::max(own[1], next[1]) + 150.0f;
    }
    const float rise = next[1] - own[1];
    from.links = 1;
    from.link[0] = {0, 100.0f, 1, 0, WALK};
    if (way == nav_grid::LEAP_TO) from.link[0].attribute = rise <= 0.0f ? kind.down : rise <= kLowLeap ? kind.up_low : kind.up_high;
    return route;
}

// The Assault only runs its route (32) while it is off the screen: on it, it hops straight at the player (8, 19), at the wall of a
// house too. No straight way = the run (as its own 0x5B51FD asks for it)
constexpr uintptr_t kAssault = 0xBCEA90, kPhase = 0x15, kNextState = 0xEA0;
constexpr uint8_t kAssaultRuns = 32;
void round_the_house(uintptr_t enemy) {
    const auto hop = [](uint8_t state) { return state == 8 || state == 19; };
    if (hop(at<uint8_t>(enemy, kNextState))) at<uint32_t>(enemy, kNextState) = kAssaultRuns;
    else if (hop(at<uint8_t>(enemy, kState)) && at<uint8_t>(enemy, kPhase) == 0) at<uint8_t>(enemy, kState) = kAssaultRuns;
}

constexpr uint8_t kOurs = 2;                     // their jumps set (1) and clear that switch themselves: only ours is taken back

void __fastcall move(uintptr_t enemy, void*) {
    const Move original = reinterpret_cast<Move>(kEnemyMove);
    const Routed* kind = routed(enemy);
    const uint64_t now = frame_hooks::frames();
    Route* route = kind ? route_for(enemy, *kind, now) : nullptr;
    if (!route) {
        if (kind && at<uint8_t>(enemy, kind->stage + kOverLedges) == kOurs) at<uint8_t>(enemy, kind->stage + kOverLedges) = 0;
        original(enemy);
        return;
    }
    uint8_t& over = at<uint8_t>(enemy, kind->stage + kOverLedges);
    if (route->walks) over = kOurs;
    else if (over == kOurs) over = 0;
    uintptr_t& field = at<uintptr_t>(enemy, kind->route);
    const uintptr_t rooms = field;
    field = reinterpret_cast<uintptr_t>(route);
    original(enemy);
    if (kind->vtable == kAssault && route->round) round_the_house(enemy);
    if (route->walks && walks(enemy, *kind)) over = kOurs;            // (its walk clears it)
    else if (over == kOurs) over = 0;
    if (field == reinterpret_cast<uintptr_t>(route)) field = rooms;   // (its setup may have loaded another)
}

bool patch(uintptr_t vtable) {
    uintptr_t* slot = reinterpret_cast<uintptr_t*>(vtable) + kMoveSlot;
    if (*slot != kEnemyMove) {
        spdlog::warn("EnemyWay: slot 6 of {:x} is {:x}, not uEnemy::move: left alone", vtable, *slot);
        return false;
    }
    DWORD before = 0;
    if (!VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &before)) return false;
    *slot = reinterpret_cast<uintptr_t>(&move);
    VirtualProtect(slot, sizeof *slot, before, &before);
    return true;
}

} // namespace

bool install() {
    static const bool installed = [] {
        const char* off = test_switch("DMC4_ENEMY_WAY");
        if (off && off[0] == '0') return false;
        g_first_route = reinterpret_cast<uintptr_t>(&g_routes[0]);
        g_past_routes = g_first_route + sizeof(g_routes);
        g_nearest_hook = std::make_unique<FunctionHook>(kNearestNode, reinterpret_cast<uintptr_t>(&nearest_detour));
        if (!g_nearest_hook->create()) {
            spdlog::error("EnemyWay: can't hook the nearest node (0x475C00): the game's enemies keep the rooms' routes");
            return false;
        }
        g_nearest_original = g_nearest_hook->get_original();
        bool all = true;
        for (const Routed& kind : kRouted) all = patch(kind.vtable) && all;
        return all;
    }();
    return installed;
}

} // namespace enemy_way
