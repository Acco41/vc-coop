// What the coop client core needs from a game: the real client implements it
// for gta-vc.exe 1.0 under VC:MP (client/src/vccoop.cpp, ClientGame), the
// headless test bot for reVC. Handles are the game's script handles. Keep this
// free of game types: the core is shared, a backend is not.
#pragma once
#include <cstdint>
#include <string>

namespace coop_core {

struct Game {
    // Runs one main.scm command (u16 opcode, then its arguments as the game's
    // script engine reads them; zero padding after, 64 bytes in all). Fills locals 0..15 (the
    // outputs) and *cond. False if the game faulted in it.
    virtual bool run(const uint8_t* code, int32_t* locals, bool* cond) = 0;
    // WARP_CHAR_INTO_CAR (driver), past VC:MP's player-only hook on the real client.
    virtual bool warp_into_car(int32_t ped, int32_t car) = 0;
    virtual uint16_t server_id_of_vehicle(int32_t car) = 0;                 // VC:MP vehicle id, 0 = none
    virtual int32_t vehicle_by_server_handle(int32_t server_handle) = 0;   // 0x10000 + id -> our car, -1 = none
    virtual int32_t standin_server_handle(int32_t car) = 0;                // the server vehicle a stand-in stands for, -1
    // EXEC's ARG_VEHICLE: our car for a server vehicle (handle, model and position as the server
    // knows them). For a command that seats an AI ped (CREATE_CHAR_INSIDE_CAR and friends) the
    // backend may make a stand-in there. -1: not here (the EXEC gets no reply). *on_standin: the
    // car is a stand-in we already drove for it.
    virtual int32_t resolve_vehicle(uint16_t opcode, int32_t server_handle, int32_t model, const float* xyz, bool* on_standin) = 0;
    virtual int32_t player_char() = 0;                                     // our player's ped, -1
    virtual int32_t player_ped(uint16_t id) = 0;                           // a remote player's ped here, -1
    virtual int remote_player_peds(int32_t* peds, uint16_t* ids, int max) = 0;
    // Ambient peds (ambient_sync.hpp): peds this game's own population made, with their model
    // (not script peds, puppets or players); a ped we made marked as such for the backend's
    // hooks; whether a ped drives one of our synced traffic cars.
    virtual int generated_peds(int32_t* handles, int16_t* models, int max) = 0;
    virtual void mark_script_ped(int32_t ped) = 0;
    virtual bool traffic_driver(int32_t ped) = 0;
    // Garages (garage_sync.hpp): CGarages::NumGarages; whether the last respray charged its $100
    // (the "GA_2" message). -1: unknown.
    virtual int num_garages() = 0;
    virtual int respray_charged() = 0;
    virtual void send(uint8_t type, const std::string& payload) = 0;      // a coop message to the server
    virtual void log(const char* text) = 0;
    virtual uint32_t now_ms() = 0;
    virtual void exec(const uint8_t* payload, uint32_t size) = 0;         // the host's EXEC handler (replays)
    virtual ~Game() = default;
};

extern Game* game;   // set by the host before any core call

}  // namespace coop_core
