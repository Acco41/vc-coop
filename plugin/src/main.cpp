// VC:MP coop plugin -- loaded by the stock server64.exe as plugins/coop04rel64.dll.
// M1: server identity, one class (Tommy), the spawn main.scm itself uses, and
// a log line per player lifecycle callback so bot runs can be checked.
// M3: runs main.scm in the SCM VM.
// M4: world commands go to coop::World (world.cpp) on the stock server.
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "../../shared/coop_protocol.hpp"
#include "../sdk/VCMP.h"
#include "ambient_peds.hpp"
#include "vm.hpp"
#include "world.hpp"
#include "saves.hpp"   // M6 saves: /savegame, /loadsave, ACTIVATE_SAVE_MENU

namespace {

PluginFuncs* vc = nullptr;
std::unique_ptr<scm::Vm> vm;
std::unique_ptr<coop::World> world;
double game_ms = 0;
bool story_started = false;   // set by /startstory
std::set<int32_t> coop_clients;   // players whose client answered HELLO

// main.scm's own create_player (opcode 0053 at 0x9B2C). [main.scm]
const float START_X = 83.0f, START_Y = -849.8f, START_Z = 9.3f;

// Builds vm + world from scm/main.scm and starts the MAIN thread, the same
// sequence on_init uses and /restartstory reuses. On an exception, logs it
// and leaves vm/world empty.
void forget_ambient_car(int32_t vehicle);
extern std::set<int32_t> ambient_cars;

void build_vm() {
    try {
        vm = std::make_unique<scm::Vm>(scm::Script::load("scm/main.scm"));   // relative to server64.exe
        world = std::make_unique<coop::World>(vc, *vm);
        world->load_data("scm");
        world->coop_clients = &coop_clients;
        world->vehicle_created = [](int32_t v) { forget_ambient_car(v); };
        world->is_ambient_car = [](int32_t v) { return ambient_cars.count(v) > 0; };
        vm->world = [](scm::Vm&, scm::Thread& t, const scm::Instruction& ins) { return world->call(t, ins); };
        vm->log = [](const std::string& s) { coop::log("%s", s.c_str()); };
        vm->start();   // the MAIN thread runs from the first frame a player is spawned
    } catch (const std::exception& e) {
        coop::log("[coop] main.scm not running: %s", e.what());
        vm.reset();
        world.reset();
    }
}

void read_spawn_screen_angle();

uint8_t on_init() {
    coop::init_log(vc);
    // As on a stock server, server.conf (read by the xmlconf04rel64 plugin that
    // server.cfg loads) holds the name, options, clock, class and spawn camera.
    // Without it these are the defaults.
    if (std::FILE* conf = std::fopen("server.conf", "rb")) {
        std::fclose(conf);
        coop::log("[coop] initialised; server settings from server.conf (xmlconf)");
        read_spawn_screen_angle();
        build_vm();
        ambient_peds::init(vc, &coop_clients);
        return 1;
    }
    vc->SetServerName("VC Coop");
    vc->SetGameModeText("Vice City Story Coop");
    vc->SetServerOption(vcmpServerOptionFriendlyFire, 0);
    vc->SetServerOption(vcmpServerOptionJoinMessages, 1);
    vc->SetServerOption(vcmpServerOptionShowNameTags, 1);
    // The server's defaults are a small box and a frozen clock; single player
    // has the whole map and one game minute per real second.
    vc->SetWorldBounds(5000.0f, -5000.0f, 5000.0f, -5000.0f);
    vc->SetTimeRate(1000);
    vc->SetHour(8);
    vc->SetWeather(0);
    // Tommy is skin 0. No weapons: the story hands them out.
    vc->AddPlayerClass(0, 0xFF8FD8FF, 0, START_X, START_Y, START_Z + coop::PED_BASE, 0.0f, 0, 0, 0, 0, 0, 0);
    vc->SetSpawnPlayerPosition(START_X, START_Y, START_Z + coop::PED_BASE);
    vc->SetSpawnCameraPosition(START_X + 4.0f, START_Y + 4.0f, START_Z + 2.0f);
    vc->SetSpawnCameraLookAt(START_X, START_Y, START_Z);
    coop::log("[coop] initialised, spawn (%.1f, %.1f, %.1f)", START_X, START_Y, START_Z);

    build_vm();
    ambient_peds::init(vc, &coop_clients);
    return 1;
}

void ambient_cars_tick(double real_ms);

void send_to_client(int32_t id, coop_protocol::Type type, const std::string& payload);

// One clock for the radio songs of every coop client (RADIO_CLOCK).
void send_radio_clock(int32_t to) {
    const uint32_t ms = uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    send_to_client(to, coop_protocol::RADIO_CLOCK, std::string(reinterpret_cast<const char*>(&ms), 4));
}

void on_frame(float elapsed_s) {
    static double frame_ms = 0;   // ambient cars live with or without the story
    frame_ms += elapsed_s * 1000.0;
    static double radio_at = 0;
    if (frame_ms >= radio_at) {
        radio_at = frame_ms + 10000;
        for (int32_t p : coop_clients) send_radio_clock(p);
    }
    ambient_cars_tick(frame_ms);
    ambient_peds::tick(frame_ms);
    // MAIN starts when a player types /startstory. After that the script
    // clock runs only while someone is spawned, as the single player game
    // always has a player.
    if (!world) return;
    static double real_ms = 0;   // the ped sync runs with or without the story
    real_ms += elapsed_s * 1000.0;
    world->ped_heartbeat(uint32_t(real_ms));
    world->client_test_tick(uint32_t(real_ms));
    if (!vm || !story_started || world->leader() < 0) return;
    game_ms += elapsed_s * 1000.0;
    vm->tick(uint32_t(game_ms));
    coop::save_after_tick(vc, *vm, *world, uint32_t(game_ms));   // M6: a save the script asked for (saves.cpp)
    world->frame(uint32_t(game_ms));
}

void on_keys_change(int32_t player, uint32_t old_keys, uint32_t new_keys) {
    if (world) world->on_keys_change(player, old_keys, new_keys);
}

void on_bind_down(int32_t player, int32_t bind) {
    if (world) world->on_key_bind(player, bind, true);
}

void on_bind_up(int32_t player, int32_t bind) {
    if (world) world->on_key_bind(player, bind, false);
}

void on_pickup_picked(int32_t pickup, int32_t player) {
    if (world) world->on_pickup_picked(pickup, player);
}

void on_vehicle_explode(int32_t vehicle) {
    if (world) world->on_vehicle_explode(vehicle);
}

bool erase_ambient_car(int32_t vehicle);

void on_vehicle_respawn(int32_t vehicle) {
    if (erase_ambient_car(vehicle)) {   // a wrecked ambient car goes, instead of respawning at its creation spot
        vc->DeleteVehicle(vehicle);
        return;
    }
    if (world) world->on_vehicle_respawn(vehicle);
}

void on_death(int32_t id, int32_t /*killerId*/, int32_t /*reason*/, vcmpBodyPart /*bodyPart*/) {
    if (world) world->on_player_death(id);
}

void on_connect(int32_t id) {
    char name[64] = {};
    vc->GetPlayerName(id, name, sizeof name);
    coop::log("[coop] connect %d '%s'", id, name);
}

void on_disconnect(int32_t id, vcmpDisconnectReason reason) {
    coop::log("[coop] disconnect %d reason %d", id, int(reason));
    coop_clients.erase(id);
    if (world) world->on_player_disconnect(id);   // per-player state must not pass to the next player with this id
}

// server.conf's <PlayerPos ... angle="DEG"/> (script degrees): xmlconf takes
// only x, y, z for the spawn screen, so the facing is ours (NaN: none).
float spawn_screen_angle = NAN;

void read_spawn_screen_angle() {
    std::FILE* f = std::fopen("server.conf", "rb");
    if (!f) return;
    std::string conf;
    char buf[4096];
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) conf.append(buf, n);
    std::fclose(f);
    // The last uncommented <PlayerPos: a commented-out one sits inside <!-- -->.
    for (size_t at = 0; (at = conf.find("<PlayerPos", at)) != std::string::npos; ++at) {
        const size_t open = conf.rfind("<!--", at), close = conf.rfind("-->", at);
        if (open != std::string::npos && (close == std::string::npos || close < open)) continue;
        const size_t end = conf.find('>', at), a = conf.find("angle=\"", at);
        if (end == std::string::npos) break;
        spawn_screen_angle = a < end ? float(std::atof(conf.c_str() + a + 7)) : NAN;   // the last one decides, even without an angle
    }
    if (!std::isnan(spawn_screen_angle)) coop::log("[coop] spawn screen angle %.1f (server.conf)", spawn_screen_angle);
}

