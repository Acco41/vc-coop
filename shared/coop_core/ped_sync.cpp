// See ped_sync.hpp.
#include "ped_sync.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace coop_core {

Game* game = nullptr;

static std::set<int32_t> frozen_cars, frozen_peds;   // held by far_hold (below, with standin_hold)
static void ped_hold(int32_t ped, const float* xyz);   // below, with standin_hold

bool creates_ped(uint16_t opcode) {
    return opcode == 0x009A || opcode == 0x0129 || opcode == 0x01C8 || opcode == 0x0376 || opcode == 0x0560 ||
           opcode == 0x0561;
}

// Runs one command; outputs land in locals 0.., a condition's
// result in *cond. False if it faulted.
bool scm_run(const ScmCode& c, int32_t* outs, int count, bool* cond) {
    int32_t locals[16];
    bool c_ = false;
    if (!game->run(c.b, locals, &c_)) return false;
    if (outs) std::memcpy(outs, locals, size_t(count) * 4);
    if (cond) *cond = c_;
    return true;
}

// ---- ped sync (PED_TICK / PED_STATE / PED_DAMAGE) ----------------------------
// The newest ped created into shadow key `key`, or null. ponytail: a reused
// variable leaves the older ped's entry behind; newest wins, the stale one is
// only let go of at cleanup.
CreatedPed* find_ped(uint32_t key) {
    for (auto it = created_peds.rbegin(); it != created_peds.rend(); ++it)
        if (it->key == key) return &*it;
    return nullptr;
}

// `opcode` handle args... then `outs` locals (read back into out). Floats are
// passed and read as their bits. The condition, or -1 if the game faulted.
int ped_command(uint16_t opcode, int32_t handle, const int32_t* args, int nargs, int32_t* out, int outs) {
    uint8_t code[64] = {uint8_t(opcode), uint8_t(opcode >> 8), 1};
    std::memcpy(code + 3, &handle, 4);
    size_t at = 7;
    for (int i = 0; i < nargs; ++i, at += 5) {
        code[at] = 1;   // ARGUMENT_INT32
        std::memcpy(code + at + 1, &args[i], 4);
    }
    for (int i = 0; i < outs; ++i, at += 3) code[at] = 3, code[at + 1] = uint8_t(i);   // ARGUMENT_LOCALVAR i
    int32_t locals[16];
    bool cond = false;
    if (!game->run(code, locals, &cond)) return -1;
    if (outs) std::memcpy(out, locals, 4 * outs);
    return cond;
}

int32_t float_bits(float f) {
    int32_t v;
    std::memcpy(&v, &f, 4);
    return v;
}


// A ped that is gone is not dead: reporting it would kill the leader's ped.
PedRead read_ped(int32_t h) {
    PedRead r;
    int32_t v[3];
    if (ped_command(0x056D, h) != 1) return r;   // DOES_CHAR_EXIST
    const int dead = ped_command(0x0118, h);     // IS_CHAR_DEAD
    if (dead < 0) return r;
    if (dead) return r.ok = true, r;
    if (ped_command(0x00A0, h, nullptr, 0, v, 3) < 0) return r;   // GET_CHAR_COORDINATES
    std::memcpy(r.xyz, v, 12);
    if (ped_command(0x0172, h, nullptr, 0, v, 1) < 0) return r;   // GET_CHAR_HEADING
    std::memcpy(&r.heading, v, 4);
    if (ped_command(0x0226, h, nullptr, 0, &r.health, 1) < 0) return r;   // GET_CHAR_HEALTH
    const int in_car = ped_command(0x00DF, h);                            // IS_CHAR_IN_ANY_CAR
    if (in_car < 0) return r;
    r.in_car = in_car != 0;
    r.dead = false;
    r.ok = true;
    return r;
}

void append(std::string& s, const void* v, size_t n) { s.append(static_cast<const char*>(v), n); }

// Non-leader: health lost (or death) since last_health, as a PED_DAMAGE entry.
// Only for a copy near our own player (60 u), the one case where our player can
// have caused it: a far copy dies of things that never happen on the leader's
// side. 2026-09-28, THE PARTY: the follower's Mercedes had climbed into its copy
// of the leader's car; the leader drove off, VC:MP streamed that car out with her
// in it, and her "death" report killed the real Mercedes at the pole position.
bool near_our_player(const float* at) {
    const int32_t me = game->player_char();
    int32_t v[3];
    if (me == -1 || ped_command(0x00A0, me, nullptr, 0, v, 3) < 0) return false;   // GET_CHAR_COORDINATES
    float p[3];
    std::memcpy(p, v, 12);
    const float dx = p[0] - at[0], dy = p[1] - at[1], dz = p[2] - at[2];
    return dx * dx + dy * dy + dz * dz < 60.0f * 60.0f;
}

void collect_damage(CreatedPed& ped, const PedRead& r, std::string& out, int& n) {
    const int32_t health = r.dead ? 0 : r.health;
    const int32_t damage = ped.last_health >= 0 ? ped.last_health - health : 0;
    const uint8_t newly_dead = r.dead && !ped.reported_dead;
    if (!r.dead) std::memcpy(ped.last_xyz, r.xyz, 12);   // a dead ped's coordinates are not read
    // Not reported either: a hit on our copy while it is on foot and the
    // leader's is in a car (2026-10-01, THE PARTY: our Mercedes, never seated,
    // was run over by the leader's bike here, and that killed his passenger).
    const bool desynced = ped.leader_in_car && !r.in_car;
    if ((damage > 0 || newly_dead) && (desynced || !near_our_player(ped.last_xyz))) {
        static int logged = 0;
        if (logged < 20 && ++logged) {
            char text[128];
            std::snprintf(text, sizeof text, "ped sync: our copy of key %u %s %s; not reported", ped.key,
                          newly_dead ? "died" : "was hurt", desynced ? "on foot while the leader's is in a car" : "far from our player");
            game->log(text);
        }
        if (r.dead) ped.reported_dead = true, ped.dead_unreported = true;
        ped.last_health = health;
        return;
    }
    if ((damage > 0 || newly_dead) && n < 255) {
        append(out, &ped.key, 4);
        append(out, &damage, 4);
        append(out, &newly_dead, 1);
        ++n;
        if (r.dead) ped.reported_dead = true;
    }
    ped.last_health = health;
}

void set_health(int32_t handle, int32_t health) { ped_command(0x0223, handle, &health, 1); }   // SET_CHAR_HEALTH (0 kills)

// GET_CHAR_WEAPON_IN_SLOT (0x04B8) 1..10: the game's own handler reads the
// ped's CWeapon array (1.0: type [ped+0x3F0+slot*0x18], ammo +0x3FC), so no
// field offset of ours can go stale if VC:MP moves it. False if any read faulted.
bool read_weapons(int32_t h, int32_t (&w)[10][2]) {
    for (int32_t slot = 1; slot <= 10; ++slot) {
        int32_t out[3];
        if (ped_command(0x04B8, h, &slot, 1, out, 3) < 0) return false;
        w[slot - 1][0] = out[0], w[slot - 1][1] = out[1];
    }
    return true;
}

