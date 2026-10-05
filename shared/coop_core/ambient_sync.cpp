// See ambient_sync.hpp.
#include "ambient_sync.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace coop_core {

void read_state(AmbPed& e, const uint8_t* s) {   // f32 x, y, z, heading, i32 health, u8 flags
    float xyz[3];
    std::memcpy(xyz, s, 12);
    const uint32_t now = game->now_ms();
    if (e.state_at && now > e.state_at) {
        const float dx = xyz[0] - e.xyz[0], dy = xyz[1] - e.xyz[1], dt = float(now - e.state_at) / 1000.0f;
        e.speed = std::sqrt(dx * dx + dy * dy) / dt;
        if (e.speed > 12.0f) e.speed = 0, e.vel[0] = e.vel[1] = 0;   // a jump (warp, respawn), not a walk
        else e.vel[0] = dx / dt, e.vel[1] = dy / dt;
    }
    e.state_at = now;
    std::memcpy(e.xyz, xyz, 12);
    std::memcpy(&e.heading, s + 12, 4);
    std::memcpy(&e.health, s + 16, 4);
    e.flags = s[20];
}

void delete_char(int32_t h) { scm_run(ScmCode(0x009B).i(h)); }   // DELETE_CHAR

void on_ambient_ped_ack(const uint8_t* p, uint32_t n) {
    if (n < 8) return;
    int32_t h;
    uint32_t key;
    std::memcpy(&h, p, 4), std::memcpy(&key, p + 4, 4);
    auto it = offered_peds.find(h);
    const int32_t model = it != offered_peds.end() ? it->second.model : 0;
    float offered_at[3] = {};
    if (it != offered_peds.end()) std::memcpy(offered_at, it->second.xyz, 12), offered_peds.erase(it);
    const bool exists = ped_command(0x056D, h) == 1;   // DOES_CHAR_EXIST
    if (!key) {
        if (exists) delete_char(h);
        return;
    }
    // A ped gone or dead during the round trip keeps its handle: the owner branch
    // then reports it gone (or its body) at the offer's spot, not at 0,0,0.
    AmbPed& e = amb_peds[key];
    e.handle = h;
    e.model = model;
    e.owner = true;
    e.removed = false;
    std::memcpy(e.xyz, offered_at, 12), std::memcpy(e.last_pos, offered_at, 12);
    const PedRead r = exists ? read_ped(h) : PedRead();
    if (r.ok && !r.dead) std::memcpy(e.xyz, r.xyz, 12), std::memcpy(e.last_pos, r.xyz, 12), e.heading = r.heading, e.health = r.health;
    static int logged = 0;
    if (logged < 30 && ++logged) {
        char text[96];
        std::snprintf(text, sizeof text, "ambient ped: local 0x%X is key %u, ours", unsigned(h), key);
        game->log(text);
    }
}

void on_ambient_ped_set(const uint8_t* p, uint32_t n) {   // u32 seq, u32 key, i32 model, u8 owner, state
    if (n < 13 + 21) return;
    uint32_t seq, key;
    int32_t model;
    std::memcpy(&seq, p, 4), std::memcpy(&key, p + 4, 4), std::memcpy(&model, p + 8, 4);
    const bool owner = p[12] != 0;
    AmbPed& e = amb_peds[key];
    if (e.seq >= seq) return;   // older than what we have
    e.seq = seq;
    e.model = model;
    e.removed = false;
    read_state(e, p + 13);
    if (owner && !e.owner && e.handle != -1) scm_run(ScmCode(0x01C2).i(e.handle));   // MARK_CHAR_AS_NO_LONGER_NEEDED: AI from now on
    if (!owner && e.owner && e.handle != -1) delete_char(e.handle), e.handle = -1;   // a puppet replaces it next frame
    if (owner != e.owner) {
        static int logged = 0;
        if (logged < 50 && ++logged) {
            char text[96];
            std::snprintf(text, sizeof text, "ambient ped: key %u %s (model %d)", key, owner ? "is ours now" : "is a puppet now", model);
            game->log(text);
        }
    }
    e.owner = owner;
    e.going = false;
}

void on_ambient_ped_states(const uint8_t* p, uint32_t n) {   // u32 seq, u8 count, per ped u32 key + state
    if (n < 5 || n != 5 + p[4] * 25u) return;
    uint32_t seq;
    std::memcpy(&seq, p, 4);
    for (int i = 0; i < p[4]; ++i) {
        const uint8_t* s = p + 5 + i * 25;
        uint32_t key;
        std::memcpy(&key, s, 4);
        auto it = amb_peds.find(key);
        if (it == amb_peds.end() || it->second.removed || it->second.owner || it->second.seq >= seq) continue;
        it->second.seq = seq;
        read_state(it->second, s + 4);
    }
}

