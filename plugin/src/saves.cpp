#include "saves.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>

#include "../../shared/coop_protocol.hpp"

namespace coop {

namespace {

constexpr char MAGIC[8] = {'V', 'C', 'C', 'O', 'O', 'P', 'S', 'V'};
constexpr uint32_t FORMAT_VERSION = 1;
constexpr int WEAPON_SLOTS = 9;   // VC:MP's GetPlayerWeaponAtSlot 0..8
const char* SAVE_DIR = "saves";   // next to server64.exe

void put(std::string& s, const auto& v) { s.append(reinterpret_cast<const char*>(&v), sizeof v); }
void put_str(std::string& s, const std::string& v) {
    s += char(std::min<size_t>(v.size(), 255));
    s.append(v, 0, std::min<size_t>(v.size(), 255));
}

uint32_t byte_sum(const std::string& s, size_t n) {
    uint32_t sum = 0;
    for (size_t i = 0; i < n; ++i) sum += uint8_t(s[i]);
    return sum;
}

// FNV-1a of main.scm from the end of the variable space on: MAIN's code and
// the missions, which never change (the variable space does, in place).
uint32_t scm_hash(const scm::Script& s) {
    uint32_t h = 2166136261u;
    for (size_t i = s.globals_offset + s.globals_size; i < s.data.size(); ++i) h = (h ^ s.data[i]) * 16777619u;
    return h;
}

bool valid_name(const std::string& n) {
    if (n.empty() || n.size() > 40) return false;
    for (char c : n)
        if (!std::isalnum(uint8_t(c)) && c != '-' && c != '_') return false;
    return true;
}

// The whole file, or "" with `err` set. Between two VM ticks.
std::string build(PluginFuncs* vc, scm::Vm& vm, World& world, uint32_t game_ms, int32_t saver, const std::string& name,
                  std::string& err) {
    // The script saves only outside missions (SAVES_RESEARCH §1.4); refuse anyway.
    bool mission = vm.mission_running;
    for (auto& t : vm.threads) mission |= t->mission_flag;
    if (mission) {
        err = "a mission is running";
        return {};
    }
    float x = 0, y = 0, z = 0;
    if (saver < 0 || vc->GetPlayerPosition(saver, &x, &y, &z) != vcmpErrorNone) {
        err = "no player to save";
        return {};
    }
    char saver_name[64] = {};
    vc->GetPlayerName(saver, saver_name, sizeof saver_name);

    std::string meta, simp, plyr, wrld, jrnl;
    put(meta, FORMAT_VERSION), put(meta, uint32_t(vm.script.data.size())), put(meta, scm_hash(vm.script));
    put(meta, uint64_t(std::time(nullptr)));
    put_str(meta, name), put_str(meta, world.last_mission()), put(meta, uint32_t(world.missions_passed()));
    put_str(meta, saver_name);

    put(simp, game_ms), put(simp, vc->GetHour()), put(simp, vc->GetMinute()), put(simp, vc->GetWeather());
    put(simp, x), put(simp, y), put(simp, z), put(simp, vc->GetPlayerHeading(saver));

    put(plyr, vc->GetPlayerMoney(saver)), put(plyr, vc->GetPlayerHealth(saver)), put(plyr, vc->GetPlayerArmour(saver));
    for (int s = 0; s < WEAPON_SLOTS; ++s) put(plyr, vc->GetPlayerWeaponAtSlot(saver, s)), put(plyr, vc->GetPlayerAmmoAtSlot(saver, s));

    world.save_state(wrld, jrnl);

    std::string f(MAGIC, 8);
    put(f, FORMAT_VERSION);
    auto block = [&](const char* tag, const std::string& data) {
        f.append(tag, 4);
        put(f, uint32_t(data.size()));
        f += data;
    };
    block("META", meta), block("SIMP", simp), block("SCR", vm.save_scripts()), block("PLYR", plyr);
    block("WRLD", wrld), block("JRNL", jrnl);
    put(f, byte_sum(f, f.size()));
    return f;
}

bool write_file(const std::string& name, const std::string& bytes, std::string& err) {
    std::error_code ec;
    std::filesystem::create_directories(SAVE_DIR, ec);
    const std::string path = std::string(SAVE_DIR) + "/" + name + ".vccs", tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary);
        out.write(bytes.data(), std::streamsize(bytes.size()));
        out.close();   // the last block is flushed here
        if (!out) return err = "cannot write " + tmp, false;
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) return err = "cannot rename to " + path + ": " + ec.message(), false;
    return true;
}

// ---- S4: the file to and from the coop clients (SAVE_CHUNK .. LOAD_CHUNK) ----

using Clock = std::chrono::steady_clock;
constexpr size_t CHUNK = 4000;                 // the uplink clamps a message to 4095 bytes
constexpr uint32_t MAX_FILE = 1u << 20;        // a coop save is ~70 KB
uint32_t next_transfer = 1;
struct Sent {   // a save sent to a client, waiting for SAVE_DONE
    int32_t player;
    std::string name;
    Clock::time_point deadline;
};
std::map<uint32_t, Sent> sent;
struct Loading {   // a /loadsave from the leader's client
    bool active = false;
    uint32_t request = 0;
    int32_t player = -1;
    std::string name, data;
    size_t got = 0;
    Clock::time_point deadline;
    std::map<uint32_t, size_t> chunks;   // offset -> length: a repeated chunk is not counted twice
} loading;