// What CPed::SetDead drops for a ped that is not the player (SP
// CreateDeadPedWeaponPickups / CreateDeadPedMoney; 1.0 0x43DF30, called from
// 0x4F654B), sent to the server as PED_DROP; the server makes the pickups.
// Weapons: each slot's weapon at a GET_DEAD_CHAR_PICKUP_COORDS point (the
// game's own CreateDeadPedPickupCoors); the server applies the type/ammo rules.
// The game clears the weapons right after (ClearWeapons), so the array may be
// empty by now: then the last live tick's copy is used.
// Money: only after SET_CHAR_MONEY for a mission char, not cop..fireman
// (models 1..6), >= 10; CPickups::CreateSomeMoney's piles around the ped.
// Nothing for a ped in a vehicle.

void ped_drop(CreatedPed& ped) {
    ped.drop_done = true;
    ped_drop_for(ped.handle, ped.key, ped.weapons, ped.money, false);
}

// PED_DROP for ped `h`: its weapons (read now, else `last_weapons`) and `money`.
void ped_drop_for(int32_t h, uint32_t key, const int32_t (*last_weapons)[2], int32_t money, bool emergency_checked) {
    if (ped_command(0x00DF, h) != 0) return;   // IS_CHAR_IN_ANY_CAR (or faulted)
    int32_t now[10][2] = {};
    bool any = false;
    if (read_weapons(h, now))
        for (auto& s : now) any = any || s[0] != 0;
    static const int32_t none[10][2] = {};
    const int32_t(*w)[2] = any ? now : last_weapons ? last_weapons : none;
    const struct { uint32_t key; int32_t money; } ped = {key, money};
    std::string out(5, '\0');
    std::memcpy(&out[0], &ped.key, 4);
    int n = 0;
    auto entry = [&](int32_t kind, int32_t amount, const int32_t* xyz) {
        append(out, &kind, 4);
        append(out, &amount, 4);
        append(out, xyz, 12);
        ++n;
    };
    for (int i = 0; i < 10; ++i) {
        const int32_t* s = w[i];
        int32_t xyz[3];
        if (s[0] == 0 || ped_command(0x04A5, h, nullptr, 0, xyz, 3) < 0) continue;   // GET_DEAD_CHAR_PICKUP_COORDS
        entry(s[0], s[1], xyz);
    }
    bool emergency = emergency_checked;
    for (int32_t m = 1; m <= 6 && ped.money >= 10 && !emergency; ++m) emergency = emergency || ped_command(0x02F2, h, &m, 1) == 1;   // IS_CHAR_MODEL
    int32_t at[3];
    if (ped.money >= 10 && !emergency && ped_command(0x00A0, h, nullptr, 0, at, 3) >= 0) {   // GET_CHAR_COORDINATES
        float pos[3];
        std::memcpy(pos, at, 12);
        const int count = ped.money / 20 + 1 < 7 ? ped.money / 20 + 1 : 7;
        for (int i = 0; i < count; ++i) {
            pos[0] += 1.5f * std::sin((std::rand() % 256) * 3.14159265f / 128);
            pos[1] += 1.5f * std::cos((std::rand() % 256) * 3.14159265f / 128);
            const int32_t probe[2] = {float_bits(pos[1]), float_bits(pos[2])};
            int32_t ground;
            if (ped_command(0x02CE, float_bits(pos[0]), probe, 2, &ground, 1) < 0) continue;   // GET_GROUND_Z_FOR_3D_COORD
            float z;
            std::memcpy(&z, &ground, 4);
            if (z == 0.0f) continue;   // FindGroundZFor3DCoord's "not found"
            pos[2] = z + 0.5f;
            int32_t xyz[3];
            std::memcpy(xyz, pos, 12);
            entry(-1, ped.money / count + (std::rand() & 3), xyz);
        }
    }
    char text[128];
    std::snprintf(text, sizeof text, "ped drop: ped 0x%X (key %u) died, weapons %s, money %d, %d pickups", unsigned(h), ped.key,
                  any ? "read at death" : "from the last live tick", ped.money, n);
    game->log(text);
    if (!n) return;
    out[4] = char(n);
    game->send(coop_protocol::PED_DROP, out);
}



// Leader: the server vehicle and seat of script ped `h` (vehicle 0 when on foot or
// in a car the server does not know). A stand-in counts as its server vehicle.
void vehicle_seat_of(int32_t h, uint16_t& vehicle, uint8_t& seat) {
    vehicle = 0, seat = 0;
    int32_t car = -1, driver = -1;
    // _NO_SAVE: 00D9 would also make the car a mission vehicle and move the game's StoreVehicleIndex [SP].
    const bool ran = scm_run(ScmCode(0x03C0).i(h).out(0), &car, 1);   // STORE_CAR_CHAR_IS_IN_NO_SAVE
    const int32_t standin = ran && car != -1 ? game->standin_server_handle(car) : -1;
    if (ran && car != -1) vehicle = standin >= 0 ? uint16_t(standin - VEHICLE_HANDLE_BASE) : game->server_id_of_vehicle(car);
    if (ran && car != -1) seat = scm_run(ScmCode(0x046C).i(car).out(0), &driver, 1) && driver == h ? 0 : 1;   // GET_DRIVER_OF_CAR
    // Measurement (2026-10-01: every car came out as vehicle 0, so no follower
    // ever seated a copy): each step, once per ped.
    static std::set<int32_t> said;
    if (said.size() < 40 && said.insert(h).second) {
        char text[128];
        std::snprintf(text, sizeof text, "ped sync: ped 0x%X in car: query %s, car 0x%X, stand-in %d, server id %u, seat %u", unsigned(h),
                      ran ? "ran" : "FAILED", unsigned(car), standin, unsigned(vehicle), unsigned(seat));
        game->log(text);
    }
}

