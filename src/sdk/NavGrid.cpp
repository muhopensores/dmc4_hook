#include "NavGrid.hpp"
#include "Collision.hpp"
#include "Devil4.hpp"
#include "FrameHooks.hpp"
#include "TestSwitch.hpp"
#include "sMediator.hpp"
#include <spdlog/spdlog.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <limits>
#include <queue>
#include <unordered_map>
#include <vector>

namespace nav_grid {
namespace {

constexpr float kCell = 75.0f;            // cm
constexpr float kStep = 70.0f;            // the most the floor may rise or fall from one cell to the next (a 43 degree slope)
constexpr float kStair = 32.0f;           // ... and the highest single step in it
constexpr float kKnee = 45.0f, kChest = 140.0f;
constexpr float kFloorNormal = 0.6f;      // less upright than this is no floor (the game's limit is 40 degrees of slope)
constexpr float kRoom = 30.0f;            // free floor past a cell's middle: one right at a wall is none
constexpr float kTall = 380.0f;           // a TALL one's height (the Mega Scarecrow: 3.6 m, 2.4 m wide)
constexpr float kLeapOver = 200.0f;       // what a leap clears over the higher floor (the ninjas' kLeapClear)
constexpr float kLeapDown = 2600.0f, kLeapUp = 1000.0f, kLeapLow = 380.0f;
constexpr int   kLeapCells = 5;           // the farthest landing from the edge
constexpr float kFarLeap = 2800.0f;       // ... for a FAR_LEAP
constexpr size_t kMostNodes = 24000;
constexpr int kCastsGrowing = 700, kCastsLooking = 50;   // a frame
constexpr uint64_t kIdleFrames = 180;     // nobody asked for this long: it rests
constexpr uint32_t kSolid = collision::COLL_GROUND | collision::COLL_WALL | collision::COLL_DEFAULT;

constexpr int kSideX[4] = {1, -1, 0, 0}, kSideZ[4] = {0, 0, 1, -1};
constexpr int opposite(int side) { return side ^ 1; }

struct Leap { int32_t to; float cost; uint64_t closed_until[2]; bool over_gap; };   // closed for the slim, for the WIDE (see Node)
struct Node {
    int16_t x, z;
    float y;
    int32_t link[4];                      // the neighbour that can be walked to on each side, -1 = none
    uint64_t closed_until[2][4];          // an enemy got nowhere that way: not used until this frame. [1] = for the WIDE: a
                                          // slim one that is stuck closes it for both, a wide one only for the wide
    std::vector<Leap> leaps, leaps_in;    // leaps_in: `to` = where it comes from
    bool known;                           // its sides have been looked at
    bool looked_over;                     // ... and across the gaps beside it, for floors nobody has stood on yet
    bool edge, near_edge;                 // a wall or a drop beside it / one cell further
    bool roof, near_roof;                 // something less than kTall over it / over a cell beside it
};

std::vector<Node> g_nodes;
std::unordered_map<uint32_t, std::vector<int32_t>> g_columns;
std::deque<int32_t> g_queue;
std::deque<int32_t> g_look_over;          // edges to look across a gap from (somebody with FAR_LEAP found no way)
uint32_t g_room = 0xFFFFFFFF;
uint32_t g_revision = 0;                  // counts changes of the links
size_t g_look_again = 0;
uint64_t g_asked = 0;
int g_casts = 0;
bool g_complete = false;
double g_spent_ms = 0.0;

struct Field {                            // every node's way to one target
    int32_t target = -1;
    uint32_t abilities = 0, revision = 0;
    uint64_t made = 0, used = 0;
    std::vector<float> cost;
    std::vector<int32_t> next;
    std::vector<uint8_t> by_leap;
};
Field g_fields[8];                       // targets x kinds of leapers

struct Traveller {                        // an enemy under way: is it getting anywhere
    uintptr_t enemy = 0;
    uint64_t asked = 0, since = 0;
    float at[3] = {};
    uint64_t around_since = 0;           // the same for bouncing to and fro at a corner
    float around[3] = {};
    int32_t leap_from = -1, leap_to = -1;
    int leap_tries = 0;
    uint64_t leapt = 0;
};
constexpr int kTravellers = 48;
Traveller g_travellers[kTravellers];
constexpr uint64_t kNowhereFrames = 50;   // it moved less than kNowhere in this many: that way is closed for a while
constexpr float kNowhere = 45.0f;
constexpr uint64_t kPausesFrames = 180;   // ... for one that stops between its steps
constexpr uint64_t kAroundFrames = 240;   // ... and it stayed within kAround this long
constexpr float kAround = 160.0f;
constexpr uint64_t kClosedFrames = 1200;

uint32_t column_key(int x, int z) { return (static_cast<uint32_t>(static_cast<uint16_t>(x)) << 16) | static_cast<uint16_t>(z); }
int cell_of(float v) { return static_cast<int>(std::floor(v / kCell)); }
float middle(int cell) { return (static_cast<float>(cell) + 0.5f) * kCell; }

bool cast(const float* from, const float* to, bool both_sides, collision::LineResult* hit) {
    ++g_casts;
    collision::CollParam param = collision::line_param(kSolid);
    MtLineSegment line{{from[0], from[1], from[2]}, {to[0], to[1], to[2]}};
    return collision::find_intersection(&param, &line, both_sides, hit);
}
bool open(float x0, float y0, float z0, float x1, float y1, float z1) {
    const float from[3] = {x0, y0, z0}, to[3] = {x1, y1, z1};
    collision::LineResult hit{};
    return !cast(from, to, true, &hit);
}
bool floor_under(float x, float z, float top, float bottom, float* y) {
    const float from[3] = {x, top, z}, to[3] = {x, bottom, z};
    collision::LineResult hit{};
    if (!cast(from, to, false, &hit)) return false;
    if (std::fabs(collision::tri_normal(&hit).y) < kFloorNormal) return false;
    *y = hit.hitPos.y;
    return true;
}

int32_t node_at(int x, int z, float y, float within) {
    const auto column = g_columns.find(column_key(x, z));
    if (column == g_columns.end()) return -1;
    int32_t best = -1;
    for (int32_t index : column->second) {
        const float off = std::fabs(g_nodes[index].y - y);
        if (off <= within) { within = off; best = index; }
    }
    return best;
}
int32_t node_make(int x, int z, float y) {
    const int32_t there = node_at(x, z, y, 25.0f);
    if (there >= 0) return there;
    if (g_nodes.size() >= kMostNodes) return -1;
    Node node{};
    node.x = static_cast<int16_t>(x);
    node.z = static_cast<int16_t>(z);
    node.y = y;
    std::fill(std::begin(node.link), std::end(node.link), -1);
    node.edge = node.near_edge = false;
    const int32_t index = static_cast<int32_t>(g_nodes.size());
    g_nodes.push_back(std::move(node));
    g_columns[column_key(x, z)].push_back(index);
    g_queue.push_back(index);
    g_complete = false;
    return index;
}

// the cell beside `index` it can be walked to, -1 = none
int32_t walk_from(int32_t index, int side) {
    const Node node = {g_nodes[index].x, g_nodes[index].z, g_nodes[index].y};
    const int x = node.x + kSideX[side], z = node.z + kSideZ[side];
    const float x0 = middle(node.x), z0 = middle(node.z), x1 = middle(x), z1 = middle(z);
    float y = 0.0f;
    if (!floor_under(x1, z1, node.y + kStep, node.y - kStep, &y)) return -1;
    const float x2 = x1 + kSideX[side] * kRoom, z2 = z1 + kSideZ[side] * kRoom, on = (y - node.y) * kRoom / kCell;
    if (!open(x0, node.y + kKnee, z0, x2, y + on + kKnee, z2) || !open(x0, node.y + kChest, z0, x2, y + on + kChest, z2)) return -1;
    if (std::fabs(y - node.y) > kStair) {   // a slope or stairs, not one high step
        float half = 0.0f;
        if (!floor_under((x0 + x1) * 0.5f, (z0 + z1) * 0.5f, std::max(y, node.y) + 5.0f, std::min(y, node.y) - 5.0f, &half)) return -1;
        if (std::fabs(half - node.y) > kStair + 5.0f || std::fabs(half - y) > kStair + 5.0f) return -1;
    }
    return node_make(x, z, y);
}

void add_leap(int32_t from, int32_t to, float cost, bool over_gap = false) {
    for (const Leap& leap : g_nodes[from].leaps) if (leap.to == to) return;
    g_nodes[from].leaps.push_back({to, cost, {}, over_gap});
    g_nodes[to].leaps_in.push_back({from, cost, {}, over_gap});
    ++g_revision;
}

// room to land on: no deep drop right beside the point, as on a ledge a foot wide (they slipped off those, over the gap of the
// Tokyo rooftops to their death). towards = the side a leap goes off: only the ground to the left and right of it counts
bool steady(float x, float z, float y, int towards = -1) {
    constexpr float kFoot = 25.0f, kStepDown = 100.0f;
    for (int side = 0; side < 4; ++side) {
        if (towards >= 0 && (side == towards || side == opposite(towards))) continue;
        const float x1 = x + kSideX[side] * kFoot, z1 = z + kSideZ[side] * kFoot;
        const float from[3] = {x1, y + kKnee, z1}, to[3] = {x1, y - kStepDown, z1};
        collision::LineResult hit{};
        if (open(x, y + kKnee, z, x1, y + kKnee, z1) && !cast(from, to, false, &hit)) return false;   // (a wall there holds it)
    }
    return true;
}

// where a leap off this side lands
void leaps_from(int32_t index, int side) {
    const int16_t x = g_nodes[index].x, z = g_nodes[index].z;
    const float y = g_nodes[index].y, x0 = middle(x), z0 = middle(z);
    if (!steady(x0, z0, y, side)) return;   // (off the end of a narrow ledge they were pushed over its side)
    bool head_free = false;
    for (int cells = 2; cells <= kLeapCells; ++cells) {
        const float x1 = middle(x + kSideX[side] * cells), z1 = middle(z + kSideZ[side] * cells);
        if (!open(x0, y + kLeapOver, z0, x1, y + kLeapOver, z1)) return;
        if (!head_free) {
            if (!open(x0, y + kKnee, z0, x0, y + kLeapOver + 30.0f, z0)) return;
            head_free = true;
        }
        float landing = 0.0f;
        if (!floor_under(x1, z1, y + kLeapOver - 10.0f, y - kLeapDown, &landing)) continue;
        // room to stand there
        if (!open(x1, landing + kKnee, z1, x1, landing + kChest + 30.0f, z1) || !steady(x1, z1, landing)) continue;
        const int32_t to = node_make(x + kSideX[side] * cells, z + kSideZ[side] * cells, landing);
        if (to < 0) return;
        const float drop = y - landing, across = static_cast<float>(cells) * kCell;
        const float cost = across + 700.0f + std::fabs(drop) * 0.5f;
        if (-drop <= kLeapUp) add_leap(index, to, cost + (drop < 0.0f ? 300.0f : 0.0f));
        if (drop <= kLeapUp && steady(x0, z0, y)) add_leap(to, index, cost + (drop > 0.0f ? 300.0f : 0.0f));
        return;
    }
}

// floors across a gap, out to a long leap: the first one off each open side joins the grid, and grows from there
void look_over_gap(int32_t index) {
    constexpr float kEvery = 300.0f;
    const Node from = {g_nodes[index].x, g_nodes[index].z, g_nodes[index].y};
    for (int side = 0; side < 4; ++side) {
        if (g_nodes[index].link[side] >= 0) continue;
        for (float across = (kLeapCells + 1) * kCell; across <= kFarLeap; across += kEvery) {
            const int x = from.x + kSideX[side] * static_cast<int>(across / kCell), z = from.z + kSideZ[side] * static_cast<int>(across / kCell);
            float y = 0.0f;
            if (!floor_under(middle(x), middle(z), from.y + kLeapOver, from.y - kLeapUp, &y)) continue;
            if (open(middle(x), y + kKnee, middle(z), middle(x), y + kChest + 30.0f, middle(z))) node_make(x, z, y);
            break;
        }
    }
}
// queues the edges nobody has looked over from yet (one in three is enough). false = there are none left
bool look_over_gaps() {
    if (!g_look_over.empty()) return true;
    for (int32_t index = 0; index < static_cast<int32_t>(g_nodes.size()); ++index) {
        Node& node = g_nodes[index];
        if (node.looked_over || !node.edge) continue;
        node.looked_over = true;
        if ((node.x + node.z) % 3 == 0) g_look_over.push_back(index);
    }
    return !g_look_over.empty();
}

void look_around(int32_t index) {
    bool edge = false;
    for (int side = 0; side < 4; ++side) {
        const int32_t before = g_nodes[index].link[side];
        if (before >= 0 && !g_nodes[index].known) continue;   // its neighbour already found this link
        const int32_t now = walk_from(index, side);
        if (now != before) {
            g_nodes[index].link[side] = now;
            if (now >= 0) g_nodes[now].link[opposite(side)] = index;
            else if (g_nodes[before].link[opposite(side)] == index) g_nodes[before].link[opposite(side)] = -1;
            ++g_revision;
        }
        if (now < 0) {
            edge = true;
            if (!g_nodes[index].known) leaps_from(index, side);
        }
    }
    for (int side = 0; side < 4; ++side) edge = edge || g_nodes[index].link[side] < 0;
    g_nodes[index].edge = edge;
    const float x = middle(g_nodes[index].x), y = g_nodes[index].y, z = middle(g_nodes[index].z);
    g_nodes[index].roof = !open(x, y + kChest, z, x, y + kTall, z);
    g_nodes[index].known = true;
}

int diagonal(int32_t index, int side_x, int side_z) {   // round neither corner
    const Node& node = g_nodes[index];
    const int32_t over_x = node.link[side_x], over_z = node.link[side_z];
    if (over_x < 0 || over_z < 0) return -1;
    const int32_t to = g_nodes[over_x].link[side_z];
    return to >= 0 && g_nodes[over_z].link[side_x] == to ? to : -1;
}

float roughness(const Node& node, bool wide, bool tall) {   // rather a little off walls and edges
    if (tall && node.roof) return 60.0f;
    if (tall && node.near_roof) return 20.0f;
    return node.edge ? (wide ? 16.0f : 4.0f) : node.near_edge ? (wide ? 5.0f : 1.7f) : 1.0f;
}

struct FieldCosts { int made = 0; double all_ms = 0.0, most_ms = 0.0; } g_field_costs;   // for the test dump's log line
struct FieldClock {
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~FieldClock() {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        ++g_field_costs.made;
        g_field_costs.all_ms += ms;
        g_field_costs.most_ms = std::max(g_field_costs.most_ms, ms);
    }
};

void make_field(Field& field, int32_t target, uint32_t abilities, uint64_t now) {
    const FieldClock clock;
    for (Node& node : g_nodes) {
        node.near_edge = node.near_roof = false;
        for (int32_t to : node.link) {
            if (to < 0 || !g_nodes[to].known) continue;
            node.near_edge = node.near_edge || g_nodes[to].edge;
            node.near_roof = node.near_roof || g_nodes[to].roof;
        }
    }
    const size_t count = g_nodes.size();
    const bool wide = (abilities & WIDE) != 0, tall = (abilities & TALL) != 0;
    field.target = target;
    field.abilities = abilities;
    field.revision = g_revision;
    field.made = now;
    field.cost.assign(count, std::numeric_limits<float>::infinity());
    field.next.assign(count, -1);
    field.by_leap.assign(count, 0);
    using Entry = std::pair<float, int32_t>;
    std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> open_nodes;
    field.cost[target] = 0.0f;
    open_nodes.push({0.0f, target});
    // from the target outward: `from` goes to `at`
    const auto reach = [&](int32_t from, int32_t at, float cost, bool leap) {
        const float total = field.cost[at] + cost;
        if (total >= field.cost[from]) return;
        field.cost[from] = total;
        field.next[from] = at;
        field.by_leap[from] = leap ? 1 : 0;
        open_nodes.push({total, from});
    };
    while (!open_nodes.empty()) {
        const auto [cost, at] = open_nodes.top();
        open_nodes.pop();
        if (cost > field.cost[at]) continue;
        const Node& node = g_nodes[at];
        const float rough = roughness(node, wide, tall);
        for (int side = 0; side < 4; ++side) {
            const int32_t from = node.link[side];
            if (from < 0 || g_nodes[from].closed_until[wide][opposite(side)] > now) continue;
            reach(from, at, kCell * rough, false);
        }
        for (int side_x = 0; side_x < 2; ++side_x)
            for (int side_z = 2; side_z < 4; ++side_z) {
                const int32_t from = diagonal(at, side_x, side_z);
                if (from < 0) continue;
                const uint64_t* closed = g_nodes[from].closed_until[wide];
                if (closed[opposite(side_x)] <= now && closed[opposite(side_z)] <= now) reach(from, at, kCell * 1.4142f * rough, false);
            }
        if (abilities & (LEAP | LEAP_DOWN | LEAP_LOW))
            for (const Leap& leap : node.leaps_in) {
                const float rise = node.y - g_nodes[leap.to].y;
                const bool can = (abilities & LEAP) || (rise <= 0.0f ? (abilities & LEAP_DOWN) != 0 : (abilities & LEAP_LOW) && rise <= kLeapLow);
                if (can && (!leap.over_gap || (abilities & FAR_LEAP)) && leap.closed_until[wide] <= now) reach(leap.to, at, leap.cost, true);
            }
    }
}

Field& field_to(int32_t target, uint32_t abilities, uint64_t now) {
    Field* oldest = &g_fields[0];
    for (Field& field : g_fields) {
        if (field.target == target && field.abilities == abilities) {
            // links change all the time while it grows: not again every frame
            if (field.revision != g_revision && now - field.made >= 20) make_field(field, target, abilities, now);
            field.used = now;
            return field;
        }
        if (field.used < oldest->used) oldest = &field;
    }
    make_field(*oldest, target, abilities, now);
    oldest->used = now;
    return *oldest;
}

int32_t node_beside(const float* point, float height) {
    int32_t best = -1;
    float nearest = kCell * 2.0f;
    const int x = cell_of(point[0]), z = cell_of(point[2]);
    for (int dx = -2; dx <= 2; ++dx)
        for (int dz = -2; dz <= 2; ++dz) {
            const int32_t beside = node_at(x + dx, z + dz, height, 90.0f);
            const float off = std::hypot(middle(x + dx) - point[0], middle(z + dz) - point[2]);
            if (beside >= 0 && off < nearest) { nearest = off; best = beside; }
        }
    return best;
}

// the nearest new floor beside a point at its own height: it stands on the rim of one nobody has been on, half past its edge
int32_t node_make_beside(const float* point) {
    const int x = cell_of(point[0]), z = cell_of(point[2]);
    int best_x = 0, best_z = 0;
    float nearest = kCell * 1.6f, best_y = 0.0f;
    for (int dx = -1; dx <= 1; ++dx)
        for (int dz = -1; dz <= 1; ++dz) {
            const float across = middle(x + dx), along = middle(z + dz), off = std::hypot(across - point[0], along - point[2]);
            float y = 0.0f;
            if (off >= nearest || !floor_under(across, along, point[1] + 60.0f, point[1] - 60.0f, &y) ||
                !open(point[0], point[1] + kKnee, point[2], across, y + kKnee, along)) continue;
            nearest = off; best_x = x + dx; best_z = z + dz; best_y = y;
        }
    return nearest < kCell * 1.6f ? node_make(best_x, best_z, best_y) : -1;
}

// the node a point stands on (or over: a player in the air), made there if the floor is new
int32_t node_under(const float* point, float drop) {
    const int x = cell_of(point[0]), z = cell_of(point[2]);
    const int32_t here = node_at(x, z, point[1], 60.0f);
    if (here >= 0) return here;
    float floor = point[1];
    const bool found = floor_under(point[0], point[2], point[1] + 60.0f, point[1] - drop, &floor);
    if (!found || floor < point[1] - 90.0f) {   // in the air, or over a crack in the floor it stands on
        const int32_t beside = node_beside(point, point[1]);
        if (beside >= 0) return beside;
        const int32_t rim = node_make_beside(point);
        if (rim >= 0 || !found) return rim;
    }
    const int32_t below = node_at(x, z, floor, 60.0f);
    if (below >= 0) return below;
    // the middle of its square may be behind the wall it stands at, or past the edge of its roof
    float y = 0.0f;
    if (open(point[0], floor + kKnee, point[2], middle(x), floor + kKnee, middle(z)) &&
        floor_under(middle(x), middle(z), floor + 60.0f, floor - 60.0f, &y))
        return node_make(x, z, y);
    return node_beside(point, floor);
}

// a leap from where it stands: up, over and down there
bool leap_open(const float* own, int32_t landing) {
    const float x = middle(g_nodes[landing].x), z = middle(g_nodes[landing].z), y = g_nodes[landing].y;
    const float top = std::max(own[1], y) + kLeapOver;
    return open(own[0], own[1] + kKnee, own[2], own[0], top, own[2]) && open(own[0], top, own[2], x, top, z) &&
           open(x, top, z, x, y + kKnee, z);
}

// links over the narrowest gaps between floors nothing joins, a few apart from each other. All of them at once, for the state
// the grid is in. true = there are new ones
bool bridge_gaps() {
    constexpr int kSmallest = 40, kMostLinks = 3, kMostTries = 40;   // cells of a floor worth it; per two floors
    constexpr float kApart = 800.0f;
    constexpr uint64_t kAgain = 300;                                 // frames
    static uint32_t looked_revision = 0;
    static uint64_t looked_at = 0;
    const uint64_t now = frame_hooks::frames();
    if (looked_revision == g_revision || (looked_revision && now - looked_at < kAgain)) return false;
    looked_at = now;
    const auto start = std::chrono::steady_clock::now();
    // which floor each cell belongs to: what is joined both ways, on foot or by the short leaps
    const int32_t count = static_cast<int32_t>(g_nodes.size());
    std::vector<int32_t> floor_of(count, -1), sizes, open_nodes;
    for (int32_t first = 0; first < count; ++first) {
        if (floor_of[first] >= 0) continue;
        const int32_t floor = static_cast<int32_t>(sizes.size());
        sizes.push_back(0);
        floor_of[first] = floor;
        open_nodes.push_back(first);
        const auto visit = [&](int32_t index) {
            if (index >= 0 && floor_of[index] < 0) { floor_of[index] = floor; open_nodes.push_back(index); }
        };
        while (!open_nodes.empty()) {
            const int32_t at = open_nodes.back();
            open_nodes.pop_back();
            ++sizes[floor];
            for (int32_t beside : g_nodes[at].link) visit(beside);
            for (const Leap& leap : g_nodes[at].leaps)
                if (std::fabs(g_nodes[leap.to].y - g_nodes[at].y) <= kLeapUp) visit(leap.to);
        }
    }
    // a step in from the edge on both sides: room to push off and to land
    std::vector<int32_t> rims;
    for (int32_t index = 0; index < count; ++index)
        if (!g_nodes[index].edge && g_nodes[index].near_edge && sizes[floor_of[index]] >= kSmallest) rims.push_back(index);
    constexpr size_t kMostRims = 2500;                               // the work grows with its square
    if (rims.size() > kMostRims) {
        const size_t every = rims.size() / kMostRims + 1;
        size_t kept = 0;
        for (size_t index = 0; index < rims.size(); index += every) rims[kept++] = rims[index];
        rims.resize(kept);
    }
    struct Gap { float across; int32_t from, to; };
    std::unordered_map<uint64_t, std::vector<Gap>> between;          // by the two floors: each cell's nearest on the other
    for (int32_t own : rims) {
        std::unordered_map<int32_t, Gap> nearest;
        for (int32_t other : rims) {
            if (floor_of[other] <= floor_of[own] || std::fabs(g_nodes[other].y - g_nodes[own].y) > kLeapUp) continue;
            const float across = std::hypot(static_cast<float>(g_nodes[other].x - g_nodes[own].x),
                                            static_cast<float>(g_nodes[other].z - g_nodes[own].z)) * kCell;
            if (across > kFarLeap) continue;
            const auto [best, added] = nearest.try_emplace(floor_of[other], Gap{across, own, other});
            if (!added && across < best->second.across) best->second = {across, own, other};
        }
        for (const auto& [floor, gap] : nearest)
            between[(static_cast<uint64_t>(floor_of[own]) << 32) | static_cast<uint32_t>(floor)].push_back(gap);
    }
    int links = 0;
    for (auto& [floors, gaps] : between) {
        std::sort(gaps.begin(), gaps.end(), [](const Gap& a, const Gap& b) { return a.across < b.across; });
        std::vector<int32_t> used;
        int tries = 0;
        for (const Gap& gap : gaps) {
            if (static_cast<int>(used.size()) >= kMostLinks || tries >= kMostTries) break;
            const Node& own = g_nodes[gap.from];
            bool close = false;
            for (int32_t other : used)
                close = close || std::hypot(static_cast<float>(g_nodes[other].x - own.x), static_cast<float>(g_nodes[other].z - own.z)) * kCell < kApart;
            if (close) continue;
            ++tries;
            const float point[3] = {middle(own.x), own.y, middle(own.z)};
            if (!leap_open(point, gap.to)) continue;
            used.push_back(gap.from);
            add_leap(gap.from, gap.to, gap.across + 1500.0f, true);
            add_leap(gap.to, gap.from, gap.across + 1500.0f, true);
            ++links;
            if (links <= 8) spdlog::info("NavGrid: room {}: a long leap ({:.0f} {:.0f} {:.0f}) - ({:.0f} {:.0f} {:.0f})", g_room, point[0], point[1], point[2],
                         middle(g_nodes[gap.to].x), g_nodes[gap.to].y, middle(g_nodes[gap.to].z));
        }
    }
    looked_revision = g_revision;
    spdlog::info("NavGrid: room {}: {} long leaps between {} floors, {:.1f} ms", g_room, links, sizes.size(),
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    return links > 0;
}

// open floor in a straight line from a point on `from` to the middle of `to`, clear of walls but at its two ends
bool straight(const float* point, int32_t from, int32_t to, bool wide, bool tall) {
    const float x1 = middle(g_nodes[to].x), z1 = middle(g_nodes[to].z);
    const float length = std::hypot(x1 - point[0], z1 - point[2]);
    if (length < 1.0f) return from == to;
    const int steps = static_cast<int>(length / (kCell * 0.4f)) + 1;
    int32_t at = from;
    for (int step = 1; step <= steps; ++step) {
        const float share = static_cast<float>(step) / static_cast<float>(steps);
        const int x = cell_of(point[0] + (x1 - point[0]) * share), z = cell_of(point[2] + (z1 - point[2]) * share);
        const int dx = x - g_nodes[at].x, dz = z - g_nodes[at].z;
        if (!dx && !dz) continue;
        if (std::abs(dx) > 1 || std::abs(dz) > 1) return false;
        if (dx && dz) at = diagonal(at, dx > 0 ? 0 : 1, dz > 0 ? 2 : 3);
        else at = g_nodes[at].link[dx ? (dx > 0 ? 0 : 1) : (dz > 0 ? 2 : 3)];
        if (at < 0) return false;
        const float along = share * length;
        if (tall && (g_nodes[at].roof || g_nodes[at].near_roof)) return false;
        if ((g_nodes[at].edge || (wide && g_nodes[at].near_edge)) && along > kCell * 1.6f && length - along > kCell * 1.6f) return false;
    }
    return at == to;
}

void clear() {
    g_nodes.clear();
    g_columns.clear();
    g_queue.clear();
    g_look_over.clear();
    for (Field& field : g_fields) field = Field{};
    for (Traveller& traveller : g_travellers) traveller = Traveller{};
    ++g_revision;
    g_look_again = 0;
    g_complete = false;
    g_spent_ms = 0.0;
}

void dump() {   // tests: DMC4_NAV_DUMP=<folder>
    const char* folder = test_switch("DMC4_NAV_DUMP");
    if (!folder) return;
    char path[512];
    std::snprintf(path, sizeof path, "%s\\nav_%u.csv", folder, g_room);
    std::FILE* file = nullptr;
    if (fopen_s(&file, path, "w") || !file) return;
    std::fprintf(file, "x,y,z,links,edge,leaps,roof\n");
    for (const Node& node : g_nodes) {
        int links = 0;
        for (int side = 0; side < 4; ++side) links |= (node.link[side] >= 0) << side;
        std::fprintf(file, "%.1f,%.1f,%.1f,%d,%d,", middle(node.x), node.y, middle(node.z), links, node.edge);
        for (const Leap& leap : node.leaps)
            std::fprintf(file, "%.0f %.0f %.0f;", middle(g_nodes[leap.to].x), g_nodes[leap.to].y, middle(g_nodes[leap.to].z));
        std::fprintf(file, ",%d\n", node.roof);
    }
    std::fclose(file);
}

void on_frame(void*) {
    const sMediator* mediator = devil4_sdk::get_sMediator();
    const uint32_t room = mediator && mediator->player_ptr ? mediator->roomID : 0xFFFFFFFF;
    if (room != g_room) {
        clear();
        g_room = room;
        return;
    }
    if (g_nodes.empty() || frame_hooks::frames() - g_asked > kIdleFrames) return;
    if (frame_hooks::frames() % 600 == 0 && test_switch("DMC4_NAV_DUMP")) {
        spdlog::info("NavGrid: {} searches in 600 frames, {:.2f} ms each, {:.2f} at most, {} cells", g_field_costs.made,
                     g_field_costs.all_ms / std::max(1, g_field_costs.made), g_field_costs.most_ms, g_nodes.size());
        g_field_costs = {};
    }
    const auto start = std::chrono::steady_clock::now();
    g_casts = 0;
    if (!g_queue.empty()) {
        while (!g_queue.empty() && g_casts < kCastsGrowing) {
            const int32_t index = g_queue.front();
            g_queue.pop_front();
            look_around(index);
        }
    } else if (!g_look_over.empty()) {
        while (!g_look_over.empty() && g_casts < kCastsGrowing) {
            const int32_t index = g_look_over.front();
            g_look_over.pop_front();
            look_over_gap(index);
        }
    } else {
        if (!g_complete) {
            g_complete = true;
            size_t leaps = 0;
            for (const Node& node : g_nodes) leaps += node.leaps.size();
            spdlog::info("NavGrid: room {}: {} cells, {} leaps{}, {:.0f} ms in all", g_room, g_nodes.size(), leaps,
                         g_nodes.size() >= kMostNodes ? " (full)" : "", g_spent_ms);
            dump();
        }
        while (g_casts < kCastsLooking) {
            if (g_look_again >= g_nodes.size()) g_look_again = 0;
            look_around(static_cast<int32_t>(g_look_again++));
        }
    }
    g_spent_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

bool ready() {
    static const bool installed = [] {
        const char* off = test_switch("DMC4_NAV");
        if (off && off[0] == '0') return false;
        return frame_hooks::install() && frame_hooks::add(frame_hooks::FRAME_END, &on_frame, nullptr, "NavGrid") > 0;
    }();
    return installed;
}

Traveller& traveller_of(uintptr_t enemy, uint64_t now) {
    Traveller* oldest = &g_travellers[0];
    for (Traveller& traveller : g_travellers) {
        if (traveller.enemy == enemy) return traveller;
        if (traveller.asked < oldest->asked) oldest = &traveller;
    }
    *oldest = Traveller{};
    oldest->enemy = enemy;
    oldest->since = now;
    return *oldest;
}

void close_walk(int32_t from, int32_t to, bool wide, uint64_t now) {
    for (int side = 0; side < 4; ++side) {
        const int32_t beside = g_nodes[from].link[side];
        if (beside < 0) continue;
        // a diagonal goes over two cells: both ways round are closed
        bool over = beside == to;
        for (int32_t further : g_nodes[beside].link) over = over || further == to;
        if (over) for (int body = wide; body < 2; ++body) g_nodes[from].closed_until[body][side] = now + kClosedFrames;
    }
    ++g_revision;
}
void close_leap(int32_t from, int32_t to, bool wide, uint64_t now) {
    for (int body = wide; body < 2; ++body) {
        for (Leap& leap : g_nodes[from].leaps) if (leap.to == to) leap.closed_until[body] = now + kClosedFrames;
        for (Leap& leap : g_nodes[to].leaps_in) if (leap.to == from) leap.closed_until[body] = now + kClosedFrames;
    }
    ++g_revision;
}

} // namespace

Way way_to(uintptr_t enemy, const float* target, uint32_t abilities, float* out3) {
    if (!enemy || !target || !out3 || !ready()) return UNKNOWN;
    const uint64_t now = frame_hooks::frames();
    g_asked = now;
    if (g_room == 0xFFFFFFFF) return UNKNOWN;
    const float* own = reinterpret_cast<const float*>(enemy + 0x30);
    int32_t from = node_under(own, abilities & FLIES ? 600.0f : 90.0f);
    const int32_t to = node_under(target, 3000.0f);
    if (from < 0 || to < 0) return UNKNOWN;

    Traveller& traveller = traveller_of(enemy, now);
    const bool asked_before = now - traveller.asked <= 2 && !(abilities & STANDS);
    const uint64_t patience = abilities & PAUSES ? kPausesFrames : kNowhereFrames;
    abilities &= ~static_cast<uint32_t>(STANDS | PAUSES | FLIES);
    const bool wide = (abilities & WIDE) != 0, tall = (abilities & TALL) != 0;
    traveller.asked = now;
    // the same cell: there is no next one to go to, and straight() says no to one standing past the cell's rim
    if (from == to || straight(own, from, to, wide, tall)) {
        traveller.since = traveller.around_since = now;
        std::copy(own, own + 3, traveller.at);
        for (int axis = 0; axis < 3; ++axis) out3[axis] = target[axis];
        return DIRECT;
    }
    Field& field = field_to(to, abilities, now);
    if (static_cast<size_t>(from) >= field.cost.size()) return UNKNOWN;   // newer than the field
    if (!std::isfinite(field.cost[from])) {
        if (!g_complete || field.revision != g_revision) return UNKNOWN;
        if ((abilities & FAR_LEAP) && (look_over_gaps() || bridge_gaps())) return UNKNOWN;   // the next search knows them
        return NO_WAY;
    }

    // getting nowhere: the way ahead is closed for a while
    if (!asked_before || std::hypot(own[0] - traveller.around[0], own[2] - traveller.around[2]) > kAround) {
        traveller.around_since = now;
        std::copy(own, own + 3, traveller.around);
    }
    if (!asked_before || std::hypot(own[0] - traveller.at[0], own[2] - traveller.at[2]) > kNowhere) {
        traveller.since = now;
        std::copy(own, own + 3, traveller.at);
    }
    if (now - traveller.since > patience || now - traveller.around_since > kAroundFrames) {
        traveller.since = traveller.around_since = now;
        int32_t at = from;
        int32_t leap_at = from;   // the leap it can't get to rather than the floor before it
        for (int hop = 0; hop < 4 && leap_at >= 0 && !field.by_leap[leap_at]; ++hop) leap_at = field.next[leap_at];
        if (leap_at >= 0 && field.by_leap[leap_at]) close_leap(leap_at, field.next[leap_at], wide, now);
        else for (int hop = 0; hop < 3 && field.next[at] >= 0; ++hop) {
            close_walk(at, field.next[at], wide, now);
            at = field.next[at];
        }
        make_field(field, to, abilities, now);
        if (!std::isfinite(field.cost[from])) return UNKNOWN;
    }

    // the farthest cell of the way it can go straight to; a leap starts a little before the edge, where the stage lets it stand
    int32_t aim = field.next[from], at = from;
    if (aim < 0) return UNKNOWN;
    for (int hop = 0; hop < 18 && at >= 0; ++hop) {
        const int32_t next = field.next[at];
        if (next < 0) break;
        if (field.by_leap[at]) {
            const Node& edge = g_nodes[at];
            // from where it is: a wall beside the edge keeps it over a metre off
            if (std::hypot(middle(edge.x) - own[0], middle(edge.z) - own[2]) > 240.0f || !leap_open(own, next)) break;
            if (traveller.leap_from == at && traveller.leap_to == next && now - traveller.leapt > 20) ++traveller.leap_tries;
            if (traveller.leap_from != at || traveller.leap_to != next) traveller.leap_tries = 0;
            traveller.leap_from = at;
            traveller.leap_to = next;
            traveller.leapt = now;
            if (traveller.leap_tries >= 2) {   // it has leapt twice and is still here
                close_leap(at, next, wide, now);
                traveller.leap_tries = 0;
                return UNKNOWN;
            }
            out3[0] = middle(g_nodes[next].x);
            out3[1] = g_nodes[next].y;
            out3[2] = middle(g_nodes[next].z);
            traveller.since = now;
            return LEAP_TO;
        }
        if (straight(own, from, next, wide, tall)) aim = next;
        at = next;
    }
    out3[0] = middle(g_nodes[aim].x);
    out3[1] = g_nodes[aim].y;
    out3[2] = middle(g_nodes[aim].z);
    return WALK;
}

} // namespace nav_grid
