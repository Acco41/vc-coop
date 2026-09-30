// M6 saves (docs/SAVES_RESEARCH.md §2.2, §6 S3-S6): the coop save file
// (*.vccs), its copy on the coop clients (SAVE_CHUNK .. LOAD_CHUNK), the
// single-player .b importer, and the /savegame and /loadsave commands. The
// world's own blocks (WRLD, JRNL) are World::save_state / load_state; the
// script block is Vm::save_scripts / load_scripts.
//
// File: "VCCOOPSV", u32 version, then blocks (char tag[4], u32 size, data):
// META, SIMP, "SCR\0", PLYR, WRLD, JRNL; then a u32 checksum, the byte sum of
// everything before it (as VC's .b files do).
#pragma once
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>

#include "../sdk/VCMP.h"
#include "vm.hpp"
#include "world.hpp"

namespace coop {

// Little-endian writers for save blocks and protocol payloads (Reader reads them back).
void put(std::string& s, const auto& v) { s.append(reinterpret_cast<const char*>(&v), sizeof v); }
inline void put_str(std::string& s, const std::string& v) {   // u8 length + bytes, at most 255
    s += char(v.size() < 255 ? v.size() : 255);
    s.append(v, 0, v.size() < 255 ? v.size() : 255);
}

// Bounds-checked little-endian reader for save blocks (untrusted input): a
// read past the end sets ok = false and returns zeros.
struct Reader {
    const uint8_t* p;
    size_t n, at = 0;
    bool ok = true;
    Reader(const std::string& s) : p(reinterpret_cast<const uint8_t*>(s.data())), n(s.size()) {}
    template <class T> T get() {
        T v{};
        if (!ok || n - at < sizeof v) { ok = false; return v; }
        std::memcpy(&v, p + at, sizeof v);
        at += sizeof v;
        return v;
    }
    std::string str() {   // u8 length + bytes
        const size_t k = get<uint8_t>();
        if (!ok || n - at < k) { ok = false; return {}; }
        std::string s(reinterpret_cast<const char*>(p + at), k);
        at += k;
        return s;
    }
};

// What the save commands need from main.cpp.
struct SaveHost {
    PluginFuncs* vc;
    std::unique_ptr<scm::Vm>& vm;
    std::unique_ptr<World>& world;
    double& game_ms;
    bool& story_started;
    void (*build_vm)();
    void (*clear_ambient_cars)();
};

// After vm->tick: if the script asked for a save (ACTIVATE_SAVE_MENU), write it;
// also times out client transfers.
void save_after_tick(PluginFuncs* vc, scm::Vm& vm, World& world, uint32_t game_ms);
// "savegame [NAME]", "loadsave [NAME]" (from the leader's coop client),
// "loadsave server NAME" and "loadsave sp FILE" (the server's saves folder).
void save_command(const SaveHost& host, int32_t player, const char* text);
// SAVE_DONE and LOAD_CHUNK from a coop client (`type`, then the payload).
void save_client_data(const SaveHost& host, int32_t player, uint8_t type, const uint8_t* p, size_t n);

}  // namespace coop