// Follower: seat our copy of a script ped where the leader has his (2026-09-28,
// THE PARTY: the leader's Mercedes rode in his car, ours was left behind and
// vanished), or take it out when his is on foot. At most once a second a ped.
void follow_seat(CreatedPed& ped, const PedRead& r, bool in_car, uint16_t vehicle, uint8_t seat, const float* xyz) {
    if (game->now_ms() - ped.seated_at < 1000) return;
    // Measurement (2026-10-01, THE PARTY: no seat attempt was logged at all):
    // why a copy whose leader's ped is in a car cannot follow it, once per ped.
    auto why_not = [&](const char* why) {
        static std::set<uint32_t> said;
        if (!said.insert(ped.key).second) return;
        char text[128];
        std::snprintf(text, sizeof text, "ped sync: copy of key %u not seated: %s (server vehicle %u)", ped.key, why, unsigned(vehicle));
        game->log(text);
    };
    if (in_car && !vehicle) why_not("the leader's car has no server id");
    if (in_car && vehicle) {
        const int32_t car = game->vehicle_by_server_handle(VEHICLE_HANDLE_BASE + vehicle);
        if (car < 0) why_not("no such car here");
        bool there = false;
        if (car < 0 || (scm_run(ScmCode(0x00DB).i(ped.handle).i(car), nullptr, 0, &there) && there)) {   // IS_CHAR_IN_CAR
            if (car >= 0 && ped.boarding) {
                ped.boarding = false;
                char text[96];
                std::snprintf(text, sizeof text, "ped sync: ped 0x%X (key %u) boarded server vehicle %d", unsigned(ped.handle), ped.key, int(vehicle));
                game->log(text);
            }
            return;
        }
        // VC has no WARP_CHAR_INTO_CAR_AS_PASSENGER (reVC leaves it out; 0x0431 is
        // IS_CAR_PASSENGER_SEAT_FREE): a passenger copy boards as SP's group members
        // do, SET_CHAR_OBJ_ENTER_CAR_AS_PASSENGER, from next to the car. The order
        // is renewed every 4 s while it is not in.
        if (seat != 0 && ped.boarding && game->now_ms() - ped.seated_at < 4000) return;
        ped.seated_at = game->now_ms();
        if (r.in_car) scm_run(ScmCode(0x0362).i(ped.handle).f(xyz[0]).f(xyz[1]).f(xyz[2]));   // out of the wrong car first
        bool ok;
        if (seat != 0) {
            int32_t v[3];
            float at[3] = {};
            if (scm_run(ScmCode(0x00AA).i(car).out(0).out(1).out(2), v, 3)) std::memcpy(at, v, 12);   // GET_CAR_COORDINATES
            const float dx = r.xyz[0] - at[0], dy = r.xyz[1] - at[1];
            if (dx * dx + dy * dy > 8.0f * 8.0f) scm_run(ScmCode(0x00A1).i(ped.handle).f(at[0] + 2.0f).f(at[1]).f(at[2]));   // next to it
            ok = scm_run(ScmCode(0x01D4).i(ped.handle).i(car));   // SET_CHAR_OBJ_ENTER_CAR_AS_PASSENGER
            ped.boarding = true;
        } else {
            ok = game->warp_into_car(ped.handle, car);   // WARP_CHAR_INTO_CAR, past VC:MP's player-only hook
        }
        static int logged = 0;
        if (logged < 20 && ++logged) {
            char text[128];
            std::snprintf(text, sizeof text, "ped sync: ped 0x%X (key %u) %s server vehicle %d%s", unsigned(ped.handle), ped.key,
                          seat == 0 ? "seated as driver in" : "told to board as passenger", int(vehicle), ok ? "" : " FAULTED");
            game->log(text);
        }
    } else if (!in_car) {
        ped.boarding = false;   // steer_to's goto replaces a boarding order
    }
    if (!in_car && r.in_car) {
        ped.seated_at = game->now_ms();
        scm_run(ScmCode(0x0362).i(ped.handle).f(xyz[0]).f(xyz[1]).f(xyz[2]));   // WARP_CHAR_FROM_CAR_TO_COORD
    }
}


// The ped of the player nearest script ped `subject`: ours or a remote player's
// streamed into our game; `id` gets that player's VC:MP id.
int32_t nearest_player(int32_t subject, int32_t& id) {
    int32_t v[3];
    float at[3] = {};
    const bool located = ped_command(0x00A0, subject, nullptr, 0, v, 3) >= 0;   // GET_CHAR_COORDINATES
    if (located) std::memcpy(at, v, 12);
    auto d2 = [&](int32_t h) {
        float p[3];
        if (!located || ped_command(0x00A0, h, nullptr, 0, v, 3) < 0) return 1e18f;
        std::memcpy(p, v, 12);
        return (p[0] - at[0]) * (p[0] - at[0]) + (p[1] - at[1]) * (p[1] - at[1]) + (p[2] - at[2]) * (p[2] - at[2]);
    };
    int32_t best = game->player_char();
    id = coop_my_id;
    float best_d2 = best != -1 ? d2(best) : 1e18f;
    int32_t peds[16];
    uint16_t ids[16];
    const int n = game->remote_player_peds(peds, ids, 16);
    for (int i = 0; i < n; ++i)
        if (const float d = d2(peds[i]); d < best_d2) best = peds[i], id = ids[i], best_d2 = d;
    return best;
}

// Leader: every 2 s, a ped with a kill order turns on whichever player is now
// nearest to it (2026-09-29: each game ran its own enemies, each after its own
// player; now one set of enemies, in our game, goes after the nearest).
void retarget_kills() {
    static uint32_t next = 0;
    if (game->now_ms() < next) return;
    next = game->now_ms() + 2000;
    for (CreatedPed& ped : created_peds) {
        if (!ped.kill_op || find_ped(ped.key) != &ped) continue;
        const PedRead r = read_ped(ped.handle);
        if (!r.ok || r.dead) continue;
        int32_t id = -1;
        const int32_t target = nearest_player(ped.handle, id);
        if (target == -1 || id == ped.target_id) continue;
        scm_run(ScmCode(ped.kill_op).i(ped.handle).i(target));
        static int logged = 0;
        if (logged < 30 && ++logged) {
            char text[96];
            std::snprintf(text, sizeof text, "ped sync: ped 0x%X (key %u) now goes after player %d", unsigned(ped.handle), ped.key, id);
            game->log(text);
        }
        ped.target_id = id;
    }
}

// Walks, runs or teleports ped `h` to where the owner's ped is now: `xyz`
// reported at `reported`, moving at `vel` (`speed` u/s). `going`/`goto_xyz`
// remember the goto order given, so it is not repeated every frame.
void steer_to(int32_t h, const PedRead& r, const float* xyz, const float* vel, float speed, uint32_t reported, float heading, bool& going,
              float* goto_xyz) {
    // Where the owner's ped is now: its last report moved on by its velocity
    // (reports come 4 times a second, relayed; 2026-09-28 two-client run: puppets
    // lagged and snapped, so each player saw peds where the other had none).
    const float age = (std::min)(float(game->now_ms() - reported) / 1000.0f, 1.0f);
    const float at[3] = {xyz[0] + vel[0] * age, xyz[1] + vel[1] * age, xyz[2]};
    const float dx = at[0] - r.xyz[0], dy = at[1] - r.xyz[1], dz = at[2] - r.xyz[2];
    const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (d > 3.0f + speed) {   // too far behind to walk it off: a runner may trail by a second
        scm_run(ScmCode(0x00A1).i(h).f(at[0]).f(at[1]).f(at[2] - 1.0f));   // SET_CHAR_COORDINATES
        scm_run(ScmCode(0x0173).i(h).f(heading));
        going = false;
    } else if (d > 0.8f || speed > 0.5f) {
        // Aim half a second ahead, so the ped keeps walking between reports.
        const float to[2] = {at[0] + vel[0] * 0.5f, at[1] + vel[1] * 0.5f};
        const float gx = goto_xyz[0] - to[0], gy = goto_xyz[1] - to[1];
        if (!going || gx * gx + gy * gy > 0.5f) {
            const bool run = speed > 2.5f || d > 2.5f;   // GTA walks at about 1.5 u/s
            scm_run(ScmCode(run ? 0x0239 : 0x0211).i(h).f(to[0]).f(to[1]));   // SET_CHAR_OBJ_RUN_TO_COORD / GOTO_COORD_ON_FOOT
            goto_xyz[0] = to[0], goto_xyz[1] = to[1], goto_xyz[2] = at[2];
            going = true;
        }
    } else if (going) {
        going = false;
        scm_run(ScmCode(0x0173).i(h).f(heading));
    }
}