void send_client(PluginFuncs* vc, int32_t player, coop_protocol::Type type, const std::string& payload) {
    std::string msg(coop_protocol::MAGIC, 4);
    msg += char(type);
    msg += payload;
    vc->SendClientScriptData(player, msg.data(), msg.size());
}

bool is_coop(World& world, int32_t player) { return player >= 0 && world.coop_clients && world.coop_clients->count(player); }

// The saver's coop client, else the leader's, gets a copy (SAVES_RESEARCH §5).
void send_save(PluginFuncs* vc, World& world, int32_t saver, const std::string& name, const std::string& bytes) {
    const int32_t to = is_coop(world, saver) ? saver : is_coop(world, world.leader()) ? world.leader() : -1;
    if (to < 0) return;
    const uint32_t id = next_transfer++;
    for (size_t off = 0; off < bytes.size(); off += CHUNK) {
        std::string m;
        put(m, id), put(m, uint32_t(bytes.size())), put(m, uint32_t(off));
        put_str(m, name);
        m.append(bytes, off, CHUNK);
        send_client(vc, to, coop_protocol::SAVE_CHUNK, m);
    }
    sent[id] = {to, name, Clock::now() + std::chrono::seconds(10)};
    log("[coop] save %s: %zu bytes sent to player %d's coop client (transfer %u)", name.c_str(), bytes.size(), to, id);
}

// Writes the save, tells the saver and logs it.
void save(PluginFuncs* vc, scm::Vm& vm, World& world, uint32_t game_ms, int32_t saver, std::string name) {
    if (name.empty()) {   // YYYYMMDD-HHMMSS_<last passed mission key>, as SAVES_RESEARCH §4
        char stamp[32];
        const std::time_t now = std::time(nullptr);
        std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", std::localtime(&now));
        name = std::string(stamp) + "_" + (world.last_mission().empty() ? "START" : world.last_mission());
        if (!valid_name(name)) name = stamp;
    }
    std::string err;
    const std::string bytes = build(vc, vm, world, game_ms, saver, name, err);
    if (bytes.empty() || !write_file(name, bytes, err)) {
        log("[coop] save '%s' refused: %s", name.c_str(), err.c_str());
        if (saver >= 0) vc->SendClientMessage(saver, 0xFF8080FF, "Not saved: %s.", err.c_str());
        return;
    }
    log("[coop] saved %s/%s.vccs: %zu bytes, %zu threads, vm time %u, for player %d", SAVE_DIR, name.c_str(), bytes.size(),
        vm.threads.size(), game_ms, saver);
    vc->SendClientMessage(saver, 0x80FF80FF, "Game saved on the server: %s", name.c_str());
    send_save(vc, world, saver, name, bytes);
}

// A parsed file: the blocks by tag.
bool parse(const std::string& f, const scm::Vm& vm, std::map<std::string, std::string>& blocks, std::string& err) {
    if (f.size() < 16 || std::memcmp(f.data(), MAGIC, 8) != 0) return err = "not a coop save", false;
    uint32_t stored;
    std::memcpy(&stored, f.data() + f.size() - 4, 4);
    if (stored != byte_sum(f, f.size() - 4)) return err = "checksum mismatch", false;
    Reader r(f);
    r.n -= 4, r.at = 8;
    if (r.get<uint32_t>() != FORMAT_VERSION) return err = "unknown format version", false;
    while (r.ok && r.at < r.n) {
        const std::string tag(reinterpret_cast<const char*>(r.p + r.at), std::min<size_t>(4, r.n - r.at));
        r.at += tag.size();
        const uint32_t size = r.get<uint32_t>();
        if (!r.ok || r.n - r.at < size) return err = "truncated block", false;
        if (!blocks.emplace(tag, std::string(reinterpret_cast<const char*>(r.p + r.at), size)).second)
            return err = "block " + tag + " twice", false;
        r.at += size;
    }
    for (const char* tag : {"META", "SIMP", "SCR", "PLYR", "WRLD", "JRNL"})   // "SCR" = SCR\0 with its NUL
        if (!blocks.count(std::string(tag, 4))) return err = std::string("missing block ") + tag, false;
    Reader m(blocks["META"]);
    const uint32_t version = m.get<uint32_t>(), size = m.get<uint32_t>(), hash = m.get<uint32_t>();
    m.get<uint64_t>(), m.str(), m.str(), m.get<uint32_t>(), m.str();   // time, name, last mission, passed, saver
    if (!m.ok || m.at != m.n || version != FORMAT_VERSION) return err = "bad META", false;
    if (size != vm.script.data.size() || hash != scm_hash(vm.script)) return err = "the save is for a different main.scm", false;
    return true;
}