uint8_t on_request_class(int32_t id, int32_t offset) {
    coop::log("[coop] request class %d offset %d", id, offset);
    if (!std::isnan(spawn_screen_angle)) vc->SetPlayerHeading(id, spawn_screen_angle * 0.01745329f);   // radians, as GetPlayerHeading
    return 1;
}

uint8_t on_request_spawn(int32_t id) {
    coop::log("[coop] request spawn %d", id);
    return 1;
}

// ---- coop client channel (shared/coop_protocol.hpp) ----------------------

void send_to_client(int32_t id, coop_protocol::Type type, const std::string& payload = {}) {
    const std::string msg = coop_protocol::frame(type, payload);
    vc->SendClientScriptData(id, msg.data(), msg.size());
}

// ---- ambient traffic as server vehicles (M7 S2, RESEARCH §9.10) -------------
// A coop client offers each car its GTA generated; the server makes a VC:MP
// vehicle there, so VC:MP's own enter/jack handshake and its unoccupied-car
// reporter (the nearest player drives the physics and sends 0x34) apply. The
// client deletes its local car and seats a random AI driver in the server car.
// The server caps density per area and removes cars no player is near.
// Density is counted around the player nearest the offer, as SP caps the cars
// around its one player: two players close together share one cap (2026-09-28,
// two clients: counting around each offer's spawn point let both fill a ring).
constexpr float AMBIENT_CAR_AREA = 150.0f;  // SP generates cars 100-120 u out (x GenerationDistMultiplier)
int ambient_cars_per_area = 21;             // 12 * the /ambient multiplier + 3 (SP's MaxNumberOfCarsInUse is 12 * multiplier)
constexpr int AMBIENT_CARS_MAX = 100;
constexpr float AMBIENT_CAR_CULL = 250.0f;  // backstop; SP removes random cars beyond 120 u * GenerationDistMultiplier on screen
constexpr float AMBIENT_CAR_KEEP = 250.0f;  // a player this near must agree before a car goes (AMBIENT_CAR_FAR); covers the on-screen range
std::set<int32_t> ambient_cars;
std::string ambient_payload;   // the last /ambient on, for coop clients that join later
// Per coop client: when its last AMBIENT_CAR_FAR came, and the ids it listed.
struct FarList { double at = -1e9; std::set<int32_t> ids; };
std::map<int32_t, FarList> far_lists;
std::map<int32_t, double> ambient_born;   // vehicle -> when made: 5 s before SP's removal rule applies
double ambient_now = 0;

void on_ambient_car_far(int32_t player, const uint8_t* p, size_t n) {
    if (n < 1 || n != 1 + p[0] * 2u) return;
    FarList& f = far_lists[player];
    f.at = ambient_now;
    f.ids.clear();
    for (int i = 0; i < p[0]; ++i) f.ids.insert(p[1 + 2 * i] | p[2 + 2 * i] << 8);
}

// Single player removes a random car off screen beyond 40 u or anywhere beyond
// 120 u times GenerationDistMultiplier (SP CCarCtrl::PossiblyRemoveVehicle).
// An ambient car goes once every player within AMBIENT_CAR_KEEP (2D) has its
// client list it as removable; a player without a fresh list (a stock client)
// vetoes while that near.
bool ambient_car_removable(int32_t v, float x, float y) {
    for (int32_t p = 0; p < 100; ++p) {
        float px, py, pz;
        if (!vc->IsPlayerConnected(p) || !vc->IsPlayerSpawned(p) || vc->GetPlayerPosition(p, &px, &py, &pz) != vcmpErrorNone) continue;
        if (std::hypot(px - x, py - y) > AMBIENT_CAR_KEEP) continue;
        auto f = far_lists.find(p);
        if (f == far_lists.end() || ambient_now - f->second.at > 3000 || !f->second.ids.count(v)) return false;
    }
    return true;
}

float nearest_player_dist(float x, float y, float z) {
    float best = 1e9f;
    for (int32_t p = 0; p < 100; ++p) {
        float px, py, pz;
        if (!vc->IsPlayerConnected(p) || !vc->IsPlayerSpawned(p) || vc->GetPlayerPosition(p, &px, &py, &pz) != vcmpErrorNone) continue;
        best = std::min(best, std::hypot(px - x, py - y, pz - z));
    }
    return best;
}

void on_ambient_car(int32_t player, const uint8_t* p, size_t n) {
    if (n < 32) return;
    uint32_t key;
    int32_t model, c1, c2;
    float x, y, z, heading;
    std::memcpy(&key, p, 4), std::memcpy(&model, p + 4, 4);
    std::memcpy(&x, p + 8, 4), std::memcpy(&y, p + 12, 4), std::memcpy(&z, p + 16, 4), std::memcpy(&heading, p + 20, 4);
    std::memcpy(&c1, p + 24, 4), std::memcpy(&c2, p + 28, 4);
    int32_t id = -1;
    const char* why = "";
    float cx = x, cy = y, best = 1e9f;   // the nearest player: the centre of the count
    for (int32_t q = 0; q < 100; ++q) {
        float px, py, pz;
        if (!vc->IsPlayerConnected(q) || !vc->IsPlayerSpawned(q) || vc->GetPlayerPosition(q, &px, &py, &pz) != vcmpErrorNone) continue;
        if (const float d = std::hypot(px - x, py - y); d < best) best = d, cx = px, cy = py;
    }
    int near = 0;
    for (int32_t v : ambient_cars) {
        float vx, vy, vz;
        if (vc->GetVehiclePosition(v, &vx, &vy, &vz) == vcmpErrorNone && std::hypot(vx - cx, vy - cy) < AMBIENT_CAR_AREA) ++near;
    }
    if (model < 130 || model > 236 || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) || !std::isfinite(heading))
        why = "bad data";
    else if (world && player != world->leader())   // only the leader's game makes traffic (2026-09-29, design rule)
        why = "not the leader";
    else if (near >= ambient_cars_per_area || int(ambient_cars.size()) >= AMBIENT_CARS_MAX)
        why = "density";
    else if ((id = vc->CreateVehicle(model, 1, x, y, z, heading * 3.14159265f / 180.0f, c1, c2)) < 0)
        why = "CreateVehicle failed";
    if (id >= 0) {
        vc->SetVehicleIdleRespawnTimer(id, 0x7FFFFFFF);   // never back to its creation spot
        ambient_cars.insert(id);
        ambient_born[id] = ambient_now;
        if (world) world->forget_car(id);
    }
    static int logged = 0;
    if (logged < 200 && ++logged)
        coop::log("[coop] ambient car from %d: model %d at (%.0f, %.0f, %.0f) -> %s%s (%d near, %zu total)", player, model, x, y, z,
                  id >= 0 ? "vehicle " : "refused, ", id >= 0 ? std::to_string(id).c_str() : why, near, ambient_cars.size());
    std::string reply(8, '\0');
    std::memcpy(reply.data(), &key, 4), std::memcpy(reply.data() + 4, &id, 4);
    send_to_client(player, coop_protocol::AMBIENT_CAR_ACK, reply);
}

// Every second: forget cars that are gone, delete those no player needs any
// more (unless a player sits in one).
void ambient_cars_tick(double real_ms) {
    static double next = 0;
    ambient_now = real_ms;
    if (real_ms < next || ambient_cars.empty()) return;
    next = real_ms + 1000;
    int removed = 0;
    std::set<int32_t> occupied;
    for (int32_t p = 0; p < 100; ++p)
        if (vc->IsPlayerConnected(p) && vc->GetPlayerVehicleId(p) > 0) occupied.insert(vc->GetPlayerVehicleId(p));
    for (auto it = ambient_cars.begin(); it != ambient_cars.end();) {
        float x, y, z;
        if (!vc->CheckEntityExists(vcmpEntityPoolVehicle, *it) || vc->GetVehiclePosition(*it, &x, &y, &z) != vcmpErrorNone) {
            ambient_born.erase(*it);
            it = ambient_cars.erase(it);
        } else if (!occupied.count(*it) && (nearest_player_dist(x, y, z) > AMBIENT_CAR_CULL ||
                                            (real_ms - ambient_born[*it] > 5000 && ambient_car_removable(*it, x, y)))) {
            vc->DeleteVehicle(*it);
            ambient_born.erase(*it);
            it = ambient_cars.erase(it);
            ++removed;
        } else {
            ++it;
        }
    }
    static int logged = 0;
    if (removed && logged < 100 && ++logged) coop::log("[coop] ambient cars: %d removed as SP would, %zu left", removed, ambient_cars.size());
}