void ped_tick(const uint8_t* p, uint32_t size) {   // PED_TICK: u8 is_leader
    if (size < 1) return;
    const bool leader = p[0] != 0;
    coop_leader = leader;
    if (size >= 2) coop_leader_id = p[1];
    if (size >= 3) coop_my_id = p[2];
    if (leader) retarget_kills();
    // The weapons, for the death drop, once a second: 10 commands a ped.
    static uint32_t weapons_next = 0;
    const bool read_arms = leader && game->now_ms() >= weapons_next;
    if (read_arms) weapons_next = game->now_ms() + 1000;
    // Leader diagnostics: where the story's peds are every 5 s, and each health loss (2026-10-04
    // real test, GENERL3: Diaz and his men stuck walking to the deal; Diaz died in the chase).
    static uint32_t where_next = 0;
    const bool log_where = leader && game->now_ms() >= where_next;
    if (log_where) where_next = game->now_ms() + 5000;
    std::string out(1, '\0');
    int n = 0;
    std::vector<uint32_t> remake;   // leader: keys of peds VC:MP deleted with their car
    for (CreatedPed& ped : created_peds) {
        if (find_ped(ped.key) != &ped) continue;   // stale entry of a reused variable
        const PedRead r = read_ped(ped.handle);
        if (r.ok && !r.dead && !r.in_car) ped_hold(ped.handle, r.xyz);
        if (!r.ok) {
            // Leader: a ped of ours that is gone is dead to the story, as SP's
            // IS_CHAR_DEAD says for a handle with no ped (2026-10-01, THE PARTY:
            // Mercedes, killed on the bike, vanished; the server kept her alive
            // and the mission waited for her). Once, with the dead flag.
            // Not when it went with the server car it sat in, which VC:MP streamed
            // out of this game (it deletes the occupants with it): far from the
            // leader, alive to the story; made again in that car when the car is
            // back (2026-10-01, GENERL3: Diaz, left behind in his car during the
            // Sanchez chase, was reported dead and the mission failed).
            // Also when VC:MP respawned that car on the spot (2026-10-02, GENERL3: "Vehicle
            // 89 destroyed. Vehicle 89 spawned." in both games, Diaz's men gone with it,
            // the meeting waited for them): a ped that was alive in a server car is not
            // dead because the car instance went.
            // Not when that car was burning (under 250) when last seen: it blew up with the ped in
            // it, which is a death (2026-10-03, headless bot, GENERL3: Haitians shot in their car were
            // made again in the respawned car, over and over).
            if (leader && !ped.reported_dead && ped.last_vehicle && ped.last_health != 0 && ped.last_car_health >= 250 &&
                (ped.gone_logged || ped_command(0x056D, ped.handle) != 1)) {   // DOES_CHAR_EXIST
                if (!ped.gone_logged) {
                    ped.gone_logged = true;
                    char text[144];
                    std::snprintf(text, sizeof text, "ped sync: ped 0x%X (key %u) went with server vehicle %d (streamed out or respawned here); not reported dead",
                                  unsigned(ped.handle), ped.key, int(ped.last_vehicle));
                    game->log(text);
                }
                remake.push_back(ped.key);   // after the loop: making it adds to created_peds
                continue;
            }
            if (leader && !ped.reported_dead && n < 255 && ped_command(0x056D, ped.handle) != 1) {   // DOES_CHAR_EXIST
                ped.reported_dead = true;
                const uint8_t zeros[20] = {};   // position, heading, health 0
                append(out, &ped.key, 4);
                append(out, zeros, 20);
                const uint8_t tail[5] = {1, 0, 0, 0, 0xFF};   // dead; no vehicle, seat 0, no target
                append(out, tail, 5);
                ++n;
                char text[96];
                std::snprintf(text, sizeof text, "ped sync: ped 0x%X (key %u) is gone: reported dead", unsigned(ped.handle), ped.key);
                game->log(text);
            }
            continue;
        }
        if (r.dead && !ped.drop_done) {
            if (leader) ped_drop(ped);   // before this tick's PED_STATE; the server dedupes anyway
            else ped.drop_done = true;   // the leader drops it
        } else if (!r.dead && read_arms) {
            int32_t w[10][2];
            if (read_weapons(ped.handle, w)) std::memcpy(ped.weapons, w, sizeof w);
        }
        if (!leader) {
            collect_damage(ped, r, out, n);
        } else if (n < 255) {
            const uint8_t flags = r.dead ? 1 : r.in_car ? 2 : 0;
            uint16_t vehicle = 0;
            uint8_t seat = 0;
            if (r.in_car) vehicle_seat_of(ped.handle, vehicle, seat);
            const int32_t now_health = r.dead ? 0 : r.health;
            if (log_where || (ped.last_health > 0 && now_health < ped.last_health)) {
                char text[160];
                std::snprintf(text, sizeof text, "ped where: key %u (0x%X) at %.1f %.1f %.1f, health %d%s%s, vehicle %d",
                              ped.key, unsigned(ped.handle), r.xyz[0], r.xyz[1], r.xyz[2], int(now_health),
                              ped.last_health > now_health && ped.last_health > 0 ? " (lost " : "",
                              ped.last_health > now_health && ped.last_health > 0 ? (std::to_string(ped.last_health - now_health) + ")").c_str() : "",
                              int(vehicle));
                game->log(text);
            }
            // A walk order that ends against an obstacle: still within 2.5 u of its target for 3 s,
            // put there. Co-op adds players (the second one walks to the same marker) where SP had
            // none: Diaz stood 0.4 u short of his deal spot, still walking, so the story's
            // LOCATE_STOPPED_CHAR_ON_FOOT was false until its 20 s failsafe (2026-10-04 real test).
            if (ped.walk_goal && !r.dead && !r.in_car) {
                const float d = std::hypot(r.xyz[0] - ped.goal[0], r.xyz[1] - ped.goal[1]);
                const float moved = std::hypot(r.xyz[0] - ped.still_xyz[0], r.xyz[1] - ped.still_xyz[1]);
                if (d >= 2.5f || moved > 0.1f) {
                    ped.still_since = d < 2.5f ? game->now_ms() : 0;
                    std::memcpy(ped.still_xyz, r.xyz, 12);
                } else if (ped.still_since && game->now_ms() - ped.still_since > 3000) {
                    // Stopped there by the game's own measure (it arrived): left as it is, unless more than
                    // 0.5 u off: a script's box can be 1 u (BARON1's thief stopped 1.0 u from a waypoint of
                    // his run, LOCATE_CHAR_ANY_MEANS_3D 1 1 5, and "He got away!" after 60 s: bot run 113).
                    bool stopped = false;
                    scm_run(ScmCode(0x00F0).i(ped.handle).f(ped.goal[0]).f(ped.goal[1]).f(2.5f).f(2.5f).i(0), nullptr, 0, &stopped);
                    ped.walk_goal = false;
                    if (!stopped || d > 0.5f) {
                        const int32_t at[3] = {float_bits(ped.goal[0]), float_bits(ped.goal[1]), float_bits(-100.0f)};
                        ped_command(0x00A1, ped.handle, at, 3);   // SET_CHAR_COORDINATES (-100: on the ground)
                        char text[144];
                        std::snprintf(text, sizeof text, "ped sync: ped 0x%X (key %u) stuck %.1f u from its walk target: put there",
                                      unsigned(ped.handle), ped.key, d);
                        game->log(text);
                    }
                }
            }
            ped.last_vehicle = vehicle, ped.last_seat = seat, ped.last_health = now_health;   // for a stream-out (above)
            ped.last_car_health = 1000;
            int32_t car = -1;
            if (vehicle && scm_run(ScmCode(0x03C0).i(ped.handle).out(0), &car, 1) && car != -1)   // STORE_CAR_CHAR_IS_IN_NO_SAVE
                scm_run(ScmCode(0x0227).i(car).out(0), &ped.last_car_health, 1);                   // GET_CAR_HEALTH
            std::memcpy(ped.last_xyz, r.xyz, 12);
            append(out, &ped.key, 4);
            append(out, r.xyz, 12);
            append(out, &r.heading, 4);
            append(out, &r.health, 4);
            append(out, &flags, 1);
            append(out, &vehicle, 2);
            append(out, &seat, 1);
            const uint8_t target = ped.kill_op && ped.target_id >= 0 ? uint8_t(ped.target_id) : 0xFF;
            append(out, &target, 1);
            ++n;
        }
    }
    for (uint32_t key : remake)
        if (CreatedPed* gone = find_ped(key)) remake_in_car(*gone);
    static int ticks = 0;
    if (ticks < 3) {   // the first ticks of a session, to see the sync start
        ++ticks;
        char text[96];
        std::snprintf(text, sizeof text, "ped tick: leader %d, %zu peds, %d reported", leader, created_peds.size(), n);
        game->log(text);
    }
    if (!n) return;
    out[0] = char(n);
    game->send(leader ? coop_protocol::PED_STATE : coop_protocol::PED_DAMAGE, out);
}