// A file in the server's saves folder, or nullopt.
std::optional<std::string> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// A whole .vccs (S5; `from` names it in the log): validate everything first,
// then replace the game.
void load(const SaveHost& h, int32_t player, const std::string& from, const std::string& f) {
    const std::string& name = from;
    auto refuse = [&](const std::string& why) {
        log("[coop] load '%s' refused: %s", name.c_str(), why.c_str());
        h.vc->SendClientMessage(player, 0xFF8080FF, "Not loaded: %s.", why.c_str());
    };
    std::map<std::string, std::string> b;
    std::string err;
    if (!parse(f, *h.vm, b, err)) return refuse(err);
    const std::string& scr = b[std::string("SCR\0", 4)];

    Reader s(b["SIMP"]);
    const uint32_t ms = s.get<uint32_t>();
    const int32_t hour = s.get<int32_t>(), minute = s.get<int32_t>(), weather = s.get<int32_t>();
    const float x = s.get<float>(), y = s.get<float>(), z = s.get<float>(), heading = s.get<float>();
    if (!s.ok || s.at != s.n || hour < 0 || hour > 23 || minute < 0 || minute > 59 || weather < 0 || weather > 100 ||
        !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) || !std::isfinite(heading) || std::fabs(x) > 5000 ||
        std::fabs(y) > 5000 || std::fabs(z) > 5000)
        return refuse("bad SIMP");
    Reader p(b["PLYR"]);
    const int32_t money = p.get<int32_t>();
    const float health = p.get<float>(), armour = p.get<float>();
    int32_t weapons[WEAPON_SLOTS][2];
    for (auto& w : weapons) w[0] = p.get<int32_t>(), w[1] = p.get<int32_t>();
    bool weapons_ok = true;
    for (auto& w : weapons) weapons_ok &= w[0] >= 0 && w[0] < 70 && w[1] >= 0 && w[1] <= 100000;
    if (!p.ok || p.at != p.n || !weapons_ok || !std::isfinite(health) || !std::isfinite(armour)) return refuse("bad PLYR");

    {   // the script block, into a scratch VM
        scm::Vm check(h.vm->script);
        if (!check.load_scripts(reinterpret_cast<const uint8_t*>(scr.data()), scr.size(), err)) return refuse("SCR: " + err);
    }
    if (!h.world->load_state(b["WRLD"], b["JRNL"], ms, err, true)) return refuse(err);

    // Everything checks out: the same teardown as /restartstory.
    h.world->mission_cleanup();
    std::string reset(coop_protocol::MAGIC, 4);
    reset += char(coop_protocol::CUTSCENE_RESET);
    for (int32_t pl = 0; pl < int32_t(h.vc->GetMaxPlayers()); ++pl)
        if (h.world->coop_clients && h.world->coop_clients->count(pl)) h.vc->SendClientScriptData(pl, reset.data(), reset.size());
    h.clear_ambient_cars();   // clear_world deletes them; the ambient list must not keep ids the load reuses
    h.world->clear_world();
    const int32_t lead = h.world->leader();   // a fresh World would pick the lowest spawned id
    h.world.reset();
    h.vm.reset();
    h.build_vm();   // also starts a MAIN thread, which load_scripts replaces
    if (!h.vm || !h.world) return refuse("main.scm did not load");
    h.world->set_leader(lead);
    if (!h.vm->load_scripts(reinterpret_cast<const uint8_t*>(scr.data()), scr.size(), err)) return refuse("SCR: " + err);
    h.vm->now = ms;   // wake times, TIMERA/B and pickup timers are on this clock
    h.game_ms = ms;
    if (!h.world->load_state(b["WRLD"], b["JRNL"], ms, err)) return refuse(err);
    h.story_started = true;
    h.vc->SetHour(hour), h.vc->SetMinute(minute), h.vc->SetWeather(weather);

    // Everyone gets the saved player state (coop rule), at the saved spot, the
    // others 1.5 m around it; a resumed save-house thread then moves them to its door.
    int others = 0;
    for (int32_t pl = 0; pl < int32_t(h.vc->GetMaxPlayers()); ++pl) {
        if (!h.vc->IsPlayerConnected(pl) || !h.vc->IsPlayerSpawned(pl)) continue;
        h.vc->SetPlayerMoney(pl, money);
        h.vc->SetPlayerHealth(pl, std::clamp(health, 1.0f, 255.0f));
        h.vc->SetPlayerArmour(pl, std::clamp(armour, 0.0f, 255.0f));
        h.vc->RemoveAllWeapons(pl);
        for (auto& w : weapons)
            if (w[0] > 0) h.vc->GivePlayerWeapon(pl, w[0], w[1]);
        const float a = 1.0472f * float(others), d = pl == player ? 0.0f : 1.5f;
        if (pl != player) ++others;
        h.vc->SetPlayerPosition(pl, x + d * std::cos(a), y + d * std::sin(a), z);
        h.vc->SetPlayerHeading(pl, heading);
    }
    h.world->replay_journal();
    Reader m(b["META"]);
    m.at = 20;   // version, size, hash, u64 time
    const std::string saved_as = m.str();
    log("[coop] player %d loaded %s (saved as '%s'): %zu threads, vm time %u, %02d:%02d, weather %d, money %d", player,
        name.c_str(), saved_as.c_str(), h.vm->threads.size(), ms, hour, minute, weather, money);
    h.vc->SendClientMessage(-1, 0xFFFF00FF, "Loaded the save '%s'.", saved_as.c_str());
}

// SAVE_DONE: u32 save id, u8 ok, text.
void on_save_done(PluginFuncs* vc, int32_t player, const uint8_t* p, size_t n) {
    uint32_t id;
    if (n < 5 || (std::memcpy(&id, p, 4), !sent.count(id)) || sent[id].player != player) return;
    const std::string text(reinterpret_cast<const char*>(p + 5), std::min<size_t>(n - 5, 70));
    log("[coop] save %s: player %d's coop client %s: %s", sent[id].name.c_str(), player, p[4] ? "stored it" : "failed",
        text.c_str());
    if (p[4]) vc->SendClientMessage(player, 0x80FF80FF, "Save copied to your PC: %s", text.c_str());
    else vc->SendClientMessage(player, 0xFF8080FF, "Your PC could not store the save: %s", text.c_str());
    sent.erase(id);
}

