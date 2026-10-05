// The SCM VM's world: maps main.scm's world commands onto the stock server's
// PluginFuncs. Coop rules:
//   * The script has one player (index 0). It is the "leader": the first
//     spawned player. Outside a mission, whoever satisfies a player area /
//     locate check becomes leader, so any player can start a mission.
//     During a mission the leader is fixed.
//   * Rewards and player state changes (money, weapons, control, camera,
//     teleports) apply to every player; queries read the leader.
//   * Peds cannot exist on the stock server: they live in the coop clients'
//     games (commands with a ped handle go through EXEC; the leader's client
//     answers). Without a coop client leader, chars are virtual records
//     (position, car). The player's own char maps to the leader.
#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../sdk/VCMP.h"
#include "gxt.hpp"
#include "vm.hpp"

namespace coop {

// A script position is where a ped's feet go; SetPlayerPosition places the
// ped's centre. The game adds GetDistanceFromCentreOfMassToBaseOfModel(), 1.0
// for peds (SP: ms_colModelPed1's box min z is -1.0; see
// CREATE_PLAYER / SET_PLAYER_COORDINATES). Without it the player spawned and
// teleported half underground and fell through (spawn, clothes, cutscene ends).
inline constexpr float PED_BASE = 1.0f;

// Script handles. Server entities keep their id under a tag; our own records
// (virtual chars, blips, car generators, spheres) count up from RECORD_BASE.
inline constexpr int32_t VEHICLE_BASE = 0x10000, OBJECT_BASE = 0x20000, PICKUP_BASE = 0x30000;
inline constexpr int32_t RECORD_BASE = 0x100000;
inline constexpr int32_t PLAYER_CHAR = 0x7FFFFFF0;

// Server console (PluginFuncs::LogMessage) plus server/coop_log.txt, which
// bot test runs can read.
void init_log(PluginFuncs* vc);
void log(const char* format, ...);

class World {
public:
    World(PluginFuncs* vc, scm::Vm& vm) : vc_(vc), vm_(vm) {}

    // models.txt, navig.zon, info.zon, american.gxt from `dir`. Throws on
    // a missing file.
    void load_data(const std::string& dir);

    bool call(scm::Thread& t, const scm::Instruction& ins);   // Vm::world
    void frame(uint32_t now_ms);                             // blips, spheres
    // The script set the radio (SET_RADIO_CHANNEL) in the last 30 s: the station the next
    // car the player gets into should play (main.cpp sets it on that car), else -1.
    int32_t script_radio() const { return script_radio_at_ && now_ - script_radio_at_ < 30000 ? script_radio_ : -1; }
    void on_pickup_picked(int32_t pickup, int32_t player);
    void on_vehicle_explode(int32_t vehicle);
    void on_vehicle_respawn(int32_t vehicle);
    void on_object_shot(int32_t object);   // OnObjectShot: HAS_OBJECT_BEEN_DAMAGED
    void on_standin_state(int32_t player, const uint8_t* p, size_t n);   // STANDIN_STATE
    void drop_standin(int32_t v);          // the story deleted vehicle v: the clients delete its stand-in
    // A vehicle the story did not create (/v, traffic) took server id v: the
    // story's old marks on that id no longer apply (2026-09-29: a /v car was
    // taken for a mission car at Sunshine Autos).
    void forget_car(int32_t v) {
        script_cars_.erase(v), mission_cars_.erase(v), unneeded_cars_.erase(v), exploded_cars_.erase(v), wrecked_cars_.erase(v);
    }
    // /pickups: the script pickups within 30 units; /pickup MODEL TYPE [QTY [here]]:
    // one 2 units in front (or at the player's feet); /collect: press the collect
    // button (pad button 4, Tab/Y) once.
    void debug_pickups(int32_t player);
    void debug_pickup(int32_t player, int32_t model, int32_t type, int32_t quantity, bool here);
    void debug_collect(int32_t player) { collect_debug_.insert(player); }
    void on_player_spawn(int32_t player);
    void on_player_death(int32_t player);   // OnPlayerDeath: remember where, for the next spawn's restart point
    void on_player_disconnect(int32_t player);   // OnPlayerDisconnect: drop his per-player state (the id is reused)
    // /keylog: report every game-key change of a player (to learn the key
    // bits that server/scm/keys.txt maps to pad buttons).
    void on_keys_change(int32_t player, uint32_t old_keys, uint32_t new_keys);
    // /unstuck: give a player back control, camera and a normal screen.
    void unstuck(int32_t player);
    std::set<int32_t> keylog;
    // /learnkeys: prompt a player for one key at a time and write
    // server/scm/keys.txt from what they press.
    void learn_keys(int32_t player);
    void on_key_bind(int32_t player, int32_t bind, bool down);   // OnPlayerKeyBindDown/Up