std::vector<ExecArgRef> exec_args(const std::vector<uint8_t>& p) {
    std::vector<ExecArgRef> args;
    size_t at = 7;
    for (uint8_t i = 0; p.size() >= 7 && i < p[6] && at < p.size(); ++i) {
        const uint8_t kind = p[at++];
        const size_t need = kind == coop_protocol::ARG_TEXT || kind == coop_protocol::ARG_SHADOW ? 8 : kind == coop_protocol::ARG_VEHICLE ? 20 : 4;
        if (at + need > p.size()) break;
        args.push_back({kind, at});
        at += need;
    }
    return args;
}

bool creates_ped_in_car(const std::vector<uint8_t>& creation) {
    for (const ExecArgRef& a : exec_args(creation))
        if (a.kind == coop_protocol::ARG_VEHICLE) return true;
    return false;
}

// For CREATE_CHAR_INSIDE_CAR (0129 car type model) and CREATE_CHAR_AS_PASSENGER
// (01C8 car type model seat): the same ped as CREATE_CHAR (009A type model x y z)
// at `xyz` (the leader's ped; CREATE_CHAR adds the centre-to-base distance), into
// the same shadow key. Empty for anything else (the random ones have no model).
std::vector<uint8_t> on_foot_creation(const std::vector<uint8_t>& creation, const float* xyz) {
    const std::vector<ExecArgRef> args = exec_args(creation);
    uint16_t opcode = 0;
    if (creation.size() >= 7) std::memcpy(&opcode, &creation[4], 2);
    if ((opcode != 0x0129 && opcode != 0x01C8) || args.size() < 4 || args.back().kind != coop_protocol::ARG_OUT) return {};
    std::vector<uint8_t> out(creation.begin(), creation.begin() + 4);   // request (zeroed)
    const uint8_t head[3] = {0x9A, 0x00, 6};
    out.insert(out.end(), head, head + 3);
    for (int k = 1; k <= 2; ++k) {   // type, model: as recorded (a value or a shadow variable)
        const ExecArgRef& a = args[k];
        if (a.kind != coop_protocol::ARG_VALUE && a.kind != coop_protocol::ARG_SHADOW) return {};
        out.push_back(a.kind);
        out.insert(out.end(), creation.begin() + a.at, creation.begin() + a.at + (a.kind == coop_protocol::ARG_SHADOW ? 8 : 4));
    }
    const float at[3] = {xyz[0], xyz[1], xyz[2] - 1.0f};
    for (float f : at) {
        out.push_back(coop_protocol::ARG_VALUE);
        const uint8_t* b = reinterpret_cast<const uint8_t*>(&f);
        out.insert(out.end(), b, b + 4);
    }
    out.push_back(coop_protocol::ARG_OUT);
    out.insert(out.end(), creation.begin() + args.back().at, creation.begin() + args.back().at + 4);
    return out;
}

// Follower: our copy of a script ped the leader still has is gone. Once it is
// within 150 u of our player (every 3 s at most), run its creating EXEC again
// (which writes the new handle into its shadow key, as the first time) and then
// its setup; the sync moves and seats it from the next PED_STATE.
void recreate_copy(CreatedPed& ped, const float* leader_xyz) {
    if (game->now_ms() - ped.recreate_at < 3000) return;
    ped.recreate_at = game->now_ms();
    const uint32_t key = ped.key;   // `ped` may move: exec adds to created_peds
    auto c = ped_creation.find(key);
    const int32_t me = game->player_char();
    int32_t v[3];
    float at[3] = {};
    const bool located = me != -1 && ped_command(0x00A0, me, nullptr, 0, v, 3) >= 0;   // GET_CHAR_COORDINATES
    if (located) std::memcpy(at, v, 12);
    const float dx = at[0] - leader_xyz[0], dy = at[1] - leader_xyz[1];
    // Near us, or the leader himself streamed in here (then we could see her).
    const bool leader_here = coop_leader_id >= 0 && game->player_ped(uint16_t(coop_leader_id)) != -1;
    const char* why = c == ped_creation.end() ? "no creation recorded" : !located ? "our player unknown"
                    : dx * dx + dy * dy > 150.0f * 150.0f && !leader_here ? "the leader is not streamed in here and his copy is over 150 u away" : nullptr;
    // Each outcome is logged once per ped, not every 3 s (2026-09-28: one lost
    // Mercedes never came back, no line said why).
    static std::map<uint32_t, std::string> said;
    if (why) {
        if (said[key] != why) said[key] = why, game->log(("ped sync: copy of key " + std::to_string(key) + " not made again: " + why).c_str());
        return;
    }
    const std::vector<uint8_t> creation = c->second;
    // A creation into a car (ARG_VEHICLE) is not replayed: that car's seat may be
    // a player's by now (a jack), and the fallback could pick another car. The
    // copy is made on foot at the leader's ped instead (CREATE_CHAR with the
    // recorded type and model) and follow_seat seats it from PED_STATE.
    const bool in_car = creates_ped_in_car(creation);
    const std::vector<uint8_t> on_foot = in_car ? on_foot_creation(creation, leader_xyz) : std::vector<uint8_t>();
    // Copied first: the creation EXEC clears the key's setup, as a new ped's (the
    // first run replayed 0 commands, 2026-09-28).
    std::map<uint16_t, std::vector<uint8_t>> copies;
    if (auto s = ped_setup.find(key); s != ped_setup.end()) copies = s->second;
    const size_t before = created_peds.size();
    if (!in_car) game->exec(creation.data(), uint32_t(creation.size()));
    else if (!on_foot.empty()) game->exec(on_foot.data(), uint32_t(on_foot.size())), ped_creation[key] = creation;   // keep the original
    const bool made = created_peds.size() > before;
    int setup = 0;
    if (made)
        for (const auto& [op, payload] : copies) game->exec(payload.data(), uint32_t(payload.size())), ++setup;
    const std::string outcome = !made ? (in_car && on_foot.empty() ? "no model to make it on foot" : "creation FAILED")
                                      : in_car ? "created on foot" : "created";
    if (said[key] == outcome && !made) return;
    said[key] = outcome;
    char text[128];
    std::snprintf(text, sizeof text, "ped sync: copy of key %u made again (%s, %d setup commands)", key, outcome.c_str(), setup);
    game->log(text);
}