// LOAD_CHUNK: u32 request, u32 total, u32 offset, bytes (untrusted: bounds first).
void on_load_chunk(const SaveHost& h, int32_t player, const uint8_t* p, size_t n) {
    uint32_t req, total, off;
    if (n < 12 || !loading.active || player != loading.player) return;
    std::memcpy(&req, p, 4), std::memcpy(&total, p + 4, 4), std::memcpy(&off, p + 8, 4);
    if (req != loading.request) return;
    const size_t len = n - 12;
    auto fail = [&](const std::string& why) {
        loading.active = false;
        log("[coop] load from player %d's client refused: %s", player, why.c_str());
        h.vc->SendClientMessage(player, 0xFF8080FF, "Not loaded: %s.", why.c_str());
    };
    if (total == 0) return fail(std::string(reinterpret_cast<const char*>(p + 12), std::min<size_t>(len, 70)));
    if (total > MAX_FILE || (!loading.data.empty() && total != loading.data.size()) || off > total || len > total - off)
        return fail("a bad chunk from the client");
    if (loading.chunks.count(off)) return;   // a repeat
    // Chunks may arrive in any order; each offset once. ponytail: overlapping
    // chunks at different offsets are not detected (the client sends 4000-byte steps).
    loading.chunks[off] = len;
    loading.data.resize(total);
    std::memcpy(loading.data.data() + off, p + 12, len);
    loading.got += len;
    if (loading.got < total) return;
    loading.active = false;
    load(h, player, "client:" + (loading.name.empty() ? std::string("newest") : loading.name), loading.data);
}

// ---- S6: single-player .b import (SAVES_RESEARCH §1, §6 S6) ----------------
//
// The SP file becomes the bytes of a .vccs, which then takes the normal load
// path (so it is validated the same way). The script globals hold VC handles;
// they are rewritten by kind to the handles the WRLD block gives the imported
// entities.

// Our handle scheme (world.cpp).
constexpr int32_t OBJECT_BASE = 0x20000, PICKUP_BASE = 0x30000, RECORD_BASE = 0x100000, PLAYER_CHAR = 0x7FFFFFF0;

struct HandleKinds {
    uint16_t id;
    uint32_t object, pickup, blip, cargen;
};
constexpr HandleKinds HANDLE_KINDS[] = {
#include "handle_kinds.inc"
};
enum Kind : uint8_t { K_OBJECT = 1, K_PICKUP = 2, K_BLIP = 4, K_CARGEN = 8, K_CHAR = 16 };

// Variable key: a global's byte offset, or a local as (region + 1) << 20 | index
// (region 0 = MAIN, else 1 + the mission number).
std::map<uint32_t, uint8_t> scan_kinds(const scm::Script& s, std::string& note) {
    std::map<uint16_t, const HandleKinds*> table;
    for (const HandleKinds& k : HANDLE_KINDS) table[k.id] = &k;
    std::map<uint32_t, uint8_t> kinds;
    std::vector<std::pair<uint32_t, uint32_t>> copies;
    std::vector<std::pair<uint32_t, uint32_t>> regions{{s.code_start, s.main_size}};
    for (uint32_t m : s.missions) regions.push_back({m, s.region_end(m)});
    int broken = 0;
    for (size_t r = 0; r < regions.size(); ++r) {
        auto key = [&](const scm::Arg& a) -> uint32_t {
            return a.type == scm::GLOBAL_VAR ? uint32_t(a.i) : a.type == scm::LOCAL_VAR ? uint32_t(r + 1) << 20 | uint32_t(a.i) : 0;
        };
        try {
            for (uint32_t at = regions[r].first; at < regions[r].second;) {
                const scm::Instruction ins = s.decode(at);
                at += ins.size;
                if (ins.opcode == 0x0084 || ins.opcode == 0x0085 || ins.opcode == 0x008A || ins.opcode == 0x008B) {
                    if (ins.args.size() == 2 && key(ins.args[0]) && key(ins.args[1])) copies.push_back({key(ins.args[0]), key(ins.args[1])});
                    continue;
                }
                auto it = table.find(ins.opcode);
                const uint32_t chars = ins.info ? ins.info->char_mask : 0;
                if (it == table.end() && !chars) continue;
                for (size_t i = 0; i < ins.args.size() && i < 32; ++i) {
                    uint8_t k = chars >> i & 1 ? K_CHAR : 0;
                    if (it != table.end())
                        k |= (it->second->object >> i & 1 ? K_OBJECT : 0) | (it->second->pickup >> i & 1 ? K_PICKUP : 0) |
                             (it->second->blip >> i & 1 ? K_BLIP : 0) | (it->second->cargen >> i & 1 ? K_CARGEN : 0);
                    if (k && key(ins.args[i])) kinds[key(ins.args[i])] |= k;
                }
            }
        } catch (const std::exception&) {
            ++broken;   // data after the last instruction of a region; the rest of it is unscanned
        }
    }
    for (bool changed = true; changed;) {   // copies carry the kind both ways
        changed = false;
        for (auto [a, b] : copies) {
            const uint8_t u = kinds[a] | kinds[b];
            if (u != kinds[a] || u != kinds[b]) kinds[a] = kinds[b] = u, changed = true;
        }
    }
    note = std::to_string(kinds.size()) + " typed variables, " + std::to_string(copies.size()) + " copies, " +
           std::to_string(broken) + " regions not fully decoded";
    return kinds;
}