void on_ambient_ped_remove(const uint8_t* p, uint32_t n) {
    if (n < 8) return;
    uint32_t seq, key;
    std::memcpy(&seq, p, 4), std::memcpy(&key, p + 4, 4);
    AmbPed& e = amb_peds[key];
    if (e.seq >= seq) return;
    e.seq = seq;
    if (e.handle != -1) delete_char(e.handle);
    e.handle = -1;
    e.removed = true;
    e.removed_at = game->now_ms();
}

void on_ambient_ped_damage(const uint8_t* p, uint32_t n) {   // we own these: u8 count, per ped u32 key, i32 damage, u8 dead
    if (n < 1 || n != 1 + p[0] * 9u) return;
    for (int i = 0; i < p[0]; ++i) {
        const uint8_t* s = p + 1 + i * 9;
        uint32_t key;
        int32_t damage;
        std::memcpy(&key, s, 4), std::memcpy(&damage, s + 4, 4);
        auto it = amb_peds.find(key);
        if (it == amb_peds.end() || !it->second.owner || it->second.handle == -1) continue;
        const PedRead r = read_ped(it->second.handle);
        if (!r.ok || r.dead) continue;
        const int32_t health = s[8] ? 0 : r.health - damage;
        set_health(it->second.handle, health > 0 ? health : 0);
    }
}

// A puppet for `e` at its reported spot, once its model is loaded. False while waiting.
bool make_puppet(uint32_t key, AmbPed& e) {
    bool loaded = false;
    if (!scm_run(ScmCode(0x0248).i(e.model), nullptr, 0, &loaded)) return false;   // HAS_MODEL_LOADED
    if (!loaded) {
        scm_run(ScmCode(0x0247).i(e.model));   // REQUEST_MODEL (again each frame is harmless)
        return false;
    }
    int32_t h = -1;
    // CREATE_CHAR adds the centre-to-base distance; the reported z is the centre.
    // ponytail: ped type 4 (civilian male) for every model; the model's own type is
    // in CPedModelInfo, which only a hardcoded address reaches. Cops are not synced.
    if (!scm_run(ScmCode(0x009A).i(4).i(e.model).f(e.xyz[0]).f(e.xyz[1]).f(e.xyz[2] - 1.0f).out(0), &h, 1) || h == -1) return false;
    game->mark_script_ped(h);
    scm_run(ScmCode(0x0249).i(e.model));            // MARK_MODEL_AS_NO_LONGER_NEEDED
    scm_run(ScmCode(0x0173).i(h).f(e.heading));     // SET_CHAR_HEADING
    e.handle = h;
    e.going = false;
    e.dead_reported = false;
    if (e.owner) {
        scm_run(ScmCode(0x01C2).i(h));   // MARK_CHAR_AS_NO_LONGER_NEEDED
    } else {
        scm_run(ScmCode(0x01ED).i(h));   // CLEAR_CHAR_THREAT_SEARCH: a puppet does not react on its own
        if (e.health > 0 && e.health < 100) set_health(h, e.health);
    }
    e.last_health = e.health;
    static int logged = 0;
    if (logged < 30 && ++logged) {
        char text[112];
        std::snprintf(text, sizeof text, "ambient ped: key %u created here as 0x%X (model %d, %s)", key, unsigned(h), e.model,
                      e.owner ? "ours" : "puppet");
        game->log(text);
    }
    return true;
}

// Steers a puppet to the owner's last reported state; collects the damage it took here.
void steer_puppet(uint32_t key, AmbPed& e, std::string& damage, int& n_damage) {
    const PedRead r = read_ped(e.handle);
    if (!r.ok) {
        if (ped_command(0x056D, e.handle) != 1) e.handle = -1;   // DOES_CHAR_EXIST: gone (it should not be); make it again
        return;
    }
    const int32_t seen = r.dead ? 0 : r.health;
    if (e.last_health >= 0 && (seen < e.last_health || (r.dead && !e.dead_reported)) && n_damage < 255) {
        const int32_t lost = e.last_health - seen;
        const uint8_t dead = r.dead;
        append(damage, &key, 4), append(damage, &lost, 4), append(damage, &dead, 1);
        ++n_damage;
    }
    e.last_health = seen;
    if (r.dead) {
        e.dead_reported = true;
        return;
    }
    if (e.flags & 1) {
        set_health(e.handle, 0);
        e.last_health = 0, e.dead_reported = true;
        return;
    }
    if (e.health > 0 && e.health != r.health) set_health(e.handle, e.health), e.last_health = e.health;
    if (e.flags & 2 || r.in_car) return;   // ponytail: a ped in a car is not followed
    steer_to(e.handle, r, e.xyz, e.vel, e.speed, e.state_at, e.heading, e.going, e.goto_xyz);
}

bool tracked_ped(int32_t h, int32_t player) {
    if (h == player || offered_peds.count(h)) return true;
    for (const auto& [key, e] : amb_peds)
        if (e.handle == h) return true;
    for (const CreatedPed& ped : created_peds)
        if (ped.handle == h) return true;
    return game->traffic_driver(h);
}

