// The game-independent coop client core, part 2: synced ambient peds (M7 S3).
// Moved out of client/src/vccoop.cpp (docs/HEADLESS_BOT_RESEARCH.md §16).
#pragma once
#include <cstdint>
#include <map>
#include <string>

#include "ped_sync.hpp"

namespace coop_core {

// ---- M7 S3: ambient peds synced (AMBIENT_PED*, plugin/src/ambient_peds.cpp) ------
// Every ped GTA generates here (marked 0xFFFF by the ped creation hook, not a
// script ped, a traffic driver or a puppet) is offered to the server. Accepted,
// it is ours: GTA's AI runs it and we report its state 4 times a second.
// Refused (area full), it is deleted. Peds another client owns are puppets
// here: script peds (CREATE_CHAR, so GTA's population never culls them) with
// their threat search off, walked or run to the owner's reported position by
// goto objectives, teleported when more than 3 u off. Health they lose here is
// sent to the owner. When the server moves ownership, a puppet becomes an AI
// ped (MARK_CHAR_AS_NO_LONGER_NEEDED: SP CleanUpThisPed gives it a wander
// path) and an AI ped we lose is replaced by a puppet (ponytail: delete and
// recreate at the same spot, its animation restarts; there is no command that
// makes a random ped a script ped again). Everything goes through the game's
// command handlers and `game` (game.hpp): generated_peds, mark_script_ped,
// traffic_driver.
struct AmbPed {
    int32_t handle = -1;     // the local ped, -1 = none yet (model loading, or recreate)
    int32_t model = 0;
    bool owner = false;
    bool removed = false;    // tombstone, so an older SET arriving late cannot bring it back
    uint32_t seq = 0;        // the newest server message applied
    float xyz[3] = {}, heading = 0;   // the owner's last reported state
    int32_t health = 100;
    uint8_t flags = 0;       // 1 dead, 2 in a car
    float speed = 0;         // u/s between the last two reports
    float vel[2] = {};       // the same as a velocity (x, y)
    uint32_t state_at = 0, removed_at = 0;
    int32_t last_health = -1;          // puppet: health last applied or seen
    bool dead_reported = false;
    float last_pos[3] = {};            // owner: where it was last seen alive
    bool going = false;                // puppet: a goto objective is set, to goto_xyz
    float goto_xyz[3] = {};
};
inline std::map<uint32_t, AmbPed> amb_peds;
struct OfferedPed { uint32_t sent; int32_t model; float xyz[3]; };
inline std::map<int32_t, OfferedPed> offered_peds;   // local handle -> offer

void delete_char(int32_t h);
void on_ambient_ped_ack(const uint8_t* p, uint32_t n);
void on_ambient_ped_set(const uint8_t* p, uint32_t n);
void on_ambient_ped_states(const uint8_t* p, uint32_t n);
void on_ambient_ped_remove(const uint8_t* p, uint32_t n);
void on_ambient_ped_damage(const uint8_t* p, uint32_t n);
void amb_peds_counts(int& owned, int& puppets, int& waiting);
// Every frame while ambient is on (runs each 250 ms). `generating`: this game's
// own population is on (the leader, or a follower in a pursuit).
void ambient_peds_frame(bool generating);

}  // namespace coop_core