bool erase_ambient_car(int32_t vehicle) { return ambient_born.erase(vehicle), ambient_cars.erase(vehicle) > 0; }

void forget_ambient_car(int32_t vehicle) { ambient_cars.erase(vehicle), ambient_born.erase(vehicle); }

void clear_ambient_cars() {
    for (int32_t v : ambient_cars)
        if (vc->CheckEntityExists(vcmpEntityPoolVehicle, v)) vc->DeleteVehicle(v);
    ambient_cars.clear();
    ambient_born.clear();
}

// Measurement (2026-09-24): jacking a traffic car throws the player off on the
// first try. Log VC:MP's enter/exit events for ambient cars to see the sequence.
uint8_t on_request_enter_vehicle(int32_t player, int32_t vehicle, int32_t slot) {
    if (ambient_cars.count(vehicle))
        coop::log("[coop] ambient car %d: player %d asks to enter, seat %d; driver ejected on the coop clients", vehicle, player, slot);
    // Any driver's seat: the clients put out a ped of ours driving it (an ambient
    // driver, or a script ped: MALL SHOOTOUT's biker, 2026-09-28); a player driver
    // is left to VC:MP's own jack.
    if (slot == 0) {
        for (int32_t p : coop_clients) send_to_client(p, coop_protocol::AMBIENT_EJECT, std::string(reinterpret_cast<const char*>(&vehicle), 4));
        static int logged = 0;
        if (!ambient_cars.count(vehicle) && logged < 50 && ++logged)
            coop::log("[coop] vehicle %d: player %d asks for the driver's seat; eject sent to the coop clients", vehicle, player);
    }
    return 1;
}

// Radio: each client gives a car its own random station when VC:MP streams it in
// (the stream-in packet carries none), and the server passes a driver's change
// (0x53) only to the occupants at that moment, so players in one car heard
// different stations (2026-09-28). VC:MP sends the stored station (0x9B, with
// the lock flag) to every occupant when the radio lock changes: toggling it
// twice on each entry puts everyone inside on the car's station.
void sync_vehicle_radio(int32_t vehicle) {
    const uint8_t locked = vc->GetVehicleOption(vehicle, vcmpVehicleOptionRadioLocked);
    vc->SetVehicleOption(vehicle, vcmpVehicleOptionRadioLocked, !locked);
    vc->SetVehicleOption(vehicle, vcmpVehicleOptionRadioLocked, locked);
    static int logged = 0;
    if (logged < 30 && ++logged) coop::log("[coop] radio: vehicle %d station %d sent to its occupants", vehicle, vc->GetVehicleRadio(vehicle));
}

void on_enter_vehicle(int32_t player, int32_t vehicle, int32_t slot) {
    if (ambient_cars.count(vehicle)) coop::log("[coop] ambient car %d: player %d entered, seat %d", vehicle, player, slot);
    // A station the script just chose goes on the car (SP m_bRadioSetByScript: INTRO's 9
    // keeps Ken's car quiet in the last scene; the car's own station played, 2026-10-05).
    if (const int32_t station = world ? world->script_radio() : -1; station >= 0) {
        const vcmpError e = vc->SetVehicleRadio(vehicle, station);
        coop::log("[coop] radio: vehicle %d set to the script's station %d (error %d)", vehicle, station, int(e));
    }
    sync_vehicle_radio(vehicle);
}

void on_exit_vehicle(int32_t player, int32_t vehicle) {
    if (ambient_cars.count(vehicle)) coop::log("[coop] ambient car %d: player %d left", vehicle, player);
}

void on_client_script_data(int32_t id, const uint8_t* data, size_t size) {
    if (size < 5 || std::memcmp(data, coop_protocol::MAGIC, 4) != 0) {
        coop::log("[coop] script data from %d, %zu bytes, not ours", id, size);
        return;
    }
    if (data[4] == coop_protocol::HELLO_ACK && size >= 9) {
        uint32_t version;
        std::memcpy(&version, data + 5, 4);
        coop_clients.insert(id);
        if (world) world->replay_journal(id), world->on_client_hello(id);   // a late joiner gets the building swaps, zones, roads, gangs, garages
        if (!ambient_payload.empty()) send_to_client(id, coop_protocol::AMBIENT, ambient_payload);   // and the population setting
        send_radio_clock(id);
        coop::log("[coop] player %d has the coop client (protocol %u)%s", id, version,
                  version != coop_protocol::VERSION ? ": not the server's, sync may break" : "");
        if (version != coop_protocol::VERSION)   // kept as a coop client (not kicked), but told why things break
            vc->SendClientMessage(id, 0xFF8080FF, "Your coop client is outdated (protocol %u, server %u): please update it.", version,
                                  coop_protocol::VERSION);
        else
            vc->SendClientMessage(id, 0x80FF80FF, "Coop client detected (protocol %u).", version);
    } else if (data[4] == coop_protocol::AUDIO_STATUS && world) {
        world->on_audio_status(id, data + 5, size - 5);
    } else if (data[4] == coop_protocol::EXEC_RESULT && world) {
        world->on_exec_result(id, data + 5, size - 5);
    } else if (data[4] == coop_protocol::PED_STATE && world) {
        world->on_ped_state(id, data + 5, size - 5);
    } else if (data[4] == coop_protocol::PED_DAMAGE && world) {
        world->on_ped_damage(id, data + 5, size - 5);
    } else if (data[4] == coop_protocol::AMBIENT_CAR) {
        on_ambient_car(id, data + 5, size - 5);
    } else if (data[4] == coop_protocol::WANTED_REPORT && world && size >= 6) {
        world->on_wanted_report(id, data[5]);
    } else if (data[4] == coop_protocol::BUSTED && world) {
        world->on_player_busted(id);
    } else if (data[4] == coop_protocol::CUTSCENE_SKIP && world) {
        world->on_cutscene_skip(id);
    } else if (data[4] == coop_protocol::GARAGE_EVENT && world) {
        world->on_garage_event(id, data + 5, size - 5);
    } else if (data[4] == coop_protocol::STANDIN_STATE && world) {
        world->on_standin_state(id, data + 5, size - 5);
    } else if (data[4] == coop_protocol::AMBIENT_CAR_FAR) {
        on_ambient_car_far(id, data + 5, size - 5);
    } else if (data[4] == coop_protocol::AMBIENT_PED) {
        if (!world || id == world->leader()) ambient_peds::on_offer(id, data + 5, size - 5);
        else if (size >= 9)   // only the leader's game makes peds (2026-09-29, design rule): key 0 = refused
            send_to_client(id, coop_protocol::AMBIENT_PED_ACK, std::string(reinterpret_cast<const char*>(data + 5), 4) + std::string(4, '\0'));
    } else if (data[4] == coop_protocol::AMBIENT_PED_STATES) {
        ambient_peds::on_states(id, data + 5, size - 5);
    } else if (data[4] == coop_protocol::AMBIENT_PED_DAMAGE) {
        ambient_peds::on_damage(id, data + 5, size - 5);
    } else if (data[4] == coop_protocol::AMBIENT_CENSUS) {
        coop::log("[coop] ambient census from %d: %.*s", id, int(size - 5), reinterpret_cast<const char*>(data + 5));
    } else if (data[4] == coop_protocol::PED_DROP && world) {
        world->on_ped_drop(id, data + 5, size - 5);
    } else if (data[4] == coop_protocol::PROBE_RESULT && world) {
        world->on_probe_result(id, data + 5, size - 5);
    } else if (data[4] >= coop_protocol::SAVE_CHUNK && data[4] <= 59) {   // M6 saves: SAVE_DONE, LOAD_CHUNK (saves.cpp)
        coop::save_client_data({vc, vm, world, game_ms, story_started, build_vm, clear_ambient_cars}, id, data[4], data + 5, size - 5);
    }
}

void on_spawn(int32_t id) {
    float x, y, z;
    vc->GetPlayerPosition(id, &x, &y, &z);
    // VC:MP's client blocks hits within one team even with friendly fire on
    // (2026-10-01 run: same class = same team = no damage, different classes
    // hurt). Each class in server.conf has its own team, so two players on one
    // class shared it. One team per player makes PvP work for every pick.
    vc->SetPlayerTeam(id, id);
    coop::log("[coop] spawn %d at (%.2f, %.2f, %.2f), team %d, friendly fire %d", id, x, y, z, vc->GetPlayerTeam(id),
              vc->GetServerOption(vcmpServerOptionFriendlyFire));
    if (world) world->on_player_spawn(id);
    if (!coop_clients.count(id)) send_to_client(id, coop_protocol::HELLO);
}