std::string import_sp(const scm::Vm& vm, const std::string& f, const std::string& file, std::string& err) {
    auto u8 = [&](const std::string& b, size_t o) { return o < b.size() ? uint8_t(b[o]) : uint8_t(0); };
    auto get = [](const std::string& b, size_t o, auto v) {   // zero past the end (sizes are checked below)
        if (o <= b.size() && b.size() - o >= sizeof v) std::memcpy(&v, b.data() + o, sizeof v);
        return v;
    };
    // The 23 blocks: u32 size + data, padded to 4; then padding and a byte-sum checksum.
    if (f.size() < 8 || f.size() > MAX_FILE) return err = "not a single-player save", std::string();
    if (get(f, f.size() - 4, uint32_t(0)) != byte_sum(f, f.size() - 4)) return err = "SP checksum mismatch", std::string();
    std::vector<std::string> blk;
    for (size_t at = 0; blk.size() < 23;) {
        const uint32_t n = get(f, at, uint32_t(0));
        if (at + 4 > f.size() - 4 ||   // `at` first: past the end the subtraction wraps
            f.size() - 4 - at - 4 < n) return err = "SP block list truncated", std::string();
        blk.push_back(f.substr(at + 4, n));
        at += 4 + ((size_t(n) + 3) & ~size_t(3));
    }
    const size_t PLAYER = 18;   // block 1: inner size, ped count, u32 type, i16 model, i32 ref
    if (blk[1].size() < PLAYER + 1032 + 240 || get(blk[1], 4, 0) < 1 || blk[5].size() < 8 || blk[8].size() < 17560 ||
        blk[10].size() < 272 || blk[11].size() < 12 + 75 * 48 || blk[18].size() < 27)
        return err = "SP blocks too short (not a PC Vice City save?)", std::string();

    // Block 0: the simple vars (offsets measured on real saves, §1.2) and the script block.
    const std::string& b0 = blk[0];
    const size_t k = b0.find(std::string("SCR\0", 4));
    if (k == std::string::npos || k < 112) return err = "no SCR block", std::string();
    std::string scr = b0.substr(k, get(b0, k - 4, uint32_t(0)));
    const uint32_t ms = get(b0, 108, uint32_t(0));
    const int32_t hour = u8(b0, 96), minute = u8(b0, 100), weather = std::max<int16_t>(0, get(b0, 140, int16_t(0)));

    // VC handle -> ours, per kind.
    std::map<int32_t, int32_t> objects, pickups, blips, cargens;
    int32_t next_record = 1;
    const int32_t player_ref = get(blk[1], 14, int32_t(0));

    std::string wrld_objects, wrld_pickups, wrld_blips, wrld_cargens;
    uint32_t n_objects = 0, n_pickups = 0, n_blips = 0, n_cargens = 0, skipped_blips = 0;
    // Block 5: MISSION_OBJECTs, 88 bytes each (model i16, ref i32, CCompressedMatrix...).
    const uint32_t objs = get(blk[5], 4, uint32_t(0));
    if (objs > 1000 || blk[5].size() < 8 + size_t(objs) * 88) return err = "SP object pool bad", std::string();
    for (uint32_t i = 0; i < objs; ++i) {
        const size_t o = 8 + size_t(i) * 88;
        const int32_t model = get(blk[5], o, int16_t(0)), ref = get(blk[5], o + 2, int32_t(0));
        const float x = get(blk[5], o + 6, 0.0f), y = get(blk[5], o + 10, 0.0f), z = get(blk[5], o + 14, 0.0f);
        if (model <= 0) continue;
        // right and forward * 127; the game's CMatrix::SetRotate's angles back out of them
        const float rx = int8_t(u8(blk[5], o + 18)) / 127.0f, ry = int8_t(u8(blk[5], o + 19)) / 127.0f,
                    rz = int8_t(u8(blk[5], o + 20)) / 127.0f, fx = int8_t(u8(blk[5], o + 21)) / 127.0f,
                    fy = int8_t(u8(blk[5], o + 22)) / 127.0f, fz = int8_t(u8(blk[5], o + 23)) / 127.0f;
        const float ax = std::asin(std::clamp(fz, -1.0f, 1.0f)), az = std::atan2(-fx, fy), ay = std::atan2(-rz, rx * fy - ry * fx);
        const int32_t h = OBJECT_BASE + int32_t(n_objects);
        objects[ref] = h;
        put(wrld_objects, h), put(wrld_objects, model), put(wrld_objects, x), put(wrld_objects, y), put(wrld_objects, z);
        put(wrld_objects, ax), put(wrld_objects, ay), put(wrld_objects, az);
        ++n_objects;
    }
    // Block 8: 336 CPickups of 52 bytes; then u16 index, u16 pad, i32 collected[20].
    for (int32_t i = 0; i < 336; ++i) {
        const size_t o = 4 + size_t(i) * 52;
        int32_t type = u8(blk[8], o + 46);
        const int32_t model = get(blk[8], o + 34, int16_t(0));
        if (type == 0 || type > 18 || model <= 0) continue;
        bool hidden = u8(blk[8], o + 47) != 0;
        if (type == 7) type = 1, hidden = true;   // IN_SHOP_OUT_OF_STOCK: ours is IN_SHOP, hidden until the timer
        const int32_t h = PICKUP_BASE + (1 << 11 | i);
        pickups[get(blk[8], o + 36, uint16_t(0)) << 16 | i] = h;
        put(wrld_pickups, h), put(wrld_pickups, type), put(wrld_pickups, model), put(wrld_pickups, get(blk[8], o + 24, int32_t(0)));
        put(wrld_pickups, get(blk[8], o, 0.0f)), put(wrld_pickups, get(blk[8], o + 4, 0.0f)), put(wrld_pickups, get(blk[8], o + 8, 0.0f));
        std::string label = blk[8].substr(o + 38, 8);
        put_str(wrld_pickups, label.substr(0, label.find('\0')));
        put(wrld_pickups, get(blk[8], o + 28, uint32_t(0))), put(wrld_pickups, uint8_t(hidden));
        put(wrld_pickups, get(blk[8], o + 12, 0.0f)), put(wrld_pickups, int32_t(get(blk[8], o + 32, uint16_t(0))));
        ++n_pickups;
    }
    std::string collected;
    uint32_t n_collected = 0;
    for (int i = 0; i < 20; ++i)
        if (auto it = pickups.find(get(blk[8], 336 * 52 + 8 + 4 * i, int32_t(0))); it != pickups.end())
            put(collected, it->second), ++n_collected;
    // Block 14: car generators (CGN tag; 185 x 44 bytes).
    const size_t cg = blk[14].find(std::string("CGN\0", 4));
    if (cg == std::string::npos || blk[14].size() < cg + 28 + 185 * 44) return err = "SP car generators bad", std::string();
    const int32_t n_gen = std::clamp(get(blk[14], cg + 12, int32_t(0)), 0, 185);
    for (int32_t i = 0; i < n_gen; ++i) {
        const size_t o = cg + 28 + size_t(i) * 44;
        const int32_t mi = get(blk[14], o, int32_t(0));
        if (mi == 0) continue;
        const int32_t h = RECORD_BASE + next_record++;
        cargens[i] = h;
        float z = get(blk[14], o + 12, 0.0f);
        if (z > -100.0f) z -= 0.015f;   // CREATE_CAR_GENERATOR added it (as in SP)
        put(wrld_cargens, h), put(wrld_cargens, get(blk[14], o + 4, 0.0f)), put(wrld_cargens, get(blk[14], o + 8, 0.0f));
        put(wrld_cargens, z), put(wrld_cargens, get(blk[14], o + 16, 0.0f)), put(wrld_cargens, mi < 0 ? -1 : mi);
        put(wrld_cargens, int32_t(get(blk[14], o + 20, int16_t(0)))), put(wrld_cargens, int32_t(get(blk[14], o + 22, int16_t(0))));
        put(wrld_cargens, uint8_t(get(blk[14], o + 40, uint16_t(0)) > 0));
        ++n_cargens;
    }
    // Block 11: 75 radar blips of 48 bytes (packed sRadarTraceSave) from +12.
    for (int32_t i = 0; i < 75; ++i) {
        const size_t o = 12 + size_t(i) * 48;
        if (!u8(blk[11], o + 39)) continue;   // m_bInUse
        const uint32_t type = get(blk[11], o + 8, uint32_t(0));
        int32_t kind = 0, target = 0;
        if (type == 3 && objects.count(get(blk[11], o + 12, int32_t(0)))) kind = 3, target = objects[get(blk[11], o + 12, int32_t(0))];
        else if (type != 4 && type != 5) {   // car, char, a pickup's object: gone with the entity
            ++skipped_blips;
            continue;
        }
        const int32_t h = RECORD_BASE + next_record++;
        blips[get(blk[11], o + 36, uint16_t(0)) << 16 | i] = h;
        put(wrld_blips, h), put(wrld_blips, kind), put(wrld_blips, uint8_t(type == 5)), put(wrld_blips, uint8_t(u8(blk[11], o + 40)));
        put(wrld_blips, int32_t(get(blk[11], o + 44, uint16_t(0)))), put(wrld_blips, target);
        put(wrld_blips, get(blk[11], o + 24, 0.0f)), put(wrld_blips, get(blk[11], o + 28, 0.0f)), put(wrld_blips, get(blk[11], o + 32, 0.0f));
        put(wrld_blips, std::clamp(get(blk[11], o, int32_t(0)), 0, 6));
        put(wrld_blips, std::clamp(int32_t(get(blk[11], o + 42, int16_t(0))), 0, 10));
        put(wrld_blips, std::clamp(int32_t(get(blk[11], o + 46, uint16_t(0))), 0, 100));
        ++n_blips;
    }

    // Rewrite the handles in the globals (locals only carry kinds through copies).
    std::string note;
    const auto kinds = scan_kinds(vm.script, note);
    const uint32_t var_space = get(scr, 8, uint32_t(0));
    if (var_space != vm.script.globals_offset + vm.script.globals_size || scr.size() < 12 + size_t(var_space))
        return err = "SCR: not this main.scm's variable space", std::string();
    int rewritten = 0, unresolved[5] = {};   // by kind bit: object, pickup, blip, car generator, char
    int32_t min_next_record = next_record;
    std::array<uint16_t, 0x800> pickup_gen{};
    auto remap = [&](uint32_t key, size_t at) {
        auto it = kinds.find(key);
        if (it == kinds.end()) return;
        const int32_t v = get(scr, at, int32_t(0));
        const std::pair<uint8_t, std::map<int32_t, int32_t>*> maps[] = {
            {K_OBJECT, &objects}, {K_PICKUP, &pickups}, {K_BLIP, &blips}, {K_CARGEN, &cargens}};
        for (auto [bit, map] : maps)
            if (it->second & bit)
                if (auto m = map->find(v); m != map->end()) {
                    std::memcpy(&scr[at], &m->second, 4);
                    ++rewritten;
                    return;
                }
        if (it->second & K_CHAR && v == player_ref) {
            std::memcpy(&scr[at], &PLAYER_CHAR, 4);
            ++rewritten;
            return;
        }
        if (v == 0 || v == -1) return;
        for (int b = 0; b < 5; ++b)
            if (it->second >> b & 1) ++unresolved[b];
        // A stale VC handle must not name something we create later.
        if (it->second & K_BLIP && v >= RECORD_BASE && v - RECORD_BASE < 0x0FFFFFFF) min_next_record = std::max(min_next_record, v - RECORD_BASE + 1);
        if (it->second & K_PICKUP && v > PICKUP_BASE && v < RECORD_BASE) {
            uint16_t& g = pickup_gen[(v - PICKUP_BASE) & 0x7FF];
            g = std::max<uint16_t>(g, uint16_t(((v - PICKUP_BASE) >> 11) % 415 + 1));
        }
    };
    // Globals only. Thread locals are left as they are: MAIN's threads share
    // one code region, so a local's kind is the union over all of them, and
    // measured on both real saves not one local held a live handle (§6 S6).
    for (uint32_t off = 8; off + 4 <= var_space; off += 4) remap(off, 12 + off);

    // The .vccs blocks.
    std::string meta, simp, plyr, wrld, jrnl;
    put(meta, FORMAT_VERSION), put(meta, uint32_t(vm.script.data.size())), put(meta, scm_hash(vm.script));
    put(meta, uint64_t(std::time(nullptr)));
    put_str(meta, "sp_" + file), put_str(meta, ""), put(meta, uint32_t(0)), put_str(meta, "single player");
    const float px = get(blk[1], PLAYER + 52, 0.0f), py = get(blk[1], PLAYER + 56, 0.0f), pz = get(blk[1], PLAYER + 60, 0.0f);
    put(simp, ms), put(simp, hour), put(simp, minute), put(simp, weather), put(simp, px), put(simp, py), put(simp, pz), put(simp, 0.0f);
    put(plyr, get(blk[18], 4, int32_t(0))), put(plyr, get(blk[1], PLAYER + 852, 0.0f)), put(plyr, get(blk[1], PLAYER + 856, 0.0f));
    int given = 0;
    for (int w = 0; w < 10 && given < WEAPON_SLOTS; ++w) {   // SP has 10 slots, VC:MP 9: slot 0 (fists) is the one dropped
        const int32_t type = get(blk[1], PLAYER + 1032 + 24 * w, int32_t(0));
        if (type <= 0 || type >= 70) continue;
        put(plyr, type), put(plyr, std::clamp(get(blk[1], PLAYER + 1032 + 24 * w + 12, int32_t(0)), 0, 100000));
        ++given;
    }
    for (; given < WEAPON_SLOTS; ++given) put(plyr, int32_t(0)), put(plyr, int32_t(0));

    put(wrld, uint32_t(min_next_record)), put(wrld, uint32_t(0)), put(wrld, uint32_t(std::clamp(get(blk[18], 23, int32_t(0)), 0, 100)));
    for (uint16_t g : pickup_gen) put(wrld, g);
    put_str(wrld, ""), put(wrld, uint32_t(0));   // last mission, passed set: SP keeps them only as stats
    put(wrld, n_pickups), wrld += wrld_pickups;
    put(wrld, n_collected), wrld += collected;
    put(wrld, n_blips), wrld += wrld_blips;
    put(wrld, n_cargens), wrld += wrld_cargens;
    put(wrld, uint32_t(0));   // garages: stored-only records here, not imported
    for (size_t base : {size_t(12), size_t(12 + 128)}) {   // hospital, then police restarts
        const uint32_t n = std::min<uint16_t>(8, get(blk[10], 12 + 256 + (base == 12 ? 0 : 2), uint16_t(0)));
        put(wrld, n);
        for (uint32_t i = 0; i < n; ++i)
            for (int c = 0; c < 4; ++c) put(wrld, get(blk[10], base + 16 * i + 4 * c, 0.0f));
    }
    put(wrld, uint32_t(0));   // script cars: none outside missions (block 4 is checked below)
    put(wrld, n_objects), wrld += wrld_objects;
    put(jrnl, uint32_t(0));

    std::string out(MAGIC, 8);
    put(out, FORMAT_VERSION);
    for (auto [tag, data] : {std::pair<const char*, std::string*>{"META", &meta}, {"SIMP", &simp}, {"SCR", &scr}, {"PLYR", &plyr},
                             {"WRLD", &wrld}, {"JRNL", &jrnl}}) {
        out.append(tag, 4);
        put(out, uint32_t(data->size()));
        out += *data;
    }
    put(out, byte_sum(out, out.size()));
    log("[coop] SP import %s: CTimer %u, %02d:%02d; %u objects, %u pickups (%u collected), %u blips (%u entity blips "
        "dropped), %u car generators, %u cars in the vehicle pool (not imported); globals: %s; %d handles rewritten, "
        "not resolved: %d object, %d pickup, %d blip, %d car generator, %d char values",
        file.c_str(), ms, hour, minute, n_objects, n_pickups, n_collected, n_blips, skipped_blips, n_cargens,
        get(blk[4], 4, uint32_t(0)), note.c_str(), rewritten, unresolved[0], unresolved[1], unresolved[2], unresolved[3],
        unresolved[4]);
    return out;
}

}  // namespace