// Leader: a script ped VC:MP deleted with the server car it sat in (ped_tick) is
// made again by its creating EXEC once that car is back in this game, every 3 s
// at most, then given its setup, as a follower's lost copy. ponytail: the
// creation is replayed as recorded, so a ped made in that car (GENERL3's Diaz
// and his men) is back in its seat; one made on foot and seated later comes
// back where it was made.
void remake_in_car(CreatedPed& ped) {
    if (game->now_ms() - ped.recreate_at < 3000) return;
    ped.recreate_at = game->now_ms();
    if (game->vehicle_by_server_handle(VEHICLE_HANDLE_BASE + ped.last_vehicle) < 0) return;   // still streamed out
    const uint32_t key = ped.key;
    const int vehicle = ped.last_vehicle;
    auto c = ped_creation.find(key);
    if (c == ped_creation.end()) {
        static std::set<uint32_t> said;
        if (said.insert(key).second) game->log(("ped sync: key " + std::to_string(key) + " not made again: no creation recorded").c_str());
        return;
    }
    const std::vector<uint8_t> creation = c->second;
    std::map<uint16_t, std::vector<uint8_t>> copies;   // copied first: the creation clears the key's setup
    if (auto s = ped_setup.find(key); s != ped_setup.end()) copies = s->second;
    const uint8_t seat = ped.last_seat;
    float xyz[3];
    std::memcpy(xyz, ped.last_xyz, 12);
    const size_t before = created_peds.size();
    game->exec(creation.data(), uint32_t(creation.size()));   // (ped is stale after this)
    const bool made = created_peds.size() > before;
    // Settings only: an old order replayed now is wrong (2026-10-02, GENERL3: a
    // replayed LEAVE_ANY_CAR took the remade Diaz out of the car the script had
    // warped him into, and the end cutscene waited for him to sit in it).
    static const std::set<uint16_t> ORDERS = {0x01D3, 0x03E2, 0x0211, 0x0239, 0x01D4, 0x01D5, 0x0362, 0x036A, 0x020E, 0x020F};
    int setup = 0;
    if (made)
        for (const auto& [op, payload] : copies)
            if (!ORDERS.count(op)) game->exec(payload.data(), uint32_t(payload.size())), ++setup;
    // Back in its seat of that car (the creation's car may be another one by now).
    if (CreatedPed* again = made ? find_ped(key) : nullptr) follow_seat(*again, read_ped(again->handle), true, uint16_t(vehicle), seat, xyz);
    char text[128];
    std::snprintf(text, sizeof text, "ped sync: key %u %s with server vehicle %d back (%d setup commands)", key,
                  made ? "made again" : "NOT made again", vehicle, setup);
    game->log(text);
}

void ped_state(const uint8_t* p, uint32_t size) {   // PED_STATE from the leader
    if (size < 1 || size != 1 + p[0] * coop_protocol::PED_STATE_RECORD) return;
    std::string damage(1, '\0');
    int n = 0;
    for (uint32_t i = 0; i < p[0]; ++i) {
        const uint8_t* e = p + 1 + i * coop_protocol::PED_STATE_RECORD;
        uint32_t key;
        float xyz[3], heading;
        int32_t health;
        std::memcpy(&key, e, 4);
        std::memcpy(xyz, e + 4, 12);
        std::memcpy(&heading, e + 16, 4);
        std::memcpy(&health, e + 20, 4);
        const uint8_t flags = e[24];
        CreatedPed* ped = find_ped(key);
        if (!ped) continue;
        {   // the leader's ped velocity, between his reports (4 a second)
            const uint32_t now = game->now_ms();
            if (ped->rep_at && now > ped->rep_at) {
                const float mx = xyz[0] - ped->rep_xyz[0], my = xyz[1] - ped->rep_xyz[1], dt = float(now - ped->rep_at) / 1000.0f;
                ped->speed = std::sqrt(mx * mx + my * my) / dt;
                if (ped->speed > 12.0f) ped->speed = 0, ped->vel[0] = ped->vel[1] = 0;   // a jump (warp), not a walk
                else ped->vel[0] = mx / dt, ped->vel[1] = my / dt;
            }
            ped->rep_at = now;
            std::memcpy(ped->rep_xyz, xyz, 12);
        }
        const PedRead r = read_ped(ped->handle);
        if (!r.ok) {
            // Measurement (2026-09-28, THE PARTY: the follower's Mercedes vanished,
            // then every command on her faulted): where our copy was last seen.
            if (!ped->gone_logged && ped_command(0x056D, ped->handle) != 1) {   // DOES_CHAR_EXIST
                ped->gone_logged = true;
                char text[160];
                std::snprintf(text, sizeof text, "ped sync: our copy 0x%X of key %u is gone; last seen %s %d, the leader's is %s", unsigned(ped->handle),
                              key, ped->last_vehicle ? "in server vehicle" : "on foot, vehicle", int(ped->last_vehicle), e[24] & 2 ? "in a car" : "on foot");
                game->log(text);
            }
            if (ped->gone_logged && !(e[24] & 1)) recreate_copy(*ped, xyz);   // gone, not dead; (ped is stale after this)
            continue;
        }
        if (r.in_car) {
            int32_t car = -1;
            if (scm_run(ScmCode(0x03C0).i(ped->handle).out(0), &car, 1) && car != -1) ped->last_vehicle = game->server_id_of_vehicle(car);   // STORE_CAR_CHAR_IS_IN_NO_SAVE
        } else {
            ped->last_vehicle = 0;
        }
        ped->leader_in_car = (flags & 2) != 0;
        if (!r.dead && !(flags & 1) && !r.in_car && !(flags & 2)) {   // measurement: our copy against the leader's, both on foot
            const float dx = r.xyz[0] - xyz[0], dy = r.xyz[1] - xyz[1], d = std::sqrt(dx * dx + dy * dy);
            ++drift_n, drift_sum += d;
            if (d > drift_max) drift_max = d, drift_key = key;
        }
        collect_damage(*ped, r, damage, n);   // a local hit since the last tick is reported before it is overwritten
        if (r.dead && ped->dead_unreported && !(flags & 1)) {
            // Our copy died unreported (far away, or on foot while the leader's rode)
            // and the leader's lives: the corpse goes, and the gone-copy path makes
            // it again (2026-10-01, THE PARTY: the dead copy was teleported along).
            ped_command(0x009B, ped->handle);   // DELETE_CHAR
            ped->gone_logged = true;
            char text[96];
            std::snprintf(text, sizeof text, "ped sync: our dead copy 0x%X of key %u deleted: the leader's lives", unsigned(ped->handle), key);
            game->log(text);
            continue;
        }
        if (r.dead) continue;
        static bool logged = false;
        if (!logged) logged = true, game->log("ped sync: first leader state applied");
        char text[96];
        if (flags & 1) {
            set_health(ped->handle, 0);
            ped->last_health = 0, ped->reported_dead = true;   // the leader knows
            std::snprintf(text, sizeof text, "ped sync: ped 0x%X (key %u) killed: dead on the leader", ped->handle, key);
            game->log(text);
            continue;
        }
        uint16_t vehicle;
        std::memcpy(&vehicle, e + 25, 2);
        follow_seat(*ped, r, (flags & 2) != 0, vehicle, e[27], xyz);
        // The script's AI runs only in the leader's game (the server sends AI
        // orders there alone). Our copy follows his ped, except while his has a
        // kill order on us: then ours fights us here, so hits land on this game's
        // player, and is only put back when it strays 8 u from his.
        const bool at_me = coop_my_id >= 0 && e[28] == coop_my_id;
        if (at_me != ped->attacking) {
            ped->attacking = at_me, ped->going = false;
            if (at_me) scm_run(ScmCode(0x01C9).i(ped->handle).i(game->player_char()));   // SET_CHAR_OBJ_KILL_CHAR_ON_FOOT
            else scm_run(ScmCode(0x011C).i(ped->handle));                          // SET_CHAR_OBJ_NO_OBJ
            static int logged = 0;
            if (logged < 30 && ++logged) {
                std::snprintf(text, sizeof text, "ped sync: ped 0x%X (key %u) %s", unsigned(ped->handle), key,
                              at_me ? "attacks us (the leader's goes after us)" : "follows the leader's again");
                game->log(text);
            }
        }
        const float dx = xyz[0] - r.xyz[0], dy = xyz[1] - r.xyz[1], dz = xyz[2] - r.xyz[2];
        const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (!(flags & 2) && !r.in_car && !ped->attacking) {   // peds in cars: the vehicle is VC:MP-synced
            steer_to(ped->handle, r, xyz, ped->vel, ped->speed, ped->rep_at, heading, ped->going, ped->goto_xyz);
        } else if (!(flags & 2) && !r.in_car && dist > 8.0f) {
            // SET_CHAR_COORDINATES adds the centre-to-base distance; GET returned the centre.
            const int32_t at[3] = {float_bits(xyz[0]), float_bits(xyz[1]), float_bits(xyz[2] - 1.0f)};
            const int32_t h = float_bits(heading);
            ped_command(0x00A1, ped->handle, at, 3);
            ped_command(0x0173, ped->handle, &h, 1);   // SET_CHAR_HEADING
            std::snprintf(text, sizeof text, "ped sync: ped 0x%X (key %u) moved %.1f units to the leader's", ped->handle, key, dist);
            game->log(text);
        }
        if (health > 0 && health != r.health) set_health(ped->handle, health);
        ped->last_health = health;
    }
    if (!n) return;
    damage[0] = char(n);
    game->send(coop_protocol::PED_DAMAGE, damage);
}