    int32_t leader();
    void set_leader(int32_t p) { leader_ = p; }        // /leader

    const std::set<int32_t>* coop_clients = nullptr;   // players with the coop client (main.cpp)
    std::function<void(int32_t)> vehicle_created;      // main.cpp: a story vehicle took this server id
    std::function<bool(int32_t)> is_ambient_car;       // main.cpp: a traffic car (GET_RANDOM_CAR_OF_TYPE_IN_AREA picks only these)
    int32_t create_vehicle(int32_t model, int32_t world, float x, float y, float z, float angle, int32_t c1, int32_t c2);
    bool debug_stay = false;   // /startcutscene NAME stay: ignore SET_PLAYER_COORDINATES until CLEAR_CUTSCENE
    void on_audio_status(int32_t player, const uint8_t* payload, size_t size);   // AUDIO_STATUS
    void on_exec_result(int32_t player, const uint8_t* payload, size_t size);    // EXEC_RESULT
    void on_ped_state(int32_t player, const uint8_t* payload, size_t size);      // PED_STATE from the leader
    void on_ped_damage(int32_t player, const uint8_t* payload, size_t size);     // PED_DAMAGE from a non-leader
    void on_ped_drop(int32_t player, const uint8_t* payload, size_t size);       // PED_DROP: a dead ped's weapons/money
    void mission_cleanup();   // MISSION_HAS_FINISHED; also the debug commands' mission end
    // A debug command ended the mission thread before its own cleanup ran (/start, /startcutscene):
    // the blips it made go too. SP has no blip cleanup; a script removes its own on its way out.
    void drop_mission_blips();
    void clear_world();       // /restartstory, load: delete every server entity (the World is destroyed next)
    // /ped MODEL [kill|car|warp|enter]: a client ped 3 units in front of `player` that walks to
    // (or attacks) each client's own player; `car`: driving the nearest vehicle.
    void debug_ped(int32_t player, int32_t model, const std::string& mode, int32_t weapon = 0);
    void debug_crowd(int32_t player, int32_t count, int32_t model);
    void debug_bust(int32_t asker, int32_t player);  // /bust [ID]: a street cop in that player's game, 1 star at least
    void ped_heartbeat(uint32_t now_ms);
    // /clienttest: checks the leader's coop client hooks (script ped creation,
    // blips, damage, IS_CHAR_DEAD, car blips) step by step, PASS/FAIL to
    // `player` and the log. client_test_tick runs it (real time).
    void client_test(int32_t player);
    void client_test_tick(uint32_t now_ms);
    void on_probe_result(int32_t player, const uint8_t* payload, size_t size);   // PROBE_RESULT

