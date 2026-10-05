// The game-independent coop client core, part 1: ped sync (PED_TICK, PED_STATE,
// PED_DAMAGE, PED_DROP) and the EXEC bookkeeping it shares with the client.
// Moved out of client/src/vccoop.cpp (docs/HEADLESS_BOT_RESEARCH.md, stage 3) so
// the real client (1.0 backend) and the headless test bot (reVC backend) run the
// same code. Everything game-specific goes through `game` (game.hpp).
#pragma once
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "../coop_protocol.hpp"
#include "game.hpp"

namespace coop_core {

inline constexpr int32_t VEHICLE_HANDLE_BASE = 0x10000;   // a server vehicle's handle: base + its VC:MP id

// Builds one main.scm command as the game's script engine reads it.
struct ScmCode {
    uint8_t b[64] = {};
    size_t n = 2;
    explicit ScmCode(uint16_t op) { std::memcpy(b, &op, 2); }
    ScmCode& i(int32_t v) { b[n++] = 0x01, std::memcpy(b + n, &v, 4), n += 4; return *this; }
    ScmCode& f(float v) { b[n++] = 0x06, std::memcpy(b + n, &v, 4), n += 4; return *this; }
    ScmCode& out(uint16_t local) { b[n++] = 0x03, std::memcpy(b + n, &local, 2), n += 2; return *this; }
    ScmCode& g(uint16_t offset) { b[n++] = 0x02, std::memcpy(b + n, &offset, 2), n += 2; return *this; }   // global variable
    ScmCode& t(const char* label) { std::memcpy(b + n, label, 8), n += 8; return *this; }                // text label, 8 raw bytes
};

// Runs one command; outputs land in `outs`, a condition's result in *cond. False if it faulted.
bool scm_run(const ScmCode& c, int32_t* outs = nullptr, int count = 0, bool* cond = nullptr);

// Peds EXEC created (CREATE_CHAR and friends), let go of at MISSION_CLEANUP.
// `key` is the shadow key the creating command wrote the handle to: the ped's
// id on every client (ped sync).
struct CreatedPed {
    uint32_t key;
    int32_t handle;
    int32_t last_health;   // -1 = unknown
    bool reported_dead;
    int32_t weapons[10][2] = {};   // leader: GET_CHAR_WEAPON_IN_SLOT 1..10 (type, ammo), read once a second
    int32_t money = 0;             // SET_CHAR_MONEY (CPed::bMoneyHasBeenGivenByScript)
    bool drop_done = false;        // death seen: PED_DROP sent (leader) or not ours to send
    uint32_t seated_at = 0;           // follower: last seat change (follow_seat)
    uint16_t last_vehicle = 0;     // server vehicle it was last seen in (0 = on foot); the leader's, for a stream-out
    uint8_t last_seat = 0;         // leader: its seat in last_vehicle (0 driver)
    int32_t last_car_health = 1000; // leader: GET_CAR_HEALTH of that car when last seen (< 250: burning)
    float last_xyz[3] = {};        // follower: where our copy was last seen alive
    bool gone_logged = false;      // follower: our copy is gone; leader: it went with a streamed-out car
    uint32_t recreate_at = 0;         // follower: last attempt to make a lost copy again
    // Leader: its kill order (SET_CHAR_OBJ_KILL_CHAR_*, 0 = none) and the VC:MP
    // id of the player it goes after (-1 none); retargeted to the nearest player.
    uint16_t kill_op = 0;
    int32_t target_id = -1;
    // Follower: steering our copy to the leader's reports (as an ambient puppet).
    float rep_xyz[3] = {}, vel[2] = {}, speed = 0;
    uint32_t rep_at = 0;
    bool going = false, attacking = false;   // a goto objective is set; attacking our player (the leader's says so)
    // Leader: its SET_CHAR_OBJ_GOTO_COORD_ON_FOOT target, and since when it stands still near it
    // (unstick_walkers).
    bool walk_goal = false;
    float goal[2] = {}, still_xyz[3] = {};
    uint32_t still_since = 0;
    float goto_xyz[3] = {};
    bool leader_in_car = false;    // follower: the leader's copy is in a car (last PED_STATE)
    bool boarding = false;         // follower: an enter-as-passenger order is out (follow_seat)
    bool dead_unreported = false;  // follower: our copy died where its death was not reported
};
inline std::vector<CreatedPed> created_peds;
// Follower: to make a copy again when the game lost it (2026-09-28, THE PARTY:
// VC:MP streamed the leader's car out with our Mercedes in it). Per ped key, the
// EXEC that created it and the latest EXEC of each command the story sent it
// since (replies zeroed); run again, they create and set it up the same way.
inline std::map<uint32_t, std::vector<uint8_t>> ped_creation;
inline std::map<uint32_t, std::map<uint16_t, std::vector<uint8_t>>> ped_setup;
// Not setup: removal, position, seat and health come from the sync instead. Nor the camera aimed at
// the ped (POINT_CAMERA_AT_PLAYER/CAR/CHAR): replayed when the ped was made again, it took the
// player's camera with no RESTORE_CAMERA after it (2026-10-04 real test, GENERL3: Diaz's camera on
// the way back with the briefcase).
inline const std::set<uint16_t> NOT_SETUP = {0x009B, 0x01C2, 0x0362, 0x036A, 0x0431, 0x00A1, 0x0223, 0x0173, 0x0321,
                                             0x0157, 0x0158, 0x0159};
// SET_CHAR_OBJ_* (every objective opcode in reference/vc.json): the ped's current order.
inline const std::set<uint16_t> OBJECTIVES = {0x011C, 0x0192, 0x0193, 0x0194, 0x01C9, 0x01CA, 0x01CB, 0x01CC, 0x01CE, 0x01CF,
                                       0x01D0, 0x01D1, 0x01D2, 0x01D3, 0x01D4, 0x01D5, 0x01D8, 0x01D9, 0x01E1, 0x0211,
                                       0x0239, 0x0365, 0x0377, 0x03E2, 0x046B, 0x04C2, 0x04C6, 0x0502, 0x0580};
bool creates_ped(uint16_t opcode);

inline bool coop_leader = false;   // from PED_TICK
inline int coop_leader_id = -1;    // the leader's VC:MP player id, from PED_TICK
inline int coop_my_id = -1;        // our own VC:MP player id, from PED_TICK

// Measurement (engine census): our copies of script peds against the leader's, both on foot.
inline int drift_n = 0;
inline float drift_sum = 0, drift_max = 0;
inline uint32_t drift_key = 0;

struct PedRead {
    bool ok = false;   // false: the ped is gone (e.g. removed with a streamed-out vehicle) or a read faulted; skip it
    bool dead = true;
    float xyz[3] = {}, heading = 0;
    int32_t health = 0;
    bool in_car = false;
};

// The arguments of an EXEC payload (u32 request, u16 opcode, u8 count, args):
// kind and the offset of its value, walked the way exec reads them.
struct ExecArgRef { uint8_t kind; size_t at; };

CreatedPed* find_ped(uint32_t key);
int ped_command(uint16_t opcode, int32_t handle, const int32_t* args = nullptr, int nargs = 0, int32_t* out = nullptr, int outs = 0);
int32_t float_bits(float f);
PedRead read_ped(int32_t h);
void append(std::string& s, const void* v, size_t n);
bool near_our_player(const float* at);
void collect_damage(CreatedPed& ped, const PedRead& r, std::string& out, int& n);
void set_health(int32_t handle, int32_t health);
bool read_weapons(int32_t h, int32_t (&w)[10][2]);
void ped_drop(CreatedPed& ped);
void ped_drop_for(int32_t h, uint32_t key, const int32_t (*last_weapons)[2], int32_t money, bool emergency_checked);
void vehicle_seat_of(int32_t h, uint16_t& vehicle, uint8_t& seat);
void follow_seat(CreatedPed& ped, const PedRead& r, bool in_car, uint16_t vehicle, uint8_t seat, const float* xyz);
int32_t nearest_player(int32_t subject, int32_t& id);
void retarget_kills();
void steer_to(int32_t h, const PedRead& r, const float* xyz, const float* vel, float speed, uint32_t reported, float heading, bool& going,
              float* goto_xyz);
void ped_tick(const uint8_t* p, uint32_t size);
std::vector<ExecArgRef> exec_args(const std::vector<uint8_t>& p);
bool creates_ped_in_car(const std::vector<uint8_t>& creation);
std::vector<uint8_t> on_foot_creation(const std::vector<uint8_t>& creation, const float* xyz);
void recreate_copy(CreatedPed& ped, const float* leader_xyz);
void remake_in_car(CreatedPed& ped);
void ped_state(const uint8_t* p, uint32_t size);
void ped_damage(const uint8_t* p, uint32_t size);

// After an EXEC payload `p` ran (as the command bytes `code`, int32 args after
// the u16 opcode): the ped bookkeeping. `subject_key` is argument 0's shadow key
// (0: none), `outs` the output keys, `made` the ped a creating command made (-1),
// `kill_target` the player id an ARG_NEAREST_PLAYER chose (-2: none in it).
void exec_bookkeeping(const uint8_t* p, uint32_t size, uint16_t opcode, uint32_t subject_key, const std::vector<uint32_t>& outs,
                      int32_t made, int32_t kill_target, const std::vector<uint8_t>& code);

// EXEC (an EXEC payload: u32 request, u16 opcode, u8 count, args; coop_protocol.hpp).
// Server variable key -> this client's value: written by a command's outputs,
// read back for ARG_SHADOW.
inline std::map<uint32_t, int32_t> shadow;

// One EXEC turned into the command bytes the game's script engine runs.
struct ExecCall {
    uint32_t request = 0;            // 0: no reply wanted
    uint16_t opcode = 0;
    std::vector<uint8_t> code;       // the command, with 16 zero bytes after
    std::vector<uint32_t> outs;      // locals 0.. go to these shadow keys
    int32_t first_value = 0;         // argument 0 as resolved (the log, model polls)
    uint32_t subject_key = 0;        // argument 0's shadow key (a script ped's), 0: none
    int32_t kill_target = -2;        // ARG_NEAREST_PLAYER: the player id it chose (-2: none in it)
    int32_t on_standin = -1;         // the server handle of a vehicle argument that is our stand-in
};

// Resolves the arguments: shadows, our player or the leader's ped for ARG_PLAYER,
// the nearest player for ARG_NEAREST_PLAYER, server vehicles (game->resolve_vehicle).
// False: malformed, or a vehicle is not here; the EXEC gets no reply (the server
// falls back after its timeout).
bool exec_prepare(const uint8_t* p, uint32_t size, ExecCall& c);
// A stand-in car (at `xyz`) far from our player waits frozen, as SP's mission cars wait
// (bIsStaticWaitingForCollision) for the collision under them; near again, it moves. Call it for
// each stand-in from the backend's stand-in loop.
void standin_hold(int32_t car, const float* xyz);
// After the host ran c.code (`ran` false: it faulted): the ped bookkeeping, the
// outputs into `shadow`, and EXEC_RESULT if the server asked. `locals` are the
// 16 locals after the run.
void exec_done(const uint8_t* p, uint32_t size, const ExecCall& c, bool ran, bool cond, const int32_t* locals);

}  // namespace coop_core