// ---- debug: /start MISSION, /startcutscene NAME [stay] ----------------------

std::string lower(std::string s) {
    for (char& c : s) c = char(std::tolower(uint8_t(c)));
    return s;
}

// The instructions of the code region (MAIN or one mission) starting at `start`.
std::vector<scm::Instruction> decode_region(uint32_t start) {
    std::vector<scm::Instruction> out;
    const uint32_t end = vm->script.region_end(start);
    for (uint32_t at = start; at < end;) {
        out.push_back(vm->script.decode(at));
        at += out.back().size;
    }
    return out;
}

// Ends the running mission (its thread only: no mission cleanup, debug use).
void end_mission() {
    bool ended = false;
    for (auto& t : vm->threads)
        if (t->mission_flag && t->alive) {
            coop::log("[coop] debug: ending mission '%s'", t->name.c_str());
            t->alive = false;
            ended = true;
        }
    vm->mission_running = false;
    if (world) world->mission_cleanup();
    if (world && ended) world->drop_mission_blips();   // its own cleanup never ran
}

void start_mission(int32_t id, const std::string& name) {
    const auto& missions = vm->script.missions;
    for (size_t m = 0; m < missions.size(); ++m) {
        uint32_t at = missions[m];
        for (int i = 0; i < 50 && at < vm->script.region_end(missions[m]); ++i) {   // SCRIPT_NAME comes first
            scm::Instruction ins = vm->script.decode(at);
            at += ins.size;
            if (ins.opcode != 0x03A4 || lower(ins.args[0].text) != lower(name)) continue;
            end_mission();
            vm->start_thread(missions[m], true).mission_flag = true;
            vm->mission_running = true;
            coop::log("[coop] debug: player %d started mission %zu '%s'", id, m, name.c_str());
            vc->SendClientMessage(-1, 0xFFFF00FF, "Debug: mission %zu '%s' started.", m, name.c_str());
            return;
        }
    }
    vc->SendClientMessage(id, 0xFF8080FF, "No mission named '%s'.", name.c_str());
}

void start_cutscene(int32_t id, const std::string& name, bool stay) {
    // Setup commands that may precede LOAD_CUTSCENE; the thread starts at the
    // first of the run of these (plus the wait loops between them) before it.
    static const std::set<uint16_t> SETUP = {
        0x023C, 0x02F3, 0x0247, 0x044D, 0x0169, 0x0001, 0x01B6, 0x00C0, 0x04BB, 0x0522, 0x03AF, 0x03AD,
        0x03EF, 0x04E4, 0x03CB, 0x04F9, 0x038B, 0x0363, 0x0055, 0x0569,
    };
    std::vector<uint32_t> regions = {vm->script.code_start};
    regions.insert(regions.end(), vm->script.missions.begin(), vm->script.missions.end());
    for (uint32_t region : regions) {
        auto code = decode_region(region);
        for (size_t c = 0; c < code.size(); ++c) {
            if (code[c].opcode != 0x02E4 || lower(code[c].args[0].text) != lower(name)) continue;
            // The nearest special character/model load before the cutscene, then back over setup commands.
            size_t s = c;
            for (size_t k = c; k > 0 && c - k < 400; --k)
                if (code[k - 1].opcode == 0x023C || code[k - 1].opcode == 0x02F3) {
                    s = k - 1;
                    break;
                }
            while (s > 0 && SETUP.count(code[s - 1].opcode)) --s;
            end_mission();
            for (int32_t p = 0; p < int32_t(vc->GetMaxPlayers()); ++p)
                if (coop_clients.count(p)) send_to_client(p, coop_protocol::CUTSCENE_RESET);
            // A mission first runs its own start (SCRIPT_NAME, variable resets such as
            // INTRO's skip state &52, LOAD_MISSION_TEXT) up to its first WAIT.
            const bool in_mission = region != vm->script.code_start;
            scm::Thread& t = vm->start_thread(in_mission ? region : code[s].offset, in_mission);
            if (in_mission) t.jump_at_wait = code[s].offset;
            // Special characters the cutscene's objects use (CREATE_CUTSCENE_OBJECT
            // 109.. = slot model - 108) but that the chosen range does not load were
            // loaded earlier in the mission: replay each slot's latest load, then
            // LOAD_ALL_MODELS_NOW. Without it LAW_2C's slot 3 object had no model,
            // SET_CUTSCENE_ANIM faulted on the client and the game crashed later.
            std::set<int32_t> loaded;
            for (size_t k = s; k < c; ++k)
                if (code[k].opcode == 0x023C && code[k].args[0].type != scm::GLOBAL_VAR && code[k].args[0].type != scm::LOCAL_VAR)
                    loaded.insert(code[k].args[0].i);
            for (size_t k = c; k < code.size() && code[k].opcode != 0x02E7; ++k) {
                if (code[k].opcode != 0x02E5) continue;
                const int32_t slot = code[k].args[0].i - 108;
                if (code[k].args[0].type == scm::GLOBAL_VAR || code[k].args[0].type == scm::LOCAL_VAR || slot < 1 || slot > 21 ||
                    !loaded.insert(slot).second)
                    continue;
                for (size_t j = s; j > 0; --j)
                    if (code[j - 1].opcode == 0x023C && code[j - 1].args[0].i == slot) {
                        t.preload.push_back(code[j - 1].offset);
                        break;
                    }
            }
            if (!t.preload.empty())
                for (const auto& in : code)
                    if (in.opcode == 0x038B) {
                        t.preload.push_back(in.offset);
                        break;
                    }
            t.name = "cut " + lower(name);
            t.mission_flag = region != vm->script.code_start;
            vm->mission_running = t.mission_flag;
            if (world) world->debug_stay = stay;
            coop::log("[coop] debug: player %d started cutscene '%s' at 0x%X (LOAD_CUTSCENE at 0x%X)%s, %zu preloads", id,
                      name.c_str(), code[s].offset, code[c].offset, stay ? ", players stay put" : "", t.preload.size());
            vc->SendClientMessage(-1, 0xFFFF00FF, "Debug: cutscene '%s' from 0x%X%s.", name.c_str(), code[s].offset,
                                  stay ? ", players stay put" : "");
            return;
        }
    }
    vc->SendClientMessage(id, 0xFF8080FF, "No LOAD_CUTSCENE '%s' in main.scm.", name.c_str());
}

// /restartstory: wipe what the running story left in the world, let the coop
// clients go, and reload main.scm from the start. Players stay connected and
// go back to the story's start position. Works whether or not the story was
// already running.
void restart_story(int32_t id) {
    if (world) {
        world->mission_cleanup();   // MISSION_CLEANUP to clients, control/screen back to everyone
        for (int32_t p = 0; p < int32_t(vc->GetMaxPlayers()); ++p)
            if (coop_clients.count(p)) send_to_client(p, coop_protocol::CUTSCENE_RESET);
        world->clear_world();
    }
    clear_ambient_cars();   // stale ambient ids could match new script cars
    ambient_peds::clear();
    // World holds a reference to Vm, so destroy it before the Vm it points at.
    const int32_t lead = world ? world->leader() : -1;   // a fresh World would pick the lowest spawned id
    world.reset();
    vm.reset();
    build_vm();
    if (world) world->set_leader(lead);
    game_ms = 0;
    story_started = true;
    for (int32_t p = 0; p < int32_t(vc->GetMaxPlayers()); ++p)
        if (vc->IsPlayerSpawned(p)) vc->SetPlayerPosition(p, START_X, START_Y, START_Z + coop::PED_BASE);
    coop::log("[coop] player %d restarted the story", id);
    vc->SendClientMessage(-1, 0xFFFF00FF, "The story has restarted.");
}

scm::Thread* mission_thread() {
    for (auto& t : vm->threads)
        if (t->alive && t->mission_flag) return t.get();
    return nullptr;
}