    // ---- M6 saves (docs/SAVES_RESEARCH.md §6 S2/S3; the file is saves.cpp) ----
    // WRLD: the world tables a load rebuilds; JRNL: the client-state commands
    // replayed after a load. Take it between two VM ticks.
    void save_state(std::string& wrld, std::string& jrnl);
    // On a freshly built World: recreates everything under the handles the
    // globals hold, clocks at `now_ms` (the saved VM time). `check_only`
    // parses and validates without touching anything (run it before a load
    // tears the old game down). The input is untrusted.
    bool load_state(const std::string& wrld, const std::string& jrnl, uint32_t now_ms, std::string& err,
                    bool check_only = false);
    void replay_journal(int32_t to = -1);   // the JRNL commands on every coop client, or only on `to`
    void on_client_hello(int32_t p);                             // a (late) joiner gets every garage
    void on_garage_event(int32_t player, const uint8_t* payload, size_t size);   // GARAGE_EVENT: a respray
    // The team's wanted level: clamped to the script's maximum, set on every
    // player (VC:MP's own value) and sent to every coop client (WANTED_LEVEL).
    void set_team_wanted(int32_t level, const char* why);
    int32_t team_wanted() const { return team_wanted_; }
    void on_wanted_report(int32_t player, int32_t level);        // WANTED_REPORT: the level a client's own game reached
    void on_player_busted(int32_t player);                       // BUSTED: a client's own game arrested its player
    void on_cutscene_skip(int32_t player) {                      // CUTSCENE_SKIP: the leader skipped the cutscene
        if (cutscene_start_ && player == leader()) cutscene_skipped_ = true, log("[coop] cutscene skipped by player %d", player);
    }
    void set_police(bool on);                                    // /police on|off
    bool police() const { return police_; }
    // /garages: the garages within 150 u (handle, type, state, distance);
    // /garage HANDLE TYPE: retype one as CHANGE_GARAGE_TYPE does (a test aid).
    void debug_garages(int32_t player);
    void debug_garage_type(int32_t player, int32_t handle, int32_t type);
    void debug_rampage(int32_t player, int32_t n);   // /rampage N: the leader to skull N (0..34)
    void debug_cleanup(int32_t player);              // /cleanup: mission cleanup, and every script car no player sits in goes
    void debug_fail(int32_t player);                 // /fail: the running mission takes its fail path (death-arrest)
    void debug_clearpeds(int32_t player);            // /clearpeds: CLEAR_AREA_OF_CHARS over the map on every coop client
    void debug_objective(int32_t player);            // /objective: the last mission text again
    void debug_where(int32_t player);                // /where: the mission blips (or contact points), distance and direction
    void debug_warp(int32_t player, const std::string& arg);   // /warp [N|PLACE]: the team to a contact point or radar icon
    void debug_team(int32_t player);                 // /team: every player, one line each
    void tp_ground(int32_t player, float x, float y);   // /tp X Y: the player's own client finds the ground
    void debug_anim(int32_t player, const std::string& a, const std::string& b);   // /anim NAME | GROUP ID | list
    void debug_sound(int32_t player, const std::string& a);                        // /sound NAME | ID | list
    // A step `ms` from now on the real clock (ped_heartbeat runs it), e.g. after a model or collision load.
    void later(uint32_t ms, std::function<void()> step) { later_.emplace(real_now_ + ms, std::move(step)); }
    // ACTIVATE_SAVE_MENU: the player the save is for (whoever took the save
    // disk, else the leader), handed out once; HAS_SAVE_GAME_FINISHED is true
    // once it has been taken.
    std::optional<int32_t> take_save_request() { auto r = save_request_; save_request_.reset(); return r; }
    const std::string& last_mission() const { return last_mission_; }
    size_t missions_passed() const { return missions_passed_.size(); }

private:
    std::optional<bool> call_player(scm::Thread& t, const scm::Instruction& ins, int32_t L);   // World::call's domain handlers (world_*.cpp): nullopt = not theirs
    std::optional<bool> call_entities(scm::Thread& t, const scm::Instruction& ins, int32_t L);
    std::optional<bool> call_chars(scm::Thread& t, const scm::Instruction& ins, int32_t L);
    std::optional<bool> call_hud(scm::Thread& t, const scm::Instruction& ins, int32_t L);
    std::optional<bool> call_pickups(scm::Thread& t, const scm::Instruction& ins, int32_t L);
    std::optional<bool> call_garages(scm::Thread& t, const scm::Instruction& ins, int32_t L);
    struct Zone {
        std::string name;
        float x1, y1, z1, x2, y2, z2;
    };
    struct Char {   // virtual ped
        int32_t model = 0;
        float x = 0, y = 0, z = 0, heading = 0;
        int32_t car = 0;   // script handle, 0 = on foot
    };
    struct RestartPoint {   // ADD_HOSPITAL_RESTART / ADD_POLICE_RESTART: x, y, z, heading (degrees)
        float x, y, z, heading;
    };
    struct Blip {
        int kind;           // 0 coord, 1 car, 2 char, 3 object, 4 pickup
        bool contact = false; // kind 0 only: ADD_BLIP_FOR_CONTACT_POINT (and its sprite
                               // variants), not ADD_BLIP_FOR_COORD -- the game's DrawBlips
                               // gives only these a ground C3dMarkers cylinder (send_markers)
        bool short_range = false; // ADD_SHORT_RANGE_SPRITE_BLIP_*: shown only near a player
        int32_t display = 3;      // CHANGE_BLIP_DISPLAY: bit 0 marker, bit 1 radar icon (SP eBlipDisplay)
        int32_t target = 0; // script handle for entity blips
        uint32_t key = 0;   // char blips: the ped's shadow key (the variable ADD_BLIP_FOR_CHAR read)
        bool dim = false;   // DIM_BLIP 1 [SP m_bDim = arg != 1, and that flag means bright]
        float x = 0, y = 0, z = 0;
        int32_t colour = 5, scale = 3, sprite = 0;
        int32_t index = -1;      // server blip index
        int32_t checkpoint = -1; // ground marker for coord/contact-point blips (kind 0)
        bool mission = false;    // made by a mission thread (drop_mission_blips)
    };
    struct CarGen {
        float x, y, z, heading;
        int32_t model, c1, c2;
        int32_t vehicle = -1;
    };
    struct Sphere {   // LOCATE with the draw flag: alive while the script keeps asking
        int32_t checkpoint;
        uint32_t last_seen;
        float x, y, z, radius;
    };
    struct ScriptSphere {   // ADD_SPHERE: the checkpoint stand-in, plus where it is (MARKERS)
        int32_t checkpoint;
        float x, y, z, radius;
    };
    // SET_GARAGE: the server runs the state machine the script sees (SP
    // CGarage, docs/GARAGES_RESEARCH.md §5); the clients only move the doors
    // (GARAGES) and run their own Pay'n'Spray. ponytail: mission (1),
    // script-for-car (23) and script (19) rules only; hideouts and import
    // garages keep their doors shut.
    struct Garage {
        float x1, y1, z1, x2, y2, x3, y3, z3;   // corner coords, the game's infX/Y/Z, frontX/Y, rightTopX/Y/Z
        int32_t type;
        bool rotating = false, no_camera = false;   // SET_ROTATING_GARAGE_DOOR, NO_SPECIAL_CAMERA_FOR_THIS_GARAGE
        uint8_t state = 0;                          // SP eGarageState: 0 closed, 1 open, 2 closing, 3 opening, 4 open with car, 5 closed with car
        uint32_t door_until = 0;                    // vm ms: when the door finishes moving
        int32_t target = 0;                         // SET_TARGET_CAR_FOR_MISSION_GARAGE: script car handle
        bool closing_with_target = false;
        bool resprayed = false;                     // HAS_RESPRAY_HAPPENED reads and clears it
        uint32_t message_at = 0;                    // vm ms of its last GA_ message
        bool dirty = true;                          // send GARAGES after this tick
        uint32_t blocked_at = 0;                    // hideout: vm ms a car was last seen in the doorway
        // SP IsPointInsideGarage(pos, margin); zmargin for the height (NaN: margin)
        bool inside(float x, float y, float z, float margin, float zmargin = NAN) const;
    };
    void garage_start(Garage& g);                   // the state a new or retyped garage starts in
    bool free_resprays_ = false;                    // SET_FREE_RESPRAYS
    std::array<uint32_t, 4> cars_collected_{};      // SP CarTypesCollected: Sunshine Autos' lists, a bit per car (saved)
    static int collect_list(int32_t type);          // garage type 8/9/10/22 -> list 0..3, else -1
    static int collect_slot(int list, int32_t model);
    void collect_car(int list, int32_t model);
    void update_garages();
    void send_garages(int32_t to, bool all);