void save_after_tick(PluginFuncs* vc, scm::Vm& vm, World& world, uint32_t game_ms) {
    if (auto saver = world.take_save_request()) save(vc, vm, world, game_ms, *saver, "");
    const auto now = Clock::now();
    for (auto it = sent.begin(); it != sent.end();) {
        if (now < it->second.deadline) {
            ++it;
            continue;
        }
        log("[coop] save %s: no SAVE_DONE from player %d's coop client in 10 s", it->second.name.c_str(), it->second.player);
        vc->SendClientMessage(it->second.player, 0xFF8080FF, "Your coop client did not confirm the save: it is on the server only.");
        it = sent.erase(it);
    }
    if (loading.active && now > loading.deadline) {
        loading.active = false;
        log("[coop] load from player %d's client: no file in 30 s (%zu of %zu bytes)", loading.player, loading.got, loading.data.size());
        vc->SendClientMessage(loading.player, 0xFF8080FF, "Not loaded: your coop client sent no save in 30 s.");
    }
}

void save_client_data(const SaveHost& h, int32_t player, uint8_t type, const uint8_t* p, size_t n) {
    if (type == coop_protocol::SAVE_DONE) on_save_done(h.vc, player, p, n);
    else if (type == coop_protocol::LOAD_CHUNK && h.vm && h.world) on_load_chunk(h, player, p, n);
}