// /pass: the mission thread jumps to its passed block, which every story
// mission reaches by a GOTO and leaves by the RETURN of the body's outer
// GOSUB (checked for all 57 REGISTER_MISSION_PASSED in main.scm): the jump
// target nearest before REGISTER_MISSION_PASSED, with only the outermost
// return address left on the stack. Then the mission's own cleanup runs.
void pass_mission(int32_t id) {
    scm::Thread* t = vm ? mission_thread() : nullptr;
    const auto& missions = vm ? vm->script.missions : std::vector<uint32_t>();
    size_t m = missions.size();
    for (size_t i = 0; t && i < missions.size(); ++i)
        if (t->ip >= missions[i] && t->ip < vm->script.region_end(missions[i])) m = i;
    if (!t || t->sp <= 0 || m == missions.size()) {
        vc->SendClientMessage(id, 0xFF8080FF, "/pass: no mission to pass (or it is not inside a GOSUB yet).");
        return;
    }
    const auto code = decode_region(missions[m]);
    uint32_t reg = 0, start = 0;
    for (const auto& in : code)
        if (in.opcode == 0x0318 && !reg) reg = in.offset;   // REGISTER_MISSION_PASSED
    for (const auto& in : code)
        if ((in.opcode == 0x0002 || in.opcode == 0x004D || in.opcode == 0x0050) && !in.args.empty()) {   // GOTO, GOTO_IF_FALSE, GOSUB
            const uint32_t to = vm->script.resolve_label(in.args[0].i, in.offset);
            if (to <= reg && to > start) start = to;
        }
    if (!reg || !start) {
        vc->SendClientMessage(id, 0xFF8080FF, "/pass: '%s' has no passed block.", t->name.c_str());
        return;
    }
    t->sp = 1;
    t->ip = start;
    t->wake_time = vm->now;
    t->deatharrest_executed = false;
    t->andor = 0, t->not_flag = false;
    coop::log("[coop] player %d used /pass: '%s' jumps to its passed block at 0x%X", id, t->name.c_str(), start);
    vc->SendClientMessage(-1, 0xFFFF00FF, "Mission '%s' passed (/pass).", t->name.c_str());
}

// /mission: the running mission's thread, where it is and what it waits on.
void mission_info(int32_t id) {
    scm::Thread* t = vm ? mission_thread() : nullptr;
    if (!t) {
        vc->SendClientMessage(id, 0xFFFF00FF, "No mission is running.");
        return;
    }
    const scm::Instruction in = vm->script.decode(t->ip);
    vc->SendClientMessage(id, 0xFFFF00FF, "Mission '%s' at 0x%X: %s%s, GOSUB depth %d%s", t->name.c_str(), t->ip,
                          in.negated ? "NOT " : "", in.info ? in.info->name : "?", t->sp,
                          t->wake_time > vm->now ? ", in a WAIT" : "");
    coop::log("[coop] /mission: '%s' at 0x%X (%04X), sp %d, wake %u, now %u", t->name.c_str(), t->ip, in.opcode, t->sp,
              t->wake_time, vm->now);
}