    std::vector<int32_t> players();
    bool pos_of(int32_t player, float& x, float& y, float& z);
    bool in_car(int32_t player);
    // Player area/locate: `test` per candidate; see the leader rule above.
    bool any_player(const scm::Thread& t, const std::function<bool(int32_t)>& test);
    bool entity_pos(int32_t handle, float& x, float& y, float& z);
    int32_t model(int32_t m) const;   // negative = main.scm model table
    int32_t vehicle(int32_t handle) const;
    int32_t object(int32_t handle) const;   // server object id, -1 = not an object handle
    int32_t vehicle_handle(int32_t id) const;   // server vehicle id -> script handle
    // After a load that could not get an entity its old server id back (M6
    // S2): old handle -> the new server id. Empty in every other case.
    std::map<int32_t, int32_t> vehicle_alias_, object_alias_;
    int32_t new_handle(std::map<int32_t, int32_t>& alias, int32_t base, int32_t id);   // CREATE_*: never a handle given out before
    std::set<int32_t> handed_out_;                  // every car/object handle a script got (new_handle)
    std::optional<int32_t> save_request_;
    int32_t saver_ = -1;                     // the last player who took a save disk
    std::string last_mission_;               // REGISTER_MISSION_PASSED's last key: the save name, as in SP
    std::map<std::string, std::string> journal_;   // EXEC body without its last arg -> the last body sent (JRNL)
    void show_blip(Blip& b);
    void refresh_blip(Blip& b);                     // the VC:MP stand-in blip, for players without the coop client
    bool blip_hidden(const Blip& b) const { return b.contact && vm_.mission_running; }   // [SP DrawCoordBlip]
    void send_blips(int32_t to = -1);               // BLIPS: the table to the coop clients (RADAR_RESEARCH S3)
    bool blip_near_player(const Blip& b);
    void send_markers();   // MARKERS: the ground cylinders the coop clients draw themselves
    bool needs_checkpoint();   // someone has no coop client: they need the VC:MP stand-in
    void draw_sphere(float x, float y, float z, float r);
    void message(int type, const std::string& text, int32_t player = -1);
    std::multimap<uint32_t, std::function<void()>> later_;   // real ms -> step (later())
    uint32_t real_now_ = 0;
    std::string last_subtitle_, last_help_;          // the last PRINT*/PRINT_HELP to everyone (/objective)
    std::string zone_name(float x, float y) const;   // the navig.zon zone's GXT name, as the game's zone text
    // Command queries to a client outside any script thread (/tp X Y): request -> player, callback.
    std::map<uint32_t, std::pair<int32_t, std::function<void(const std::vector<int32_t>&)>>> replies_;
    std::string text(const scm::Arg& key, int32_t number = INT32_MIN) const;
    std::string text(const std::string& key, int32_t number = INT32_MIN) const;

