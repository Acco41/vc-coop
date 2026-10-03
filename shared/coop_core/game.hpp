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
    virtual int32_t player_char() = 0;                                     // our player's ped, -1
    virtual int32_t player_ped(uint16_t id) = 0;                           // a remote player's ped here, -1
    virtual int remote_player_peds(int32_t* peds, uint16_t* ids, int max) = 0;
    virtual void send(uint8_t type, const std::string& payload) = 0;      // a coop message to the server
    virtual void log(const char* text) = 0;
    virtual uint32_t now_ms() = 0;
    virtual void exec(const uint8_t* payload, uint32_t size) = 0;         // the host's EXEC handler (replays)
    virtual ~Game() = default;
};

extern Game* game;   // set by the host before any core call

}  // namespace coop_core