void save_command(const SaveHost& h, int32_t player, const char* text) {
    char word[16] = {}, a[48] = {}, b[48] = {};
    const int n = std::sscanf(text, "%15s %47s %47s", word, a, b);
    if (!h.vm || !h.world || !h.story_started) {
        h.vc->SendClientMessage(player, 0xFF8080FF, "Use /startstory first.");
        return;
    }
    if (std::strcmp(word, "savegame") == 0) {   // "savegame [NAME]": the same snapshot as a save disk, now
        if (n >= 2 && !valid_name(a)) {
            h.vc->SendClientMessage(player, 0xFF8080FF, "Save names use letters, digits, - and _ (40 at most).");
            return;
        }
        save(h.vc, *h.vm, *h.world, uint32_t(h.game_ms), player, n >= 2 ? a : "");
        return;
    }
    // "loadsave [NAME]" (the leader's coop client), "loadsave server NAME",
    // "loadsave sp FILE" (a single-player .b in the server's saves folder).
    const bool server = n == 3 && std::strcmp(a, "server") == 0, sp = n == 3 && std::strcmp(a, "sp") == 0;
    std::string file = sp && std::string(b).ends_with(".b") ? std::string(b, std::strlen(b) - 2) : b;
    if (n == 3 ? !(server || sp) || !valid_name(file) : n == 2 && !valid_name(a)) {
        h.vc->SendClientMessage(player, 0xFF8080FF,
                                "Usage: /loadsave [NAME] (your coop saves), /loadsave server NAME, /loadsave sp FILE.b.");
        return;
    }
    if (player != h.world->leader()) {
        h.vc->SendClientMessage(player, 0xFF8080FF, "Only the leader (player %d) can load.", h.world->leader());
        return;
    }
    if (server || sp) {
        const std::string path = std::string(SAVE_DIR) + "/" + file + (sp ? ".b" : ".vccs");
        const auto f = read_file(path);
        if (!f) {
            log("[coop] load '%s' refused: no such file", path.c_str());
            h.vc->SendClientMessage(player, 0xFF8080FF, "Not loaded: no %s on the server.", path.c_str());
            return;
        }
        if (!sp) return load(h, player, path, *f);
        std::string err;
        const std::string converted = import_sp(*h.vm, *f, file, err);
        if (converted.empty()) {
            log("[coop] load '%s' refused: %s", path.c_str(), err.c_str());
            h.vc->SendClientMessage(player, 0xFF8080FF, "Not loaded: %s.", err.c_str());
            return;
        }
        write_file("sp_" + file, converted, err);   // for vccs.py; a failure here changes nothing
        return load(h, player, path, converted);
    }
    if (!is_coop(*h.world, player)) {
        h.vc->SendClientMessage(player, 0xFF8080FF, "Your saves are on your PC: that needs the coop client.");
        return;
    }
    if (loading.active) {
        h.vc->SendClientMessage(player, 0xFF8080FF, "A load is already on its way.");
        return;
    }
    loading = {true, next_transfer++, player, n == 2 ? a : "", "", 0, Clock::now() + std::chrono::seconds(30), {}};
    std::string m;
    put(m, loading.request);
    m += loading.name;
    send_client(h.vc, player, coop_protocol::LOAD_REQUEST, m);
    log("[coop] load: asked player %d's coop client for %s (request %u)", player,
        loading.name.empty() ? "its newest save" : loading.name.c_str(), loading.request);
    h.vc->SendClientMessage(player, 0xFFFF00FF, "Asking your coop client for %s...",
                            loading.name.empty() ? "your newest save" : loading.name.c_str());
}

}  // namespace coop