    PluginFuncs* vc_;
    scm::Vm& vm_;
    gxt::Text gxt_;
    std::vector<int32_t> models_;
    std::vector<Zone> zones_;
    std::vector<RestartPoint> hospital_restarts_, police_restarts_;   // police: stored, unused (no busted flow)
    std::map<int32_t, std::array<float, 3>> died_at_;   // player -> death position, until their next spawn
    std::set<int32_t> respawn_near_leader_;            // non-leaders who died during a mission
    int32_t leader_ = -1;
    uint32_t now_ = 0, blips_refreshed_ = 0;
    std::map<uint64_t, uint32_t> locate_logged_;   // opcode<<32|ip -> when that LOCATE last logged a hit
    std::set<std::string> missions_passed_;        // REGISTER_MISSION_PASSED: the GXT key of each, for M6 saves

    std::map<int32_t, Char> chars_;
    // Real ped handle -> alive (PED_STATE flags bit 1 = dead). Peds live in
    // the coop clients' games, not chars_; PED_STATE already carries whether
    // each is dead, so IS_CHAR_DEAD reads it here instead of guessing.
    // Missing handle = fall back to the chars_-based answer below.
    std::map<int32_t, bool> client_peds_;
    std::map<int32_t, int32_t> ped_cars_;            // script ped handle -> server vehicle it sits in (leader's PED_STATE)
    std::set<int32_t> ped_drops_;   // ped handles whose death drop was made (PED_DROP once per death)
    std::map<int32_t, Blip> blips_;
    std::string blips_sent_;                         // the last BLIPS payload
    uint32_t blips_sent_at_ = 0;
    std::map<int32_t, std::array<float, 3>> ped_pos_;   // script ped handle -> position (leader's PED_STATE)
    // Measurement (server_census, once a minute): client answers the story waited
    // for, and VC:MP reporter changes of script cars (GetVehicleSyncSource).
    uint32_t exec_waits_ = 0, exec_wait_sum_ = 0, exec_wait_max_ = 0, census_at_ = 0;
    uint16_t exec_wait_op_ = 0;
    std::map<int32_t, int32_t> car_reporter_;
    int reporter_changes_ = 0;
    void server_census();
    std::map<int32_t, CarGen> cargens_;
    std::map<std::string, Sphere> spheres_;          // LOCATE draw flag
    std::map<int32_t, ScriptSphere> script_spheres_;   // ADD_SPHERE handle -> marker
    std::map<int32_t, Garage> garages_;              // SET_GARAGE handle -> definition (see Garage above)
    // A script pickup: the game's CPickup fields we need, since the stock server's
    // own pickup effects are off (isAutomatic 0) and we apply the game's.
    struct Pickup {
        int32_t type, model, quantity;   // VC pickup type; quantity = ammo, money or price (0 = the weapon's default ammo)
        float x, y, z;
        std::string label;               // property pickups: GXT key of the help text
        uint32_t timer = 0;              // vm ms: respawn (hidden) or expiry (ONCE_TIMEOUT(_SLOW), MONEY)
        bool hidden = false;             // taken, in HIDDEN_PICKUP_WORLD until it respawns
        bool parked = false;             // a rampage skull put away while a mission runs
        float revenue = 0;               // ASSET_REVENUE: money waiting, grows at `rate`
        int32_t rate = 0;
        std::set<int32_t> touching;      // property pickups: players standing on it (help once per touch)
        int32_t id = -1;                 // server pickup id: after a load it no longer matches the handle
        bool ammo_taken = false;         // its rounds went into the gun already in the slot (SP m_bWasAmmoCollected)
    };
    std::map<int32_t, Pickup> pickups_;              // pickup handle -> pickup
    std::array<int32_t, 0x800> pickup_gen_{};         // server pickup id -> generation in its handle (0 = unused yet)
    std::set<int32_t> collected_;                    // picked up, not yet reported to the script
    std::map<int32_t, bool> collect_held_;           // player -> collect button (Tab) held last frame
    std::map<int32_t, int32_t> swap_pending_;        // player -> weapon pickup waiting for the collect button (PU_CF1)
    int32_t swap_ok_ = 0;                            // the pickup handle the collect button just confirmed
    std::set<int32_t> collect_debug_;                // /collect: one simulated press per player
    int32_t create_pickup(int32_t model, int32_t type, int32_t quantity, float x, float y, float z,
                          const std::string& label = "", int32_t rate = 0);
    void remove_pickup(int32_t handle);
    bool pickup_goodies(int32_t model, int32_t player);
    void pickup_sound(int32_t player, uint32_t sound, uint32_t param);
    void update_pickups(uint32_t dt);
    std::set<int32_t> unneeded_cars_;                // server vehicle ids the script let go of
    // A car whose position the server copies from the leader's game (a stand-in, or a story car
    // nobody syncs): its speed from those positions, as VC:MP's own stays 0 (ROAD KILL, 2026-10-05).
    struct FollowedCar { float x, y, z; uint32_t at; float speed; };
    std::map<int32_t, FollowedCar> followed_cars_;
    void follow_car(int32_t v, const float* xyz);
    uint32_t script_radio_at_ = 0;                   // vm ms of the last SET_RADIO_CHANNEL, 0 = none
    int32_t script_radio_ = -1;                      // its station, as the game keeps it (9 becomes 10)
    int32_t rc_car_ = -1;                            // GIVE_REMOTE_CONTROLLED_MODEL_TO_PLAYER's vehicle (server id), -1 = none
    float rc_back_[3] = {};                          // where the leader stood before it
    // CREATE_CAR cars. VC:MP respawns a wreck where it was created, which made
    // "destroy the trucks" missions endless: a script car that exploded is
    // deleted at its respawn and its handle stays dead (vehicle() = -1).
    // ponytail: a later non-script vehicle reusing the id is also seen as dead
    // through an old handle; only CREATE_CAR clears the mark.
    std::set<int32_t> script_cars_, exploded_cars_, wrecked_cars_;
    std::set<int32_t> standins_;   // server vehicles a client drives as a local stand-in (hidden here)
    int clear_cars(const std::function<bool(float, float, float)>& inside);   // CLEAR_AREA(_OF_CARS)
    std::set<int32_t> cleared_cargens_;              // car-generator cars CLEAR_AREA hid (HIDDEN_PICKUP_WORLD)
    void restore_cargens();
    std::set<int32_t> mission_cars_, mission_objects_;   // created by mission threads, for mission_cleanup
    int32_t next_path_ = 0;
    int32_t next_handle_ = 1;
    int32_t packages_ = 0;
    std::map<int32_t, float> vehicle_base_;          // model -> centre-to-wheels height
    std::map<int32_t, uint32_t> pad_keys_;           // pad button -> VC:MP game key bits
    std::map<int32_t, std::pair<int32_t, int32_t>> pad_binds_;   // key bind id -> (pad button, vk)
    std::map<int32_t, std::set<int32_t>> held_binds_;            // player -> pad buttons held via binds
    bool button_held(int32_t player, int32_t button);
    std::string data_dir_;
    int32_t learner_ = -1;                           // /learnkeys player, -1 = none
    size_t learn_step_ = 0;
    std::map<int32_t, uint32_t> learned_;
    void prompt_learn();
    float cam_x_ = 0, cam_y_ = 0, cam_z_ = 0;
    uint32_t cutscene_start_ = 0, cutscene_said_ = 0;   // 0 = no cutscene
    bool cutscene_skipped_ = false;                      // CUTSCENE_SKIP for the running one (WAS_CUTSCENE_SKIPPED)
    uint32_t fade_rgb_ = 0, fade_end_ = 0;           // SET_FADING_COLOUR, DO_FADE end (vm time)
    void fade(uint32_t ms, uint16_t direction);
    void send_fade(int32_t player, uint32_t ms, uint16_t direction);
    void send_client(int32_t player, uint8_t type, const std::string& payload);
    void send_all(uint8_t type, const std::string& payload);
    void exec_all(uint16_t opcode, std::initializer_list<int32_t> args);   // one command on every coop client
    struct Audio {                                   // mission audio slot
        uint16_t gen = 0;
        uint32_t since = 0;                          // vm time of the last LOAD/first PLAY/CLEAR
        bool loaded = false, finished = false;
        uint32_t queried = 0;
        uint32_t asked = 0;                          // vm time of the first load check of this gen
        // Set by the first PLAY after a LOAD, so a repeat PLAY (the script
        // reissues it every pass of its wait loop) does not look like a new
        // playback. Reset by LOAD/CLEAR's `a = Audio{...}` via this default.
        bool playing = false;
    };
    std::array<Audio, 2> audio_;
    struct Pending {                                 // a client command the thread waits on
        uint32_t request = 0, ip = 0;
        int32_t player = -1;
        uint32_t sent = 0;
        bool done = false, cond = false;
        std::vector<int32_t> outputs;
    };
    std::map<uint32_t, Pending> pending_;            // thread id -> command
    // Rampages (docs/RAMPAGES_RESEARCH.md R1): the game's own CDarkel runs in the
    // starter's game; READ_KILL_FRENZY_STATUS asks it.
    bool frenzy_on_ = false;
    int32_t frenzy_player_ = -1;                     // the leader who took the skull
    uint32_t frenzy_at_ = 0;
    bool on_mission();                               // OnAMissionFlag (SP IsPlayerOnAMission): story, side missions, rampages
    std::map<uint32_t, int32_t> shadow_;             // variable key -> value the leader's client wrote
    std::map<uint64_t, uint32_t> not_loaded_since_;  // thread id << 32 | ip -> first "not loaded" answer
    uint32_t next_request_ = 0;
    std::string markers_sent_;                       // last MARKERS payload, and when (real clock)
    uint32_t markers_at_ = 0;
    uint32_t ped_tick_sent_ = 0;                     // last PED_TICK broadcast (vm time)
    bool ped_state_logged_ = false, ped_damage_logged_ = false, ped_tick_logged_ = false;   // log the first relay only
    bool ped_death_logged_ = false;   // the first PED_STATE record that flips a ped to dead
    bool audio_logged_ = false;   // the first mission-audio query
    int audio_status_logged_ = 0;   // the first few replies
    bool client_side(scm::Thread& t, const scm::Instruction& ins);
    // Arg index of the ped a client-run command creates, or -1: the same
    // char_mask test client_side uses for "creates a ped", reused so remote()
    // can learn a new ped's handle without a second hand-kept opcode list.
    int creates_ped_arg(const scm::Instruction& ins) const;
    bool remote(scm::Thread& t, const scm::Instruction& ins, bool& result);
    bool ground_z(scm::Thread& t, const scm::Instruction& ins, float x, float y, float& z, bool* answered = nullptr);
    bool audio_command(const scm::Instruction& ins, int32_t slot_1based, const scm::Arg* name, float x, float y, float z);
    std::set<uint16_t> reported_;                    // unimplemented, logged once
    // Story audit additions (docs/STORY_AUDIT.md).
    struct StuckCheck {                              // ADD_STUCK_CAR_CHECK [SP CStuckCarCheck]
        float x, y, z, radius;
        uint32_t time, last;
        bool stuck = false;
    };
    std::map<int32_t, StuckCheck> stuck_checks_;     // car handle -> check
    std::map<int32_t, uint32_t> upsidedown_checks_;  // car handle -> ms upside down [SP CUpsideDownCarCheck]
    int32_t outfit_skin_ = -1;                       // VC:MP skin of the story's last outfit (UNDRESS_CHAR player)
    static bool shop_thread(const scm::Thread& t);   // AMMU1-3, HARD1-3: purchases are the leader's own
    bool is_tommy(int32_t p);                        // skin 0 or an outfit: the story dresses only these players
    // One wanted level for the team (docs/WANTED_RESEARCH.md �3): the server's.
    int32_t team_wanted_ = 0;
    int32_t max_wanted_ = 6;                         // SET_MAX_WANTED_LEVEL (MAIN sets 4 on a new game)
    int wanted_logged_ = 0;                          // set_team_wanted's log lines (capped)
    uint32_t cargens_at_ = 0, money_sent_ = 0;       // restore_cargens / DRIVER_MONEY: last run
    bool markers_logged_ = false;
    std::array<int, 4> markers_counts_{-1, -1, -1, -1};   // send_markers: the counts last logged
    int32_t respray_wanted_ = 0;                     // the level a respray suspended (flashing minimum) ...
    uint32_t respray_at_ = 0;                        // ... and when; SP drops the minimum 20 s later
    bool police_ = true;                             // /police: GTA's own wanted system (crimes, cops, busted) on the clients
    int32_t respray_minimum() const { return now_ - respray_at_ < 20000 ? respray_wanted_ : 0; }
    void send_wanted(int32_t to);                    // WANTED_LEVEL to one coop client
    struct Clock {                                   // DISPLAY_ONSCREEN_TIMER [SP COnscreenTimerEntry]
        int32_t offset;                              // global variable (byte offset)
        bool down;
        std::string text;                            // DISPLAY_ONSCREEN_TIMER_WITH_STRING's label
    };
    std::vector<Clock> clocks_;
    struct Counter {                                 // DISPLAY_ONSCREEN_COUNTER(_WITH_STRING) [SP COnscreenCounterEntry]
        int32_t offset;
        int32_t type;                                // 0 number, 1 bar
        std::string text;
        int32_t slot = 0;                            // DISPLAY_NTH_ONSCREEN_COUNTER's slot - 1 (SP AddCounter pos)
    };
    std::vector<Counter> counters_;
    uint32_t hud_sent_at_ = 0;
    bool hud_shown_ = false;
    void send_hud();                                 // ONSCREEN to every coop client
    bool clocks_frozen_ = false;                     // FREEZE_ONSCREEN_TIMER
    std::set<int32_t> shot_objects_, shot_reported_; // server object ids: shot / shot report enabled
    int32_t stored_hour_ = 0, stored_minute_ = 0;    // STORE_CLOCK
    bool car_upside_down(int32_t v, bool still);
    void update_car_checks(uint32_t dt);
    struct ClientTest {                              // /clienttest in progress
        int32_t asker = -1, player = -1;             // who typed it, whose client runs it
        int step = 0;
        uint32_t now = 0, request = 0, sent = 0, wait_until = 0;   // real ms
        bool done = false, cond = false;
        std::vector<int32_t> out;                    // EXEC outputs or probe values
        int32_t ped = 0, ped_blip = 0, car = -1, car_blip = 0, health = -1;
        int passed = 0, total = 0;
    };
    std::optional<ClientTest> test_;
    void test_check(bool ok, const char* format, ...);
    void test_send(uint8_t type, const std::string& body, bool reply = true);
};

}  // namespace coop