void ped_damage(const uint8_t* p, uint32_t size) {   // PED_DAMAGE from a non-leader (we lead)
    if (size < 1 || size != 1 + p[0] * 9u) return;
    for (uint32_t i = 0; i < p[0]; ++i) {
        const uint8_t* e = p + 1 + i * 9;
        uint32_t key;
        int32_t damage;
        std::memcpy(&key, e, 4);
        std::memcpy(&damage, e + 4, 4);
        CreatedPed* ped = find_ped(key);
        if (!ped || (damage <= 0 && !e[8])) continue;
        const PedRead r = read_ped(ped->handle);
        if (!r.ok || r.dead) continue;
        static bool logged = false;
        if (!logged) logged = true, game->log("ped sync: first damage report applied");
        const int32_t health = e[8] ? 0 : r.health - damage;
        set_health(ped->handle, health > 0 ? health : 0);
        if (health <= 0) {
            char text[96];
            std::snprintf(text, sizeof text, "ped sync: ped 0x%X (key %u) killed: %s on a player's client", ped->handle, key,
                          e[8] ? "dead" : "lethal damage");
            game->log(text);
        }
    }
}


void exec_bookkeeping(const uint8_t* p, uint32_t size, uint16_t opcode, uint32_t subject_key, const std::vector<uint32_t>& outs,
                      int32_t made, int32_t kill_target, const std::vector<uint8_t>& code) {
    uint32_t request = 0;   // the server asks the leader for an answer: a condition, not setup
    if (size >= 4) std::memcpy(&request, p, 4);
    if (subject_key && outs.empty() && !request && !creates_ped(opcode) && !NOT_SETUP.count(opcode) && ped_creation.count(subject_key)) {
        std::vector<uint8_t> copy(p, p + size);
        std::memset(copy.data(), 0, 4);
        ped_setup[subject_key][opcode] = std::move(copy);
    }
    // Leader: a new objective replaces the ped's kill order, or is one (retargeted
    // to the nearest player by retarget_kills, reported in PED_STATE).
    if (subject_key && OBJECTIVES.count(opcode)) {
        float goal[2] = {};
        bool walk = false;
        if (opcode == 0x0211 || opcode == 0x0239 || opcode == 0x0502) {   // SET_CHAR_OBJ_GOTO_COORD_ON_FOOT / RUN_TO_COORD / SPRINT_TO_COORD char x y
            const std::vector<ExecArgRef> a = exec_args(std::vector<uint8_t>(p, p + size));
            if (a.size() >= 3 && a[1].kind == coop_protocol::ARG_VALUE && a[2].kind == coop_protocol::ARG_VALUE)
                std::memcpy(&goal[0], p + a[1].at, 4), std::memcpy(&goal[1], p + a[2].at, 4), walk = true;
        }
        for (CreatedPed& ped : created_peds)
            if (ped.key == subject_key) {
                ped.kill_op = kill_target != -2 ? opcode : 0, ped.target_id = kill_target != -2 ? kill_target : -1;
                ped.walk_goal = walk, ped.still_since = 0;
                if (walk) ped.goal[0] = goal[0], ped.goal[1] = goal[1];
            }
    }
    if (made != -1) {
        created_peds.push_back({outs[0], made, -1, false});
        if (const PedRead r = read_ped(made); r.ok && !r.in_car) ped_hold(made, r.xyz);
        // A follower's copy has no AI of its own: the leader's game runs it, ours
        // follows (CLEAR_CHAR_THREAT_SEARCH: no reacting to threats here either).
        if (!coop_leader && coop_leader_id >= 0) scm_run(ScmCode(0x01ED).i(made));
        std::vector<uint8_t> copy(p, p + size);
        std::memset(copy.data(), 0, 4);
        ped_creation[outs[0]] = std::move(copy);
        ped_setup.erase(outs[0]);
        char text[64];
        std::snprintf(text, sizeof text, "exec %04X created ped 0x%X", opcode, made);
        game->log(text);
    }
    // SET_CHAR_HEALTH: the script's new health is the damage baseline, not a hit
    // (2026-10-02, GENERL3: a follower's copy of the 10 HP Cuban, made at 100,
    // reported the set as 90 damage, which killed the leader's and stalled the mission).
    if (opcode == 0x0223 && code.size() >= 12) {
        int32_t h, health;
        std::memcpy(&h, &code[3], 4);
        std::memcpy(&health, &code[8], 4);
        for (CreatedPed& ped : created_peds)
            if (ped.handle == h) ped.last_health = health;
    }
    if (opcode == 0x04D7 && code.size() >= 7) {   // FREEZE_CHAR_POSITION: the story's own; our far hold lets go of the ped
        int32_t h;
        std::memcpy(&h, &code[3], 4);
        frozen_peds.erase(h);
    }
    if (opcode == 0x03FE && code.size() >= 12) {   // SET_CHAR_MONEY handle amount: for the death drop
        int32_t h, money;
        std::memcpy(&h, &code[3], 4);
        std::memcpy(&money, &code[8], 4);
        for (CreatedPed& ped : created_peds)
            if (ped.handle == h) ped.money = money;
    }
}

