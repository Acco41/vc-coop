// Ambient peds synced between the coop clients (M7 S3; plan in COOP_PLAN.md M7,
// evidence in RESEARCH.md §9.10). Each client's own CPopulation generates the
// peds; the server is registrar, density arbiter and culler:
// - A client offers every ped GTA made (AMBIENT_PED). The server refuses it if
//   the area is full (the client then deletes it), else gives it a key and
//   makes the offering client its owner.
// - The owner runs GTA's AI and reports the ped 4 times a second
//   (AMBIENT_PED_STATES); the server relays that to the other coop clients.
// - Every coop client within PED_STREAM_IN of a ped holds a puppet (a script
//   ped steered to the reported position, AMBIENT_PED_SET with owner 0).
// - Ownership moves to the nearest player with a hysteresis, like VC:MP's
//   unoccupied-vehicle reporter; a ped nobody is near is deleted everywhere.
// - Damage a puppet takes goes to the owner (AMBIENT_PED_DAMAGE).
#include "ambient_peds.hpp"

#include <cmath>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "../../shared/coop_protocol.hpp"
#include "world.hpp"

namespace ambient_peds {
namespace {

constexpr float PED_AREA = 60.0f;        // density radius
int peds_per_area = 42;                  // 25 * the /ambient multiplier + 5 (SP's MaxNumberOfPedsInUse is 25 * multiplier)
constexpr int PEDS_MAX = 120;            // the ped pool is 140 and players take slots too
constexpr float PED_STREAM_IN = 150.0f;  // a client within this gets a puppet
constexpr float PED_STREAM_OUT = 200.0f; // and loses it beyond this
constexpr float PED_CULL = 100.0f;       // no player within this: the ped goes (GTA's own culling is closer)
constexpr float OWNER_HYSTERESIS = 10.0f;
constexpr size_t STATE_SIZE = 21;        // f32 x, y, z, heading, i32 health, u8 flags (after the key)

PluginFuncs* vc = nullptr;
const std::set<int32_t>* coop = nullptr;

struct Ped {
    int32_t owner;
    int32_t model;
    uint8_t state[STATE_SIZE];
    std::set<int32_t> known;   // clients that hold a copy (the owner included)
    float x() const { float v; std::memcpy(&v, state, 4); return v; }
    float y() const { float v; std::memcpy(&v, state + 4, 4); return v; }
    float z() const { float v; std::memcpy(&v, state + 8, 4); return v; }
    bool dead() const { return state[20] & 1; }
};
std::map<uint32_t, Ped> peds;
uint32_t next_key = 1, seq = 0;

void send(int32_t player, coop_protocol::Type type, const std::string& payload) {
    std::string msg(coop_protocol::MAGIC, 4);
    msg += char(type);
    msg += payload;
    vc->SendClientScriptData(player, msg.data(), msg.size());
}

void put(std::string& s, const void* v, size_t n) { s.append(static_cast<const char*>(v), n); }

void send_set(int32_t player, uint32_t key, const Ped& ped) {
    std::string out;
    ++seq;
    put(out, &seq, 4), put(out, &key, 4), put(out, &ped.model, 4);
    out += char(player == ped.owner);
    put(out, ped.state, STATE_SIZE);
    send(player, coop_protocol::AMBIENT_PED_SET, out);
}

void send_remove(int32_t player, uint32_t key) {
    std::string out;
    ++seq;
    put(out, &seq, 4), put(out, &key, 4);
    send(player, coop_protocol::AMBIENT_PED_REMOVE, out);
}

// Spawned coop clients and where they are.
struct Where { int32_t id; float x, y, z; };
std::vector<Where> coop_positions() {
    std::vector<Where> out;
    for (int32_t p : *coop) {
        Where w{p, 0, 0, 0};
        if (vc->IsPlayerConnected(p) && vc->IsPlayerSpawned(p) && vc->GetPlayerPosition(p, &w.x, &w.y, &w.z) == vcmpErrorNone)
            out.push_back(w);
    }
    return out;
}

float dist(const Where& w, const Ped& p) { return std::hypot(w.x - p.x(), w.y - p.y(), w.z - p.z()); }

void erase(std::map<uint32_t, Ped>::iterator it, int32_t except, const char* why) {
    for (int32_t p : it->second.known)
        if (p != except && coop->count(p)) send_remove(p, it->first);
    static int logged = 0;
    if (logged < 200 && ++logged) coop::log("[coop] ambient ped %u removed: %s (%zu left)", it->first, why, peds.size() - 1);
    peds.erase(it);
}

}  // namespace

void set_multiplier(float m) { peds_per_area = int(25 * m) + 5; }

void init(PluginFuncs* funcs, const std::set<int32_t>* coop_clients) {
    vc = funcs;
    coop = coop_clients;
}

void on_offer(int32_t player, const uint8_t* p, size_t n) {
    if (n < 24) return;
    uint32_t handle;
    int32_t model;
    float xyz[3], heading;
    std::memcpy(&handle, p, 4), std::memcpy(&model, p + 4, 4), std::memcpy(xyz, p + 8, 12), std::memcpy(&heading, p + 20, 4);
    const char* why = "";
    int near = 0;
    for (const auto& [key, ped] : peds)
        if (!ped.dead() && std::hypot(ped.x() - xyz[0], ped.y() - xyz[1]) < PED_AREA) ++near;
    uint32_t key = 0;
    if (model < 7 || model > 300 || !std::isfinite(xyz[0]) || !std::isfinite(xyz[1]) || !std::isfinite(xyz[2]) || !std::isfinite(heading))
        why = "bad data";   // models 1..6 are the emergency services (cops come with S4)
    else if (near >= peds_per_area || int(peds.size()) >= PEDS_MAX)
        why = "density";
    else
        key = next_key++;
    if (key) {
        Ped& ped = peds[key];
        ped.owner = player;
        ped.model = model;
        const int32_t health = 100;
        const uint8_t flags = 0;
        std::memcpy(ped.state, xyz, 12), std::memcpy(ped.state + 12, &heading, 4), std::memcpy(ped.state + 16, &health, 4);
        ped.state[20] = flags;
        ped.known.insert(player);
    }
    static int logged = 0;
    if (logged < 200 && ++logged)
        coop::log("[coop] ambient ped from %d: model %d at (%.0f, %.0f, %.0f) -> %s%s (%d near, %zu total)", player, model, xyz[0], xyz[1],
                  xyz[2], key ? "key " : "refused, ", key ? std::to_string(key).c_str() : why, near, peds.size());
    std::string reply;
    put(reply, &handle, 4), put(reply, &key, 4);
    send(player, coop_protocol::AMBIENT_PED_ACK, reply);
    // The other clients get their puppets on the next tick (streaming).
}

void on_states(int32_t player, const uint8_t* p, size_t n) {
    if (n < 1 || n != 1 + p[0] * (4 + STATE_SIZE)) return;
    std::string relay;
    ++seq;
    put(relay, &seq, 4);
    relay += '\0';
    int count = 0;
    for (int i = 0; i < p[0]; ++i) {
        const uint8_t* e = p + 1 + i * (4 + STATE_SIZE);
        uint32_t key;
        std::memcpy(&key, e, 4);
        auto it = peds.find(key);
        if (it == peds.end() || it->second.owner != player) continue;   // a report from before an ownership change
        if (e[4 + 20] & 4) {
            erase(it, player, "gone on its owner's game");
            continue;
        }
        std::memcpy(it->second.state, e + 4, STATE_SIZE);
        put(relay, e, 4 + STATE_SIZE);
        ++count;
    }
    if (!count) return;
    relay[4] = char(count);
    for (int32_t c : *coop)
        if (c != player) send(c, coop_protocol::AMBIENT_PED_STATES, relay);
}

void on_damage(int32_t player, const uint8_t* p, size_t n) {
    if (n < 1 || n != 1 + p[0] * 9u) return;
    for (int i = 0; i < p[0]; ++i) {
        const uint8_t* e = p + 1 + i * 9;
        uint32_t key;
        std::memcpy(&key, e, 4);
        auto it = peds.find(key);
        if (it == peds.end() || it->second.owner == player || !coop->count(it->second.owner)) continue;
        std::string out(1, char(1));
        put(out, e, 9);
        send(it->second.owner, coop_protocol::AMBIENT_PED_DAMAGE, out);
    }
}

void tick(double real_ms) {
    static double next = 0;
    if (real_ms < next || peds.empty()) return;
    next = real_ms + 500;
    const std::vector<Where> where = coop_positions();
    for (auto it = peds.begin(); it != peds.end();) {
        Ped& ped = it->second;
        for (auto k = ped.known.begin(); k != ped.known.end();)   // players who left
            k = coop->count(*k) ? std::next(k) : ped.known.erase(k);
        const Where* nearest = nullptr;
        float near_d = 1e9f, owner_d = 1e9f;
        for (const Where& w : where) {
            const float d = dist(w, ped);
            if (d < near_d) near_d = d, nearest = &w;
            if (w.id == ped.owner) owner_d = d;
        }
        const bool owner_here = coop->count(ped.owner) > 0;
        if (!nearest || near_d > PED_CULL) {
            auto gone = it++;
            erase(gone, -1, "no player near");
            continue;
        }
        if (!owner_here && ped.dead()) {
            auto gone = it++;
            erase(gone, -1, "dead, owner left");
            continue;
        }
        // Streaming: puppets for clients that came near, none for those far away.
        for (const Where& w : where) {
            const float d = dist(w, ped);
            if (d < PED_STREAM_IN && !ped.known.count(w.id)) {
                ped.known.insert(w.id);
                send_set(w.id, it->first, ped);
            } else if (d > PED_STREAM_OUT && ped.known.count(w.id) && w.id != ped.owner) {
                ped.known.erase(w.id);
                send_remove(w.id, it->first);
            }
        }
        // Ownership: the nearest player, unless the owner is not much further.
        if (!ped.dead() && nearest->id != ped.owner && (!owner_here || owner_d > near_d + OWNER_HYSTERESIS)) {
            const int32_t old = ped.owner;
            ped.owner = nearest->id;
            ped.known.insert(ped.owner);
            send_set(ped.owner, it->first, ped);
            if (owner_here) send_set(old, it->first, ped);
            static int logged = 0;
            if (logged < 100 && ++logged)
                coop::log("[coop] ambient ped %u: owner %d -> %d (%.0f / %.0f u)", it->first, old, ped.owner, owner_d, near_d);
        }
        ++it;
    }
}

void clear() {
    const size_t n = peds.size();
    for (const auto& [key, ped] : peds)
        for (int32_t p : ped.known)
            if (coop->count(p)) send_remove(p, key);
    peds.clear();
    if (n) coop::log("[coop] ambient peds cleared: %zu", n);
}

}  // namespace ambient_peds