uint8_t on_command(int32_t id, const char* text) {
    // "start NAME", "startcutscene NAME [stay]": need the story running (MAIN sets up the globals).
    char word[32] = {}, name[16] = {}, extra[16] = {};
    const int words = std::sscanf(text, "%31s %15s %15s", word, name, extra);
    const int32_t L = world ? world->leader() : -1;
    if (std::strcmp(word, "leader") == 0) {   // "leader": who leads; "leader ID": the leader passes the role on
        char* end;   // "leader abc" is not player 0
        if (words < 2) {
            vc->SendClientMessage(id, 0xFFFF00FF, "The leader is player %d.", L);
        } else if (L >= 0 && id != L) {
            vc->SendClientMessage(id, 0xFF8080FF, "Only the leader (player %d) can pass the role on.", L);
        } else if (const int32_t to = int32_t(std::strtol(name, &end, 10)); *end || !world || !vc->IsPlayerSpawned(to)) {
            vc->SendClientMessage(id, 0xFF8080FF, "Player %s is not spawned.", name);
        } else {
            world->set_leader(to);
            coop::log("[coop] player %d made player %d the leader", id, to);
            vc->SendClientMessage(-1, 0xFFFF00FF, "Player %d is the leader now.", to);
        }
        return 1;
    }
    if (std::strcmp(word, "help") == 0) {   // "help NAME": what /NAME does; each line under VC:MP's 99-character cut
        static const std::map<std::string, std::vector<const char*>> HELP = {
            {"commands", {"/commands: lists every command, by who can use it."}},
            {"help", {"/help NAME: what /NAME does and its arguments."}},
            {"tp", {"/tp X Y [Z]: teleports you to those coordinates. No Z: onto the ground there",
                    "(your coop client finds it about 1.5 s after the jump)."}},
            {"goto", {"/goto: teleports you 2 units behind the leader.",
                      "/goto ID|NAME: behind that player instead (player id, or part of a nick)."}},
            {"team", {"/team: every player: id, nick, health, armour, distance to the leader, car, coop client."}},
            {"objective", {"/objective: shows the last mission text and help box again, to you only."}},
            {"where", {"/where: the mission's blips (off a mission: the contact points), nearest first,",
                       "with the area, distance and direction."}},
            {"fix", {"/fix: repairs the car you are in (health, damage, tyres). Not during a mission."}},
            {"anim", {"/anim NAME: you play that animation (/anim list shows the names).",
                      "/anim GROUP ID: any animation by number (reference/animations_vc.txt)."}},
            {"sound", {"/sound NAME: plays a game sound where you stand (/sound list shows the names).",
                       "/sound ID: any sound by number (reference/sounds.txt)."}},
            {"fail", {"/fail (leader): the running mission fails as if the leader died (its own fail path)."}},
            {"pass", {"/pass (leader): the running mission jumps to its passed block: reward, then cleanup."}},
            {"mission", {"/mission (leader): the running mission, its address, the command it is on, GOSUB depth."}},
            {"warp", {"/warp (leader): lists the mission's blips and story pickups, then contacts and icons.",
                      "/warp N or /warp WORDS (part of a description, e.g. avery): brings the team there."}},
            {"time", {"/time HH [MM] (leader): sets the clock for everyone."}},
            {"weather", {"/weather 0-5 (leader): 0 sunny, 1 cloudy, 2 rain, 3 fog, 4 extra sunny, 5 hurricane."}},
            {"health", {"/health (leader): every spawned player's health to 100 (the story's cap)."}},
            {"armour", {"/armour (leader): every spawned player's armour to 100."}},
            {"bust", {"/bust [ID] (leader): a cop spawns 8 units in front of player ID (default you) and tries",
                      "to arrest him; the team gets 1 star at least. Needs /police on."}},
            {"clearpeds", {"/clearpeds (leader): deletes released script peds and ambient peds on every coop client.",
                           "A running mission's own peds and the players stay."}},
            {"v", {"/v MODEL: a vehicle of that model 5 units in front of you (debug)."}},
            {"wep", {"/wep ID [AMMO]: gives you weapon ID with AMMO rounds (default 500)."}},
            {"pos", {"/pos: your position, heading and world; in a car, its model, health, colours and seat."}},
            {"leader", {"/leader: shows who leads. /leader ID (leader only): passes the role to player ID."}},
            {"unstuck", {"/unstuck: gives you back control, the camera and a normal screen."}},
            {"pickups", {"/pickups: lists the script pickups within 30 units (debug)."}},
            {"collect", {"/collect: presses the collect button (Tab/Y) once for you (debug)."}},
            {"coopclients", {"/coopclients: the players who run the coop client."}},
            {"scm", {"/scm: script state: threads, running mission and its address, leader, command count."}},
            {"clienttest", {"/clienttest: tests the leader's coop client hooks step by step (PASS/FAIL)."}},
            {"learnkeys", {"/learnkeys: asks you for one key at a time and writes server/scm/keys.txt."}},
            {"keylog", {"/keylog: toggles a report of your game-key changes (press one key at a time)."}},
            {"garages", {"/garages: the garages within 150 units: handle, type, state, distance."}},
            {"startstory", {"/startstory (leader): starts the story from the intro. Spawn first."}},
            {"setup", {"/setup (leader): sets the world up as /startstory but skips the intro.",
                       "Then /start intro or /loadsave. Only before the story is started."}},
            {"restartstory", {"/restartstory (leader): wipes the world and restarts the story from the intro."}},
            {"start", {"/start NAME (leader): starts mission NAME (its SCRIPT_NAME, e.g. intro, generl3).",
                       "Ends the running mission first, without its cleanup. Needs the story running."}},
            {"startcutscene", {"/startcutscene NAME [stay] (leader): plays cutscene NAME from its setup.",
                               "stay: players are not moved. Needs the story running."}},
            {"savegame", {"/savegame [NAME] (leader): saves the coop game. Not during a mission."}},
            {"loadsave", {"/loadsave [NAME] (leader): loads coop save NAME from your PC (none: your newest).",
                          "/loadsave server NAME: a server save. /loadsave sp FILE.b: a single player save."}},
            {"addmoney", {"/addmoney [N] (leader): adds N to your money (default 10000; negative takes)."}},
            {"setwanted", {"/setwanted 0-6 (leader): the team's wanted level, capped at the story's maximum."}},
            {"police", {"/police on|off (leader): GTA's own crimes, cops and busted on the clients (default on)."}},
            {"tpall", {"/tpall (leader): brings every other spawned player around you."}},
            {"ambient", {"/ambient on [MULT] (leader): GTA's traffic and peds, MULT 0.5-3 (default 1.5).",
                         "/ambient off: no ambient population."}},
            {"ped", {"/ped MODEL [MODE [WEAPON]] (leader): a test ped 3 units in front of you.",
                     "MODE: kill, car, warp, enter or walk. WEAPON: a weapon id for kill."}},
            {"crowd", {"/crowd N [MODEL] (leader): N test peds around you (model 30 by default). /crowd 0 clears."}},
            {"pickup", {"/pickup MODEL TYPE [QTY [here]] (leader): a script-style pickup 2 units in front.",
                        "here: at your feet instead."}},
            {"garage", {"/garage HANDLE TYPE (leader): retypes a garage, as CHANGE_GARAGE_TYPE (test aid)."}},
            {"rampage", {"/rampage 0-34 (leader): puts you on rampage N's skull (test aid)."}},
            {"cleanup", {"/cleanup (leader): runs the end-of-mission cleanup and deletes every script car",
                         "no player sits in (old saves' stuck cars too). Not during a mission."}},
        };
        std::string n = name[0] == '/' ? name + 1 : name;
        std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        auto it = HELP.find(n);
        if (words < 2) vc->SendClientMessage(id, 0xFFFF00FF, "Usage: /help NAME (see /commands for the names).");
        else if (it == HELP.end()) vc->SendClientMessage(id, 0xFF8080FF, "No command /%s. See /commands.", n.c_str());
        else
            for (const char* line : it->second) vc->SendClientMessage(id, 0xFFFF00FF, "%s", line);
        return 1;
    }
    // Debug and story commands are the leader's (2026-09-28, design rule).
    // /v and /wep are everyone's (2026-09-29, design rule).
    static const std::set<std::string> LEADER_ONLY = {"addmoney", "ped", "pickup", "ambient", "savegame", "loadsave", "crowd",
                                                      "start", "startcutscene", "startstory", "restartstory", "setwanted", "tpall",
                                                      "garage", "police", "rampage", "cleanup", "setup", "fail", "pass", "bust",
                                                      "warp", "time", "weather", "health", "armour", "clearpeds", "mission"};
    if (L >= 0 && id != L && LEADER_ONLY.count(word)) {
        vc->SendClientMessage(id, 0xFF8080FF, "Only the leader (player %d) can use /%s.", L, word);
        return 1;
    }
    if (std::strcmp(word, "commands") == 0) {   // each line under VC:MP's 99-character cut
        static const char* const LINES[] = {
            "Everyone: /commands /help NAME /goto [ID|NAME] /tp X Y [Z] /v MODEL /wep ID [AMMO] /pos",
            "Everyone: /leader /unstuck /team /objective /where /fix /anim NAME|list /sound NAME|list",
            "Everyone (debug): /pickups /collect /coopclients /scm /clienttest /learnkeys /keylog",
            "Leader: /startstory /setup /restartstory /start NAME /startcutscene NAME [stay] /leader ID",
            "Leader: /savegame [NAME] /loadsave /addmoney [N] /setwanted 0-6 /tpall /police on|off",
            "Leader: /ambient on [MULT]|off /ped MODEL [MODE [WEAPON]] /crowd N [MODEL]",
            "Leader: /pickup MODEL TYPE [QTY [here]] /garage HANDLE TYPE /rampage 0-34 /cleanup",
            "Leader: /fail /pass /mission /warp [N|PLACE] /time HH [MM] /weather 0-5 /health /armour",
            "Leader: /clearpeds /bust [ID]",
            "Everyone (debug): /garages",
        };
        for (const char* line : LINES) vc->SendClientMessage(id, 0xFFFF00FF, "%s", line);
        return 1;
    }
    if (std::strcmp(word, "rampage") == 0 && world) {   // "rampage N": to skull N (a test aid)
        world->debug_rampage(id, words >= 2 ? std::atoi(name) : -1);
        return 1;
    }
    if (std::strcmp(word, "cleanup") == 0 && world) {
        world->debug_cleanup(id);
        return 1;
    }
    if (std::strcmp(word, "garages") == 0 && world) {
        world->debug_garages(id);
        return 1;
    }
    if (std::strcmp(word, "garage") == 0 && world) {   // "garage HANDLE TYPE": a test aid
        world->debug_garage_type(id, words >= 2 ? std::atoi(name) : -1, words >= 3 ? std::atoi(extra) : -1);
        return 1;
    }
    if (std::strcmp(word, "tp") == 0) {   // "tp X Y [Z]": you to those coordinates; no Z: on the ground there
        float x, y, z;
        const int n = std::sscanf(text, "%*s %f %f %f", &x, &y, &z);
        if (n < 2 || !std::isfinite(x) || !std::isfinite(y) || (n == 3 && !std::isfinite(z))) {
            vc->SendClientMessage(id, 0xFF8080FF, "Usage: /tp X Y [Z] (no Z: on the ground)");
        } else if (n == 3) {
            vc->SetPlayerPosition(id, x, y, z);
            coop::log("[coop] player %d teleported to (%.1f, %.1f, %.1f)", id, x, y, z);
        } else if (world) {
            world->tp_ground(id, x, y);
        }
        return 1;
    }
    if (std::strcmp(word, "goto") == 0) {   // "goto [ID|NAME]": you to the leader, or to that player (a player id, or part of a name)
        const char* arg = text + 4;
        while (*arg == ' ') ++arg;
        int32_t to = !*arg ? L : -1;
        char* end = nullptr;
        const long n = std::strtol(arg, &end, 10);
        if (*arg && end && *end == 0 && vc->IsPlayerConnected(int32_t(n))) to = int32_t(n);
        for (int32_t p = 0; to < 0 && *arg && p < int32_t(vc->GetMaxPlayers()); ++p) {
            char nick[64] = {};
            if (!vc->IsPlayerConnected(p) || vc->GetPlayerName(p, nick, sizeof nick) != vcmpErrorNone) continue;
            std::string a = nick, b = arg;
            for (auto* s : {&a, &b}) std::transform(s->begin(), s->end(), s->begin(), [](unsigned char c) { return char(std::tolower(c)); });
            if (a.find(b) != std::string::npos) to = p;
        }
        float x, y, z;
        if (to < 0 || to == id || !vc->IsPlayerSpawned(to) || vc->GetPlayerPosition(to, &x, &y, &z) != vcmpErrorNone) {
            if (!*arg) vc->SendClientMessage(id, 0xFF8080FF, to == id ? "You are the leader." : "No leader is spawned.");
            else vc->SendClientMessage(id, 0xFF8080FF, "No other spawned player matches '%s'.", arg);
        } else {
            const float h = vc->GetPlayerHeading(to);   // 2 u behind them
            vc->SetPlayerWorld(id, vc->GetPlayerWorld(to));
            vc->SetPlayerPosition(id, x + 2.0f * std::sin(h), y - 2.0f * std::cos(h), z);
            coop::log("[coop] player %d teleported to player %d", id, to);
        }
        return 1;
    }
    const char* rest = text + std::strlen(word);   // the text after the command word
    while (*rest == ' ') ++rest;
    if (world) {
        if (std::strcmp(word, "fail") == 0) return world->debug_fail(id), 1;
        if (std::strcmp(word, "clearpeds") == 0) return world->debug_clearpeds(id), 1;
        if (std::strcmp(word, "bust") == 0) return world->debug_bust(id, words >= 2 ? std::atoi(name) : id), 1;
        if (std::strcmp(word, "objective") == 0) return world->debug_objective(id), 1;
        if (std::strcmp(word, "where") == 0) return world->debug_where(id), 1;
        if (std::strcmp(word, "warp") == 0) return world->debug_warp(id, rest), 1;
        if (std::strcmp(word, "team") == 0) return world->debug_team(id), 1;
        if (std::strcmp(word, "anim") == 0) return world->debug_anim(id, words >= 2 ? name : "", words >= 3 ? extra : ""), 1;
        if (std::strcmp(word, "sound") == 0) return world->debug_sound(id, words >= 2 ? name : ""), 1;
    }
    if (std::strcmp(word, "pass") == 0) return pass_mission(id), 1;
    if (std::strcmp(word, "mission") == 0) return mission_info(id), 1;
    if (std::strcmp(word, "time") == 0) {   // "time HH [MM]": the clock for everyone
        const int32_t hour = std::atoi(name), minute = words >= 3 ? std::atoi(extra) : 0;
        if (words < 2 || hour < 0 || hour > 23 || minute < 0 || minute > 59) {
            vc->SendClientMessage(id, 0xFF8080FF, "Usage: /time HH [MM] (now %02d:%02d)", vc->GetHour(), vc->GetMinute());
        } else {
            vc->SetHour(hour), vc->SetMinute(minute);
            vc->SendClientMessage(-1, 0xFFFF00FF, "Time %02d:%02d.", hour, minute);
        }
        return 1;
    }
    if (std::strcmp(word, "weather") == 0) {   // "weather N": 0 sunny .. 5 (VC's weather types)
        const int32_t w = std::atoi(name);
        if (words < 2 || w < 0 || w > 5) {
            vc->SendClientMessage(id, 0xFF8080FF, "Usage: /weather 0-5 (0 sunny, 1 cloudy, 2 rain, 3 fog, 4 extra sunny, 5 hurricane)");
        } else {
            vc->SetWeather(w);
            vc->SendClientMessage(-1, 0xFFFF00FF, "Weather %d.", w);
        }
        return 1;
    }
    if (std::strcmp(word, "health") == 0 || std::strcmp(word, "armour") == 0) {   // the team to 100 (the story's cap)
        const bool armour = word[0] == 'a';
        for (int32_t p = 0; p < int32_t(vc->GetMaxPlayers()); ++p)
            if (vc->IsPlayerSpawned(p)) armour ? vc->SetPlayerArmour(p, 100.0f) : vc->SetPlayerHealth(p, 100.0f);
        vc->SendClientMessage(-1, 0xFFFF00FF, "Team %s at 100.", armour ? "armour" : "health");
        return 1;
    }
    if (std::strcmp(word, "fix") == 0) {   // "fix": your car repaired (not during a mission)
        const int32_t v = vc->GetPlayerVehicleId(id);
        if (v <= 0 || vc->GetPlayerInVehicleStatus(id) != vcmpPlayerVehicleIn) {
            vc->SendClientMessage(id, 0xFF8080FF, "Get in a car first.");
        } else if (vm && (vm->mission_running || mission_thread())) {
            vc->SendClientMessage(id, 0xFF8080FF, "/fix: not during a mission.");
        } else {
            vc->SetVehicleHealth(v, 1000.0f);
            vc->SetVehicleDamageData(v, 0);
            for (int32_t tyre = 0; tyre < 4; ++tyre) vc->SetVehicleTyreStatus(v, tyre, 0);
            vc->SendClientMessage(id, 0xFFFF00FF, "Car repaired.");
        }
        return 1;
    }
    if (std::strcmp(word, "wep") == 0) {   // "wep ID [AMMO]": a weapon for yourself (debug)
        const int32_t weapon = std::atoi(name), ammo = words >= 3 ? std::atoi(extra) : 500;
        if (words < 2 || vc->GivePlayerWeapon(id, weapon, ammo) != vcmpErrorNone) {
            vc->SendClientMessage(id, 0xFF8080FF, "Usage: /wep ID [AMMO]");
        } else {
            coop::log("[coop] debug: player %d took weapon %d with %d rounds", id, weapon, ammo);
            vc->SendClientMessage(id, 0xFFFF00FF, "Weapon %d, %d rounds.", weapon, ammo);
        }
        return 1;
    }
    if (std::strcmp(word, "setwanted") == 0) {   // "setwanted 0-6": the team's wanted level (one for everyone)
        const int32_t level = std::atoi(name);
        if (words < 2 || level < 0 || level > 6) {
            vc->SendClientMessage(id, 0xFF8080FF, "Usage: /setwanted 0-6");
            return 1;
        }
        if (!world) return 1;
        world->set_team_wanted(level, "/setwanted");   // clamped to the story's maximum
        coop::log("[coop] debug: player %d set the wanted level to %d", id, world->team_wanted());
        vc->SendClientMessage(-1, 0xFFFF00FF, "Wanted level %d.", world->team_wanted());
        return 1;
    }
    if (std::strcmp(word, "police") == 0) {   // "police on|off": GTA's own crimes, cops and busted on the clients
        if (!world || words < 2 || (std::strcmp(name, "on") != 0 && std::strcmp(name, "off") != 0)) {
            vc->SendClientMessage(id, 0xFF8080FF, "Usage: /police on|off (now %s)", world && world->police() ? "on" : "off");
            return 1;
        }
        world->set_police(std::strcmp(name, "on") == 0);
        vc->SendClientMessage(-1, 0xFFFF00FF, "Police %s.", world->police() ? "on" : "off");
        return 1;
    }
    if (std::strcmp(word, "tpall") == 0) {   // "tpall": every other spawned player to you, a step apart
        float x, y, z;
        if (!vc->IsPlayerSpawned(id) || vc->GetPlayerPosition(id, &x, &y, &z) != vcmpErrorNone) return 1;
        const int32_t world = vc->GetPlayerWorld(id);
        int n = 0;
        for (int32_t p = 0; p < int32_t(vc->GetMaxPlayers()); ++p) {
            if (p == id || !vc->IsPlayerSpawned(p)) continue;
            ++n;
            const float a = n * 1.2f;   // around you, 2 u out
            vc->SetPlayerWorld(p, world);
            vc->SetPlayerPosition(p, x + 2.0f * std::cos(a), y + 2.0f * std::sin(a), z);
        }
        coop::log("[coop] debug: player %d brought %d player(s) to (%.1f, %.1f, %.1f)", id, n, x, y, z);
        vc->SendClientMessage(-1, 0xFFFF00FF, "Everyone was brought to player %d.", id);
        return 1;
    }
    if (words == 2 && std::strcmp(word, "v") == 0) {   // "v MODEL": a vehicle 5 units in front of the player
        float x, y, z;
        vc->GetPlayerPosition(id, &x, &y, &z);
        const float h = vc->GetPlayerHeading(id);   // radians, 0 = north (+y)
        const int32_t v = vc->CreateVehicle(std::atoi(name), vc->GetPlayerWorld(id), x - 5.0f * std::sin(h),
                                            y + 5.0f * std::cos(h), z + 1.0f, h, -1, -1);
        if (v >= 0) forget_ambient_car(v);
        if (v >= 0 && world) world->forget_car(v);
        if (v < 0) vc->SendClientMessage(id, 0xFF8080FF, "Could not create vehicle model %s.", name);
        else coop::log("[coop] debug: player %d spawned vehicle %d (model %s)", id, v, name);
        return 1;
    }
    if (std::strcmp(word, "addmoney") == 0) {   // "addmoney [N]": debug cash, default 10000, negative takes
        const int32_t amount = words >= 2 ? std::atoi(name) : 10000;
        vc->GivePlayerMoney(id, amount);
        vc->SendClientMessage(id, 0xFFFF00FF, "Money: %d.", vc->GetPlayerMoney(id));
        coop::log("[coop] debug: player %d added %d money", id, amount);
        return 1;
    }
    if (words >= 2 && std::strcmp(word, "ped") == 0 && world) {   // "ped MODEL [kill|car|warp|enter|walk [WEAPON]]": a ped on the coop clients
        int weapon = 0;
        std::sscanf(text, "%*s %*s %*s %d", &weapon);
        world->debug_ped(id, std::atoi(name), words == 3 ? extra : "", weapon);
        return 1;
    }
    if (words >= 3 && std::strcmp(word, "pickup") == 0 && world) {   // "pickup MODEL TYPE [QTY [here]]": a script-style pickup
        int qty = 0;
        char here[8] = {};
        std::sscanf(text, "%*s %*s %*s %d %7s", &qty, here);
        world->debug_pickup(id, std::atoi(name), std::atoi(extra), qty, std::strcmp(here, "here") == 0);
        return 1;
    }
    if (words >= 2 && std::strcmp(word, "ambient") == 0) {   // "ambient on [MULT]|off": GTA's own population on every coop client (RESEARCH §9.10)
        const bool on = std::strcmp(name, "on") == 0;
        // gta3.ini's number multiplier (PC default 0.6: 15 peds, 7 cars; the game clamps it to 0.5..3).
        float mult = words == 3 ? float(std::atof(extra)) : 1.5f;
        if (!std::isfinite(mult)) mult = 1.5f;   // clamp keeps NaN
        mult = std::clamp(mult, 0.5f, 3.0f);
        std::string payload(1, char(on));
        payload.append(reinterpret_cast<const char*>(&mult), 4);
        int sent = 0;
        for (int32_t p : coop_clients) send_to_client(p, coop_protocol::AMBIENT, payload), ++sent;
        ambient_payload = on ? payload : std::string();
        ambient_cars_per_area = int(12 * mult) + 3;
        ambient_peds::set_multiplier(mult);
        if (!on) clear_ambient_cars(), ambient_peds::clear();
        coop::log("[coop] debug: player %d set ambient population %s (multiplier %.2f) on %d coop client(s)", id, on ? "on" : "off", mult, sent);
        vc->SendClientMessage(id, 0xFFFF00FF, "Ambient population %s (x%.2f: %d peds, %d cars per player) on %d coop client(s).",
                              on ? "on" : "off", mult, int(25 * mult), int(12 * mult), sent);
        return 1;
    }
    if (std::strcmp(word, "savegame") == 0 || std::strcmp(word, "loadsave") == 0) {   // M6 saves: "savegame [NAME]", "loadsave server NAME" (saves.cpp)
        coop::save_command({vc, vm, world, game_ms, story_started, build_vm, clear_ambient_cars}, id, text);
        return 1;
    }
    if (words >= 2 && std::strcmp(word, "crowd") == 0 && world) {   // "crowd N [MODEL]", "crowd 0" clears
        world->debug_crowd(id, std::atoi(name), words == 3 ? std::atoi(extra) : 30);
        return 1;
    }
    if (words >= 2 && (std::strcmp(word, "start") == 0 || std::strcmp(word, "startcutscene") == 0)) {
        if (!vm || !story_started) {
            vc->SendClientMessage(id, 0xFF8080FF, "Use /startstory first.");
        } else if (word[5] == 0) {
            start_mission(id, name);
        } else {
            start_cutscene(id, name, words == 3 && std::strcmp(extra, "stay") == 0);
        }
        return 1;
    }
    if (std::strcmp(text, "pos") == 0) {   // headings in degrees, as the script's (0 = north, counter-clockwise)
        constexpr float DEG = 57.29578f;
        float x, y, z;
        vc->GetPlayerPosition(id, &x, &y, &z);
        vc->SendClientMessage(id, 0xFFFF00FF, "(%.2f, %.2f, %.2f) angle %.1f, world %d", x, y, z,
                              std::fmod(vc->GetPlayerHeading(id) * DEG + 360.0f, 360.0f), vc->GetPlayerWorld(id));
        if (const int32_t v = vc->GetPlayerVehicleId(id); v > 0 && vc->GetPlayerInVehicleStatus(id) == vcmpPlayerVehicleIn) {
            float vx, vy, vz, rx = 0, ry = 0, rz = 0;
            int32_t c1 = -1, c2 = -1;
            vc->GetVehiclePosition(v, &vx, &vy, &vz);
            vc->GetVehicleRotationEuler(v, &rx, &ry, &rz);
            vc->GetVehicleColour(v, &c1, &c2);
            vc->SendClientMessage(id, 0xFFFF00FF, "car %d: model %d, (%.2f, %.2f, %.2f) angle %.1f, health %.0f, colours %d %d, seat %d",
                                  v, vc->GetVehicleModel(v), vx, vy, vz, std::fmod(rz * DEG + 360.0f, 360.0f), vc->GetVehicleHealth(v), c1,
                                  c2, vc->GetPlayerInVehicleSlot(id));
        }
    } else if (std::strcmp(text, "startstory") == 0 || std::strcmp(text, "setup") == 0) {
        // /setup: MAIN sets the world up as /startstory, without the intro
        // (then /start intro or /loadsave).
        const bool setup = text[1] == 'e';
        if (!vm) {
            vc->SendClientMessage(id, 0xFF8080FF, "main.scm is not loaded");
        } else if (story_started) {
            vc->SendClientMessage(id, 0xFFFF00FF, "The story is already running.");
        } else if (!vc->IsPlayerSpawned(id)) {
            vc->SendClientMessage(id, 0xFFFF00FF, "Spawn first, then /%s.", text);
        } else {
            story_started = true;
            if (setup) vm->skip_launch = 1;
            coop::log("[coop] player %d %s", id, setup ? "set the world up (/setup, no intro)" : "started the story");
            vc->SendClientMessage(-1, 0xFFFF00FF, setup ? "World set up, no intro: /start intro or /loadsave." : "The story has started.");
        }
    } else if (std::strcmp(text, "restartstory") == 0) {
        restart_story(id);
    } else if (std::strcmp(text, "coopclients") == 0) {
        std::string list;
        for (int32_t p : coop_clients) list += " " + std::to_string(p);
        vc->SendClientMessage(id, 0xFFFF00FF, "players with the coop client:%s", list.empty() ? " none" : list.c_str());
    } else if (std::strcmp(text, "clienttest") == 0 && world) {
        world->client_test(id);
    } else if (std::strcmp(text, "learnkeys") == 0 && world) {
        world->learn_keys(id);
    } else if (std::strcmp(text, "pickups") == 0 && world) {
        world->debug_pickups(id);
    } else if (std::strcmp(text, "collect") == 0 && world) {
        world->debug_collect(id);
    } else if (std::strcmp(text, "unstuck") == 0 && world) {
        world->unstuck(id);
    } else if (std::strcmp(text, "keylog") == 0 && world) {
        bool on = !world->keylog.erase(id);
        if (on) world->keylog.insert(id);
        vc->SendClientMessage(id, 0xFFFF00FF, "key log %s", on ? "on: press one key at a time" : "off");
    } else if (std::strcmp(text, "scm") == 0) {
        if (!vm) {
            vc->SendClientMessage(id, 0xFF8080FF, "main.scm is not running");
            return 1;
        }
        std::string mission = "none";
        uint32_t ip = 0;
        for (auto& t : vm->threads)
            if (t->mission_flag) mission = t->name, ip = t->ip;
        vc->SendClientMessage(id, 0xFFFF00FF, "scm: %zu threads, mission '%s' at 0x%X, leader %d, %llu commands",
                              vm->threads.size(), mission.c_str(), ip, world->leader(), (unsigned long long)vm->instructions);
    }
    return 1;
}

}  // namespace