bool exec_prepare(const uint8_t* p, uint32_t size, ExecCall& c) {
    if (size < 7) return false;
    std::memcpy(&c.request, p, 4);
    std::memcpy(&c.opcode, p + 4, 2);
    c.code.assign(p + 4, p + 6);
    const uint8_t count = p[6];
    size_t at = 7;
    for (uint8_t i = 0; i < count; ++i) {
        if (at >= size) return false;
        const uint8_t kind = p[at++];
        if (kind == coop_protocol::ARG_TEXT) {
            if (at + 8 > size) return false;
            c.code.insert(c.code.end(), p + at, p + at + 8);
            at += 8;
            continue;
        }
        if (kind == coop_protocol::ARG_OUT) {
            if (at + 4 > size || c.outs.size() >= 16) return false;   // locals 0..15
            uint32_t key;
            std::memcpy(&key, p + at, 4);
            const uint8_t local[3] = {3, uint8_t(c.outs.size()), 0};   // ARGUMENT_LOCALVAR, u16 index
            c.code.insert(c.code.end(), local, local + 3);
            c.outs.push_back(key);
            at += 4;
            continue;
        }
        const size_t need = kind == coop_protocol::ARG_SHADOW ? 8 : kind == coop_protocol::ARG_VEHICLE ? 20 : 4;
        if (at + need > size) return false;
        int32_t value = 0;
        if (kind == coop_protocol::ARG_VALUE) {
            std::memcpy(&value, p + at, 4);
        } else if (kind == coop_protocol::ARG_NEAREST_PLAYER) {
            // A kill order's target: the player nearest the ped (argument 0), ours or
            // a remote one streamed in here. Only the leader gets these (AI orders).
            int32_t id = -1;
            value = i > 0 ? nearest_player(c.first_value, id) : -1;
            if (value == -1) value = game->player_char(), id = coop_my_id;
            c.kill_target = id;
        } else if (kind == coop_protocol::ARG_PLAYER) {
            // Argument 0 is the command's subject: our own player. A later one is a
            // ped's target (follow, face, kill, enter its car): the leader's ped, so
            // every client's copy of a script ped acts on the same player (2026-09-28:
            // two Mercedes in THE PARTY, two Lances in LAWYER2, one following each player).
            int32_t leader_id;
            std::memcpy(&leader_id, p + at, 4);
            const int32_t target = i > 0 && leader_id >= 0 ? game->player_ped(uint16_t(leader_id)) : -1;
            value = target != -1 ? target : game->player_char();
        } else if (kind == coop_protocol::ARG_VEHICLE) {
            int32_t server_handle, model;
            float xyz[3];
            std::memcpy(&server_handle, p + at, 4);
            std::memcpy(&model, p + at + 4, 4);
            std::memcpy(xyz, p + at + 8, 12);
            bool standin = false;
            value = game->resolve_vehicle(c.opcode, server_handle, model, xyz, &standin);
            if (value < 0) return false;
            if (standin) c.on_standin = server_handle;
        } else if (kind == coop_protocol::ARG_SHADOW) {
            uint32_t key;
            std::memcpy(&key, p + at, 4);
            std::memcpy(&value, p + at + 4, 4);
            if (auto s = shadow.find(key); s != shadow.end()) value = s->second;
            if (i == 0) c.subject_key = key;
        } else {
            return false;
        }
        if (i == 0) c.first_value = value;
        // SET_PLAYER_AS_LEADER char player: the group follows the leader's ped on
        // every client (SET_CHAR_AS_LEADER char char), as ARG_PLAYER targets do.
        if (c.opcode == 0x01DF && i == 1 && !coop_leader && coop_leader_id >= 0)
            if (const int32_t ped = game->player_ped(uint16_t(coop_leader_id)); ped != -1) value = ped, c.code[0] = 0xDE;
        at += need;
        c.code.push_back(1);   // ARGUMENT_INT32 (floats travel as their bits)
        const uint8_t* v = reinterpret_cast<const uint8_t*>(&value);
        c.code.insert(c.code.end(), v, v + 4);
    }
    c.code.resize(c.code.size() + 16, 0);
    return true;
}

// The world is only loaded around the player: a stand-in made 1400 u away fell through it, and
// VC:MP respawned the hidden server cars it stood for, again and again (COL_4's convoy, run 94).
// SP gives only a mission script's CREATE_CAR the wait, and only its cleanup list ends it.
// ponytail: a fixed radius (frozen past 350 u, free inside 300 u), not the loaded collision itself.
static void far_hold(std::set<int32_t>& frozen, int32_t h, const float* xyz, uint16_t freeze, const char* what) {
    float me[3];
    if (!scm_run(ScmCode(0x00A0).i(game->player_char()).out(0).out(1).out(2), reinterpret_cast<int32_t*>(me), 3)) return;   // GET_CHAR_COORDINATES
    const float dx = xyz[0] - me[0], dy = xyz[1] - me[1], d = std::sqrt(dx * dx + dy * dy);
    const bool is = frozen.count(h) != 0;
    if (is == (d > (is ? 300.0f : 350.0f))) return;
    if (!scm_run(ScmCode(freeze).i(h).i(is ? 0 : 1))) return;   // FREEZE_CAR_POSITION / FREEZE_CHAR_POSITION
    if (is) frozen.erase(h);
    else frozen.insert(h);
    char text[96];
    std::snprintf(text, sizeof text, "%s 0x%X %s (%.0f u from our player)", what, unsigned(h), is ? "moves again" : "waits frozen", d);
    game->log(text);
}

void standin_hold(int32_t car, const float* xyz) { far_hold(frozen_cars, car, xyz, 0x0519, "stand-in"); }

// The same for a story ped on foot: KENT1 makes Lance at the junk yard while the player is 1700 u
// away, and he fell through its floor to z 0.4 (bot run 137; SP: bIsStaticWaitingForCollision for a
// mission script's CREATE_CHAR). Frozen at its creation, freed in ped_tick once near.
static void ped_hold(int32_t ped, const float* xyz) { far_hold(frozen_peds, ped, xyz, 0x04D7, "story ped"); }

void exec_done(const uint8_t* p, uint32_t size, const ExecCall& c, bool ran, bool cond, const int32_t* run_locals) {
    // Copied first: the bookkeeping runs commands of its own, and a host may hand us the
    // locals of the script it reuses for them (run 65: the follower's shadows read 0).
    int32_t locals[16];
    std::memcpy(locals, run_locals, sizeof locals);
    if (ran)
        exec_bookkeeping(p, size, c.opcode, c.subject_key, c.outs, creates_ped(c.opcode) && !c.outs.empty() ? locals[0] : -1,
                         c.kill_target, c.code);
    // A faulted command still answers (condition false, outputs as left), so the
    // server's script goes on instead of waiting out its timeout.
    std::string reply;
    append(reply, &c.request, 4);
    reply += char(cond);
    reply += char(c.outs.size());
    for (size_t i = 0; i < c.outs.size(); ++i) {
        shadow[c.outs[i]] = locals[i];
        append(reply, &locals[i], 4);
    }
    if (c.request) game->send(coop_protocol::EXEC_RESULT, reply);
}

}  // namespace coop_core