void amb_peds_counts(int& owned, int& puppets, int& waiting) {
    owned = puppets = waiting = 0;
    for (const auto& [key, e] : amb_peds)
        if (!e.removed) ++(e.handle == -1 ? waiting : e.owner ? owned : puppets);
}

void ambient_peds_frame(bool generating) {   // every 250 ms while ambient is on
    static uint32_t next = 0;
    if (game->now_ms() < next) return;
    next = game->now_ms() + 250;
    const uint32_t now = game->now_ms();
    std::string states(1, '\0'), damage(1, '\0');
    int n_states = 0, n_damage = 0, made = 0;
    for (auto it = amb_peds.begin(); it != amb_peds.end();) {
        const uint32_t key = it->first;
        AmbPed& e = it->second;
        if (e.removed) {
            it = now - e.removed_at > 30000 ? amb_peds.erase(it) : std::next(it);
            continue;
        }
        if (e.handle == -1) {
            if (!e.owner && (e.flags & 1)) {   // a dead ped we never had: no body here
                ++it;
                continue;
            }
            if (made >= 4 || !make_puppet(key, e) || (++made, !e.owner)) {
                ++it;
                continue;
            }
        }
        if (!e.owner) {
            steer_puppet(key, e, damage, n_damage);
            ++it;
            continue;
        }
        uint8_t flags = 0;
        PedRead r;
        if (ped_command(0x056D, e.handle) != 1) {   // DOES_CHAR_EXIST: GTA removed it
            flags = 4;
        } else {
            r = read_ped(e.handle);
            if (!r.ok) {
                ++it;
                continue;
            }
            flags = r.dead ? 1 : r.in_car ? 2 : 0;
            if (!r.dead) std::memcpy(e.last_pos, r.xyz, 12);
            if (r.dead && !e.dead_reported) {
                // What SP's CPed::SetDead drops for a random ped (SP CreateDeadPedWeaponPickups /
                // CreateDeadPedMoney; its m_nPedMoney is random % 25, 23 meaning 400): GTA's own
                // pickups do not appear under VC:MP, so the server makes them (2026-09-26: "peds
                // never drop money"). Key 0x40000000 | key: an ambient ped, any owner may send it.
                e.dead_reported = true;
                int32_t money = std::rand() % 25;
                if (money == 23) money = 400;
                ped_drop_for(e.handle, 0x40000000u | key, nullptr, money, e.model <= 6);
            }
        }
        if (n_states < 150) {
            const int32_t health = r.dead ? 0 : r.health;
            // read_ped reads no position for a dead ped: a body reported at 0,0,0 had
            // no player near on the server, which removed it from every game, the
            // owner's too (2026-09-29, "killed peds vanish at once").
            append(states, &key, 4), append(states, r.dead ? e.last_pos : r.xyz, 12), append(states, &r.heading, 4), append(states, &health, 4);
            append(states, &flags, 1);
            ++n_states;
        }
        if (flags & 4) e.removed = true, e.removed_at = now, e.handle = -1;
        ++it;
    }
    if (n_states) states[0] = char(n_states), game->send(coop_protocol::AMBIENT_PED_STATES, states);
    if (n_damage) damage[0] = char(n_damage), game->send(coop_protocol::AMBIENT_PED_DAMAGE, damage);
    // Offer what GTA generated since, a few per frame.
    for (auto it = offered_peds.begin(); it != offered_peds.end();)   // no ack in 5 s: may be offered again
        it = now - it->second.sent > 5000 ? offered_peds.erase(it) : std::next(it);
    // A follower generates only for a pursuit (set_generation): its new peds but
    // the foot cops (models 1..6) are deleted at once, as its new cars are.
    if (!coop_leader && !generating) return;
    int32_t handles[160];
    int16_t models[160];
    int count;
    count = game->generated_peds(handles, models, 160);
    const int32_t player = game->player_char();
    int offers = 0;
    for (int k = 0; k < count && offers < 3; ++k) {
        const int32_t h = handles[k];
        if (models[k] < 7 || tracked_ped(h, player)) continue;   // 1..6: cops and the other services (S4)
        const PedRead r = read_ped(h);
        if (!coop_leader) {
            // ponytail: CPopulation refills to its cap every frame, so a wanted
            // follower churns through create/delete; lower its ped cap if that costs frames.
            if (r.ok && !r.in_car) {
                delete_char(h);
                static int logged = 0;
                if (logged < 10 && ++logged) game->log(("ambient ped: follower's own ped (model " + std::to_string(models[k]) + ") deleted").c_str());
            }
            continue;
        }
        if (!r.ok || r.dead || r.in_car) continue;
        std::string msg;
        const int32_t model = models[k];
        append(msg, &h, 4), append(msg, &model, 4), append(msg, r.xyz, 12), append(msg, &r.heading, 4);
        game->send(coop_protocol::AMBIENT_PED, msg);
        offered_peds[h] = {now, model, {r.xyz[0], r.xyz[1], r.xyz[2]}};
        ++offers;
    }
}
}  // namespace coop_core