extern "C" __declspec(dllexport) unsigned int VcmpPluginInit(PluginFuncs* funcs, PluginCallbacks* calls,
                                                           PluginInfo* info) {
    vc = funcs;
    info->pluginVersion = 1;
    info->apiMajorVersion = PLUGIN_API_MAJOR;
    info->apiMinorVersion = PLUGIN_API_MINOR;
    std::strncpy(info->name, "VCCoop", sizeof info->name - 1);

    calls->OnServerInitialise = on_init;
    calls->OnServerFrame = on_frame;
    calls->OnPlayerConnect = on_connect;
    calls->OnPlayerDisconnect = on_disconnect;
    calls->OnPlayerRequestClass = on_request_class;
    calls->OnPlayerRequestSpawn = on_request_spawn;
    calls->OnPlayerSpawn = on_spawn;
    calls->OnPlayerDeath = on_death;
    calls->OnPlayerCommand = on_command;
    calls->OnPickupPicked = on_pickup_picked;
    calls->OnVehicleExplode = on_vehicle_explode;
    calls->OnVehicleRespawn = on_vehicle_respawn;
    calls->OnObjectShot = [](int32_t o, int32_t, int32_t) { if (world) world->on_object_shot(o); };   // HAS_OBJECT_BEEN_DAMAGED
    calls->OnPlayerGameKeysChange = on_keys_change;
    calls->OnPlayerKeyBindDown = on_bind_down;
    calls->OnPlayerKeyBindUp = on_bind_up;
    calls->OnClientScriptData = on_client_script_data;
    calls->OnPlayerRequestEnterVehicle = on_request_enter_vehicle;
    calls->OnPlayerEnterVehicle = on_enter_vehicle;
    calls->OnPlayerExitVehicle = on_exit_vehicle;
    return 1;
}
