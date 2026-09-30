#include "world.hpp"

#include "../../shared/coop_protocol.hpp"
#include "saves.hpp"

#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace coop {

namespace {

// Script handles. Server entities keep their id under a tag; our own records
// (virtual chars, blips, car generators, spheres) count up from RECORD_BASE.
constexpr int32_t VEHICLE_BASE = 0x10000, OBJECT_BASE = 0x20000, PICKUP_BASE = 0x30000;
constexpr int32_t RECORD_BASE = 0x100000;
constexpr int32_t PLAYER_CHAR = 0x7FFFFFF0;
constexpr int32_t WORLD_ID = 1;              // every player's default world
constexpr float DEG2RAD = 3.14159265f / 180.0f;
constexpr int32_t MI_COLLECTABLE1 = 410;     // "package1" [SP]

// Pickups. Models from GAME_FILES data/maps/generic.ide and default.ide.
constexpr int32_t MI_MONEY = 337, MI_PICKUP_INFO = 365, MI_PICKUP_HEALTH = 366, MI_PICKUP_ADRENALINE = 367,
                  MI_PICKUP_BODYARMOUR = 368, MI_PICKUP_BRIBE = 375, MI_PICKUP_BONUS = 376,
                  MI_PICKUP_KILLFRENZY = 383, MI_PICKUP_PROPERTY = 406, MI_PICKUP_PROPERTY_FORSALE = 407,
                  MI_PICKUP_REVENUE = 408, MI_PICKUP_CLOTHES = 409;
// ePickupType [SP]
constexpr int32_t PICKUP_IN_SHOP = 1, PICKUP_ON_STREET = 2, PICKUP_ONCE = 3, PICKUP_ONCE_TIMEOUT = 4,
                  PICKUP_ONCE_TIMEOUT_SLOW = 5, PICKUP_COLLECTABLE1 = 6, PICKUP_MONEY = 8, PICKUP_ON_STREET_SLOW = 15,
                  PICKUP_ASSET_REVENUE = 16, PICKUP_PROPERTY_LOCKED = 17, PICKUP_PROPERTY_FORSALE = 18;
constexpr int32_t WEAPONTYPE_HEALTH = 37, WEAPONTYPE_ARMOUR = 38;
constexpr int32_t MI_PICKUP_SAVEGAME = 411, MI_GRENADE = 270;
// Pickup sounds: cDMAudio::PlayFrontEndSound(sound, param) (1.0: 0x5F9960) as the
// 1.0 exe calls it, read from the pushes in GivePlayerGoodiesWithPickUpMI
// (0x43D910) and CPickup::Update (0x440DD5..0x441459). Weapon sounds take
// model - MI_GRENADE as the param, the rest 0.
constexpr uint32_t SOUND_PICKUP_WEAPON_BOUGHT = 0x4D, SOUND_PICKUP_WEAPON = 0x4E, SOUND_PICKUP_HEALTH = 0x4F,
                   SOUND_PICKUP_ADRENALINE = 0x52, SOUND_PICKUP_ARMOUR = 0x53, SOUND_PICKUP_BONUS = 0x54,
                   SOUND_PICKUP_MONEY = 0x55, SOUND_PICKUP_HIDDEN_PACKAGE = 0x56;
// A taken respawning pickup waits in this world: the server streams it out of
// every player's game (0x7A, the client deletes the object and its glow), since
// the stock server shows a pickup only in world 0, the player's world, its
// secondary world or 10000 + player id.
constexpr int32_t HIDDEN_PICKUP_WORLD = 999999;
// eWeaponType -> model: weapon.dat's model column in file order. [GAME_FILES data/weapon.dat]
constexpr int32_t WEAPON_MODEL[37] = {-1,  259, 260, 261, 262, 263, 264, 265, 266, 267, 268, 269, 270,
                                      270, 271, 272, 273, 274, 275, 277, 278, 279, 281, 282, 283, 284,
                                      280, 276, 285, 286, 287, 288, 289, 290, 291, 289, 292};
// [SP: AmmoForWeapon, AmmoForWeapon_OnStreet, CostOfWeapon]
constexpr int32_t AMMO_FOR_WEAPON[38] = {0,  1,  1,  1,   1,   1,   1,   1,   1,   1,  1,   1,    8, 8,   8,   8, 8,  68, 24,
                                         32, 28, 20, 200, 120, 120, 120, 120, 120, 40, 28, 8, 300, 200, 1000, 1, 400, 36, 0};
constexpr int32_t AMMO_ON_STREET[38] = {0,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1, 1, 4,   4,   4,   4, 4,   34, 12,
                                        16, 14, 10, 100, 60, 60, 60, 60, 60, 20, 14, 4, 150, 100, 500, 1, 400, 36, 0};
constexpr int32_t COST_OF_WEAPON[40] = {0,    10,   10,    10,    10,   10,   10,   10,    10,   10,
                                        10,   10,   1000,  1000,  1000, 500,  8000, 250,   400,  1200,
                                        1250, 1250, 800,   800,   650,  1200, 5000, 400,   10000, 10000,
                                        8000, 8000, 8000,  10000, 1000, 11000, 500, 20,    10,   0};

// CPickups::WeaponForModel: health and armour count as "weapons" for the shop
// price; 0 = not a weapon pickup.
// Pickup handles are PICKUP_BASE + (generation << 11 | server id): the server
// reuses ids at once, and a stale handle (REMOVE_PICKUP or HAS_PICKUP_BEEN_COLLECTED
// after the pickup was taken) must not hit the pickup that got the id next --
// the game's GetNewUniquePickupIndex does the same. Generation 1..415 keeps the handle
// below RECORD_BASE and never equal to PICKUP_BASE. The server id lives in
// Pickup::id: after a save is loaded, a pickup keeps its old handle under a new id.

int32_t weapon_for_model(int32_t model) {
    if (model == MI_PICKUP_HEALTH) return WEAPONTYPE_HEALTH;
    if (model == MI_PICKUP_BODYARMOUR || model == MI_PICKUP_ADRENALINE) return WEAPONTYPE_ARMOUR;
    for (int32_t w = 1; w < 37; ++w)
        if (WEAPON_MODEL[w] == model) return w;
    return 0;
}

// CRadar::GetRadarTraceColour, bright variants. [SP]
constexpr uint32_t BLIP_COLOURS[] = {0x712B49FF, 0x5FA06AFF, 0x80A7F3FF, 0xE1E1E1FF,
                                     0xFFFF00FF, 0xFF00FFFF, 0x00FFFFFF};

// VC:MP 0x6B message types, from the client's vcmp+0xFBA20: 0 = help box
// (CHud::SetHelpMessage), 1 = subtitle, 3..9 = big message styles 0..6.
constexpr int MSG_HELP = 0, MSG_SUBTITLE = 1, MSG_BIG = 3;

bool in_box(float v, float a, float b) {
    return v >= std::min(a, b) && v <= std::max(a, b);
}

// GetSpeed()'s magnitude is a per-frame move delta; the game's COMMAND_GET_CAR_SPEED
// scales it to m/s at the 50 fps physics rate. [SP]
constexpr float GAME_SPEED_TO_METERS_PER_SECOND = 50.0f;

// The game's PlayerInAngledAreaCheckCommand (3D case), inlined for the one opcode
// we support: a rectangle from infPoint to supPoint, extruded by `width` along
// the perpendicular built from the angle between the two points, plus a z
// range. [SP]
bool in_angled_area_3d(float px, float py, float pz, float infX, float infY, float infZ, float supX, float supY,
                       float supZ, float width) {
    if (infZ > supZ) std::swap(infZ, supZ);
    float initAngle = std::atan2(supX - infX, infY - supY) + 1.57079633f;   // HALFPI
    float rotInfX = infX + width * std::sin(initAngle), rotInfY = infY - width * std::cos(initAngle);
    float side1X = supX - infX, side1Y = supY - infY;
    float side1Len = std::sqrt(side1X * side1X + side1Y * side1Y);
    float side2X = rotInfX - infX, side2Y = rotInfY - infY;
    float side2Len = std::sqrt(side2X * side2X + side2Y * side2Y);
    if (side1Len < 0.0001f || side2Len < 0.0001f) return false;
    float x = px - infX, y = py - infY;
    float along1 = (x * side1X + y * side1Y) / side1Len;
    if (along1 < 0.0f || along1 > side1Len) return false;
    float along2 = (x * side2X + y * side2Y) / side2Len;
    return along2 >= 0.0f && along2 <= side2Len && pz >= infZ && pz <= supZ;
}

PluginFuncs* log_funcs = nullptr;
FILE* log_file = nullptr;

}  // namespace

void init_log(PluginFuncs* vc) {
    log_funcs = vc;
    log_file = std::fopen("coop_log.txt", "w");
}

void log(const char* format, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, format);
    std::vsnprintf(buf, sizeof buf, format, ap);
    va_end(ap);
    if (log_funcs) log_funcs->LogMessage("%s", buf);
    if (log_file) {
        std::fprintf(log_file, "%s\n", buf);
        std::fflush(log_file);
    }
}

void World::load_data(const std::string& dir) {
    std::ifstream m(dir + "/models.txt");
    if (!m) throw std::runtime_error("missing " + dir + "/models.txt (run plugin/tools/gen_data.py)");
    models_.assign(1, -1);
    for (int idx, id; m >> idx >> id;) {
        std::string name;
        std::getline(m, name);
        if (idx >= int(models_.size())) models_.resize(idx + 1, -1);
        models_[idx] = id;
    }
    for (const char* f : {"/navig.zon", "/info.zon"}) {
        std::ifstream z(dir + f);
        if (!z) throw std::runtime_error("missing " + dir + f);
        for (std::string line; std::getline(z, line);) {
            std::replace(line.begin(), line.end(), ',', ' ');
            std::istringstream s(line);
            Zone zone;
            int type;
            if (s >> zone.name >> type >> zone.x1 >> zone.y1 >> zone.z1 >> zone.x2 >> zone.y2 >> zone.z2)
                zones_.push_back(zone);
        }
    }
    gxt_.load(dir + "/american.gxt");

    std::ifstream vb(dir + "/vehicle_base.txt");
    if (!vb) throw std::runtime_error("missing " + dir + "/vehicle_base.txt (run plugin/tools/gen_data.py)");
    int id;
    float base;
    while (vb >> id >> base) vehicle_base_[id] = base;

    // keys.txt is optional, # comments. Per line either "button keybits" (the
    // VC:MP game key mask every client syncs: movement, sprint, jump, fire)
    // or "button vk CODE" (a Windows virtual-key the server binds with
    // RegisterKeyBind, for keys the sync does not carry, like F and Enter).
    data_dir_ = dir;
    std::ifstream keys(dir + "/keys.txt");
    for (std::string line; std::getline(keys, line);) {
        std::istringstream s(line.substr(0, line.find('#')));
        int button;
        std::string word;
        if (!(s >> button >> word)) continue;
        if (word == "vk") {
            int32_t code;
            int32_t bind = vc_->GetKeyBindUnusedSlot();
            if (s >> code && bind >= 0 && vc_->RegisterKeyBind(bind, 1, code, 0, 0) == vcmpErrorNone) {
                pad_binds_[bind] = {button, code};
            }
        } else {
            pad_keys_[button] = uint32_t(std::stoul(word));
        }
    }
    log("[coop] keys.txt: %zu game-key buttons, %zu key binds", pad_keys_.size(), pad_binds_.size());
}

void World::on_key_bind(int32_t player, int32_t bind, bool down) {
    auto it = pad_binds_.find(bind);
    if (it == pad_binds_.end()) return;
    if (down) held_binds_[player].insert(it->second.first);
    else held_binds_[player].erase(it->second.first);
    if (keylog.count(player))
        vc_->SendClientMessage(player, 0xAAAAFFFF, "bind vk %d %s (button %d)", it->second.second, down ? "down" : "up",
                               it->second.first);
}

bool World::button_held(int32_t player, int32_t button) {
    if (player < 0) return false;
    if (auto it = pad_keys_.find(button); it != pad_keys_.end() && (vc_->GetPlayerGameKeys(player) & it->second))
        return true;
    auto h = held_binds_.find(player);
    return h != held_binds_.end() && h->second.count(button);
}

namespace {

// What /learnkeys asks for, in the words of the PC controls, and the CPad
// buttons main.scm checks that each key stands for. [VC PC default controls:
// sprint = CROSS, enter vehicle = TRIANGLE, jump = SQUARE, attack = CIRCLE;
// menus browse with the movement keys = left stick / D-pad]
struct LearnStep {
    const char* prompt;
    std::vector<int32_t> buttons;
};
const std::vector<LearnStep> LEARN_STEPS = {
    {"MOVE LEFT", {100, 10}},
    {"MOVE RIGHT", {101, 11}},
    {"MOVE FORWARD", {102}},
    {"MOVE BACKWARD", {103}},
    {"SPRINT", {16}},
    {"ENTER VEHICLE", {15}},
    {"JUMP", {14}},
    {"ATTACK / FIRE", {17}},
};

}  // namespace

void World::learn_keys(int32_t player) {
    learner_ = player;
    learn_step_ = 0;
    learned_.clear();
    vc_->SendClientMessage(player, 0xFFFF00FF, "Key setup: press and release each key when asked.");
    prompt_learn();
}

void World::prompt_learn() {
    const LearnStep& s = LEARN_STEPS[learn_step_];
    vc_->SendClientMessage(learner_, 0xFFFF00FF, "(%zu/%zu) Press %s", learn_step_ + 1, LEARN_STEPS.size(), s.prompt);
    vc_->SendGameMessage(learner_, MSG_SUBTITLE, "Key setup: press %s", s.prompt);
}

void World::on_keys_change(int32_t player, uint32_t old_keys, uint32_t new_keys) {
    // Learning: take the key once it is released, if it was the only one held.
    if (player == learner_ && new_keys == 0 && old_keys != 0) {
        const LearnStep& s = LEARN_STEPS[learn_step_];
        for (int32_t b : s.buttons) learned_[b] = old_keys;
        vc_->SendClientMessage(player, 0xAAAAFFFF, "%s = key bits %u", s.prompt, old_keys);
        log("[keys] learned %s = %u", s.prompt, old_keys);
        if (++learn_step_ < LEARN_STEPS.size()) {
            prompt_learn();
        } else {
            std::ofstream f(data_dir_ + "/keys.txt");
            f << "# Written by /learnkeys. Pad button -> VC:MP game key bits (decimal).\n";
            for (const LearnStep& st : LEARN_STEPS)
                for (int32_t b : st.buttons) f << b << ' ' << learned_[b] << "    # " << st.prompt << '\n';
            for (const auto& [bind, bc] : pad_binds_) f << bc.first << " vk " << bc.second << '\n';
            pad_keys_ = learned_;
            learner_ = -1;
            log("[coop] keys.txt written by player %d, %zu buttons", player, pad_keys_.size());
            vc_->SendClientMessage(player, 0xFFFF00FF, "Key setup done, saved to scm/keys.txt.");
        }
    }
    if (!keylog.count(player)) return;
    uint32_t down = new_keys & ~old_keys, up = old_keys & ~new_keys;
    log("[keys] player %d: 0x%X -> 0x%X (down 0x%X, up 0x%X)", player, old_keys, new_keys, down, up);
    vc_->SendClientMessage(player, 0xAAAAFFFF, "keys 0x%X  down %u  up %u", new_keys, down, up);
}

namespace {
void put(std::string& s, const auto& v) { s.append(reinterpret_cast<const char*>(&v), sizeof v); }
}

void World::unstuck(int32_t player) {
    vc_->SetPlayerOption(player, vcmpPlayerOptionControllable, 1);
    vc_->SetPlayerOption(player, vcmpPlayerOptionWidescreen, 0);
    vc_->RestoreCamera(player);
    fade_end_ = 0;
    fade_rgb_ = 0;
    send_fade(player, 0, 1);
    // Undo what a cutscene may have left on the client: streaming off, a script area.
    for (auto [opcode, value] : {std::pair<uint16_t, int32_t>{0x03AF, 1}, {0x04BB, 0}}) {
        std::string msg;
        put(msg, uint32_t(0));
        put(msg, opcode);
        msg += char(1);
        msg += char(coop_protocol::ARG_VALUE);
        put(msg, value);
        send_client(player, coop_protocol::EXEC, msg);
    }
    log("[coop] player %d used /unstuck", player);
}

// Debug ped keys, outside the script variables' range (a shadow key is a
// global offset or 0x80000000 | thread << 5 | index).
static constexpr uint32_t CROWD_KEY = 0xFFFFFE00;

void World::debug_ped(int32_t player, int32_t model_id, const std::string& mode, int32_t weapon) {
    if (weapon < 0 || weapon >= 37) weapon = 0;
    float x, y, z;
    if (!pos_of(player, x, y, z)) return;
    const float h = vc_->GetPlayerHeading(player);   // radians, 0 = north (+y)
    const uint32_t PED_KEY = 0xFFFFFF00;             // not a script variable
    using namespace coop_protocol;
    auto exec = [&](uint16_t opcode, std::initializer_list<std::pair<uint8_t, int32_t>> args, const std::string& extra = {}) {
        std::string msg;
        put(msg, uint32_t(0));
        put(msg, opcode);
        msg += char(args.size() + !extra.empty());
        msg += extra;
        for (auto [kind, v] : args) {
            msg += char(kind);
            if (kind == ARG_SHADOW || kind == ARG_OUT) put(msg, PED_KEY);
            if (kind != ARG_OUT) put(msg, v);
        }
        send_all(EXEC, msg);
    };
    auto bits = [](float f) { int32_t v; std::memcpy(&v, &f, 4); return v; };
    exec(0x0247, {{ARG_VALUE, model_id}});   // REQUEST_MODEL
    if (weapon) exec(0x0247, {{ARG_VALUE, WEAPON_MODEL[weapon]}});
    exec(0x038B, {});                        // LOAD_ALL_MODELS_NOW
    std::string car(1, char(ARG_VEHICLE));   // the nearest server vehicle, for car / warp / enter
    int32_t best = -1;
    if (mode == "car" || mode == "warp" || mode == "enter") {
        float best_d = 15.0f * 15.0f, cx = 0, cy = 0, cz = 0;
        for (int32_t v = 0; v < 1000; ++v) {
            float vx, vy, vz;
            if (!vc_->CheckEntityExists(vcmpEntityPoolVehicle, v) || vc_->GetVehiclePosition(v, &vx, &vy, &vz) != vcmpErrorNone) continue;
            const float d = (vx - x) * (vx - x) + (vy - y) * (vy - y) + (vz - z) * (vz - z);
            if (d < best_d) best_d = d, best = v, cx = vx, cy = vy, cz = vz;
        }
        if (best < 0) {
            vc_->SendClientMessage(player, 0xFF8080FF, "No vehicle within 15 units.");
            return;
        }
        put(car, VEHICLE_BASE + best), put(car, vc_->GetVehicleModel(best)), put(car, cx), put(car, cy), put(car, cz);
    }
    if (mode == "car") {   // CREATE_CHAR_INSIDE_CAR
        exec(0x0129, {{ARG_VALUE, 4}, {ARG_VALUE, model_id}, {ARG_OUT, 0}}, car);
        log("[coop] debug: player %d asked for a ped, model %d, driving vehicle %d", player, model_id, best);
        return;
    }
    exec(0x009A, {{ARG_VALUE, 4}, {ARG_VALUE, model_id}, {ARG_VALUE, bits(x - 3.0f * std::sin(h))},   // CREATE_CHAR CIVMALE
                  {ARG_VALUE, bits(y + 3.0f * std::cos(h))}, {ARG_VALUE, bits(z)}, {ARG_OUT, 0}});
    if (weapon) exec(0x01B2, {{ARG_SHADOW, 0}, {ARG_VALUE, weapon}, {ARG_VALUE, 9999}});   // GIVE_WEAPON_TO_CHAR (dies -> drop)
    if (mode == "warp" || mode == "enter") {   // WARP_CHAR_INTO_CAR / SET_CHAR_OBJ_ENTER_CAR_AS_DRIVER (char, car)
        std::string msg;
        put(msg, uint32_t(0)), put(msg, uint16_t(mode == "warp" ? 0x036A : 0x01D5));
        msg += char(2), msg += char(ARG_SHADOW);
        put(msg, PED_KEY), put(msg, int32_t(0));
        send_all(EXEC, msg + car);
    } else {
        // As the story's orders (remote): the leader's game alone runs the AI; a kill
        // goes after the nearest player (SET_CHAR_OBJ_KILL_CHAR_ON_FOOT), a walk to
        // the leader (SET_CHAR_OBJ_GOTO_CHAR_ON_FOOT).
        std::string msg;
        put(msg, uint32_t(0)), put(msg, uint16_t(mode == "kill" ? 0x01C9 : 0x01D1));
        msg += char(2), msg += char(ARG_SHADOW);
        put(msg, PED_KEY), put(msg, int32_t(0));
        msg += char(mode == "kill" ? ARG_NEAREST_PLAYER : ARG_PLAYER);
        put(msg, leader());
        send_client(leader(), EXEC, msg);
    }
    log("[coop] debug: player %d asked for a ped, model %d %s", player, model_id, mode.c_str());
}

// "crowd N [MODEL]": N wandering peds around the player, to see how a shared
// population behaves (pool pressure, and how the sync looks on a second client).
// "crowd 0" lets go of every ped the clients made. ponytail: peds land wherever
// the offset falls (water, roofs); ped path nodes would be the real answer.
void World::debug_crowd(int32_t player, int32_t count, int32_t model_id) {
    using namespace coop_protocol;
    if (count <= 0) {
        send_all(MISSION_CLEANUP, {});
        log("[coop] debug: player %d let go of the crowd", player);
        return;
    }
    float x, y, z;
    if (!pos_of(player, x, y, z)) return;
    count = count > 40 ? 40 : count;   // the game's ped pool is 140 (SP NUMPEDS)
    auto exec = [&](uint16_t opcode, std::initializer_list<std::pair<uint8_t, int32_t>> args, uint32_t key) {
        std::string msg;
        put(msg, uint32_t(0));
        put(msg, opcode);
        msg += char(args.size());
        for (auto [kind, v] : args) {
            msg += char(kind);
            if (kind == ARG_SHADOW || kind == ARG_OUT) put(msg, key);
            if (kind != ARG_OUT) put(msg, v);
        }
        send_all(EXEC, msg);
    };
    auto bits = [](float f) { int32_t v; std::memcpy(&v, &f, 4); return v; };
    exec(0x0247, {{ARG_VALUE, model_id}}, 0);   // REQUEST_MODEL
    exec(0x038B, {}, 0);                        // LOAD_ALL_MODELS_NOW
    for (int32_t i = 0; i < count; ++i) {
        const float a = 6.2831853f * float(i) / float(count), r = 8.0f + 12.0f * float(i % 3);
        const uint32_t key = CROWD_KEY + uint32_t(i);   // one key per ped: the clients' ped id
        // CREATE_CHAR CIVMALE; z <= MAP_Z_LOW_LIMIT makes the game find the ground.
        exec(0x009A, {{ARG_VALUE, 4}, {ARG_VALUE, model_id}, {ARG_VALUE, bits(x + r * std::cos(a))},
                      {ARG_VALUE, bits(y + r * std::sin(a))}, {ARG_VALUE, bits(-150.0f)}, {ARG_OUT, 0}}, key);
        exec(0x009C, {{ARG_SHADOW, 0}, {ARG_VALUE, 8}}, key);   // CHAR_WANDER_DIR, 8 = a random path
    }
    log("[coop] debug: player %d asked for a crowd of %d, model %d", player, count, model_id);
}

// ---- /clienttest ------------------------------------------------------------
// The client hooks that broke script entities, checked on the leader's real
// game in a few seconds: CREATE_CHAR (and mark_script_ped), ADD_BLIP_FOR_CHAR
// and the radar lookups (install_blip_lookup_hooks), a hit through
// CPed::InflictDamage (install_damage_hook), IS_CHAR_DEAD on the client and on
// the server (PED_STATE), ADD_BLIP_FOR_CAR on a server car, then cleanup. One
// command or probe in flight at a time, 5 s per answer, like World::remote.
static constexpr uint32_t TEST_PED = 0xFFFFFD00, TEST_PED_BLIP = 0xFFFFFD01, TEST_CAR_BLIP = 0xFFFFFD02;   // not script variables
static constexpr int32_t TEST_PED_MODEL = 30, TEST_CAR_MODEL = 130;   // a civilian (as used with /ped), LANDSTAL

void World::client_test(int32_t asker) {
    if (test_) {
        vc_->SendClientMessage(asker, 0xFF8080FF, "clienttest: already running.");
        return;
    }
    const int32_t L = leader();
    if (L < 0 || !coop_clients || !coop_clients->count(L)) {
        log("[coop] clienttest: asked by player %d, but the leader (%d) has no coop client", asker, L);
        vc_->SendClientMessage(asker, 0xFF8080FF, "clienttest: no coop client (leader %d has none), nothing to test.", L);
        return;
    }
    test_ = ClientTest{};
    test_->asker = asker, test_->player = L;
    log("[coop] clienttest: asked by player %d, running on player %d's client", asker, L);
    vc_->SendClientMessage(asker, 0xFFFF00FF, "clienttest: running on player %d's client...", L);
}

void World::test_check(bool ok, const char* format, ...) {
    char text[200];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    ++test_->total, test_->passed += ok;
    log("[coop] clienttest: %s %s", ok ? "PASS" : "FAIL", text);
    vc_->SendClientMessage(test_->asker, ok ? 0x80FF80FF : 0xFF8080FF, "clienttest: %s %s", ok ? "PASS" : "FAIL", text);
}

// u32 request (0 = no reply), then `body`, to the test's client.
void World::test_send(uint8_t type, const std::string& body, bool reply) {
    ClientTest& T = *test_;
    std::string msg;
    const uint32_t request = reply ? ++next_request_ : 0;
    put(msg, request);
    send_client(T.player, type, msg + body);
    if (reply) T.request = request, T.sent = T.now, T.done = false, T.out.clear();
}

void World::client_test_tick(uint32_t now) {
    if (!test_) return;
    ClientTest& T = *test_;
    T.now = now;
    if (!vc_->IsPlayerConnected(T.player) || !vc_->IsPlayerSpawned(T.player)) {
        log("[coop] clienttest: player %d is gone, test stopped at step %d", T.player, T.step);
        test_.reset();
        return;
    }
    if (now < T.wait_until || (T.request && !T.done && now - T.sent < 5000)) return;
    if (T.request && !T.done) log("[coop] clienttest: step %d: no answer in 5 s", T.step - 1);
    const bool got = T.request && T.done;
    const std::vector<int32_t> o = got ? T.out : std::vector<int32_t>{};
    const bool cond = got && T.cond;
    const int32_t o0 = o.empty() ? 0 : o[0];
    T.request = 0;

    using namespace coop_protocol;
    auto bits = [](float f) { int32_t v; std::memcpy(&v, &f, 4); return v; };
    auto val = [](int32_t v) { std::string s(1, char(ARG_VALUE)); put(s, v); return s; };
    auto out = [](uint32_t key) { std::string s(1, char(ARG_OUT)); put(s, key); return s; };
    auto shadow = [](uint32_t key, int32_t v) { std::string s(1, char(ARG_SHADOW)); put(s, key), put(s, v); return s; };
    auto exec = [&](uint16_t opcode, std::initializer_list<std::string> args, bool reply = true) {
        std::string b;
        put(b, opcode);
        b += char(args.size());
        for (const std::string& a : args) b += a;
        test_send(EXEC, b, reply);
    };
    auto probe = [&](uint8_t kind, int32_t a, int32_t b) {
        std::string s(1, char(kind));
        put(s, a), put(s, b);
        test_send(CLIENT_PROBE, s);
    };
    auto blip_ok = [](int32_t b) { return b != 0 && b != -1; };
    float x = 0, y = 0, z = 0;
    pos_of(T.player, x, y, z);
    const float h = vc_->GetPlayerHeading(T.player);   // radians, 0 = north (+y)

    switch (T.step++) {
    case 0:   // a ped 3 units in front of the player
        exec(0x0247, {val(TEST_PED_MODEL)}, false);   // REQUEST_MODEL
        exec(0x038B, {}, false);                      // LOAD_ALL_MODELS_NOW
        exec(0x009A, {val(4), val(TEST_PED_MODEL), val(bits(x - 3.0f * std::sin(h))), val(bits(y + 3.0f * std::cos(h))),
                      val(bits(z)), out(TEST_PED)});   // CREATE_CHAR CIVMALE
        return;
    case 1:
        T.ped = o0;
        test_check(T.ped > 0, "CREATE_CHAR: ped handle 0x%X", unsigned(T.ped));
        if (T.ped <= 0) {
            T.step = 9;
            return;
        }
        shadow_[TEST_PED] = T.ped, client_peds_[T.ped] = true;   // as World::remote does: PED_STATE finds it by key
        exec(0x0187, {shadow(TEST_PED, T.ped), out(TEST_PED_BLIP)});   // ADD_BLIP_FOR_CHAR
        return;
    case 2:
        T.ped_blip = o0;
        test_check(blip_ok(T.ped_blip), "ADD_BLIP_FOR_CHAR: blip 0x%X", unsigned(T.ped_blip));
        if (blip_ok(T.ped_blip)) probe(PROBE_BLIP, T.ped_blip, 0);
        return;
    case 3:
        if (blip_ok(T.ped_blip)) {
            const bool r = o.size() >= 6;
            test_check(r && o[0] == 1 && o[1] == 2 && o[2] == T.ped, "char blip in the radar table (live %d, type %d, entity 0x%X)",
                       r ? o[0] : -1, r ? o[1] : -1, unsigned(r ? o[2] : -1));
            test_check(r && o[3] == 1, "Draw3dMarkers char lookup finds the ped (%d; 1 = ped, 0 = null)", r ? o[3] : -9);
            test_check(r && (o[5] & 8), "DrawBlips char lookup hooked (sites 0x%X)", unsigned(r ? o[5] : 0));
        }
        exec(0x0226, {shadow(TEST_PED, T.ped), out(0)});   // GET_CHAR_HEALTH
        return;
    case 4:
        T.health = got ? o0 : -1;
        log("[coop] clienttest: GET_CHAR_HEALTH %d", T.health);
        probe(PROBE_DAMAGE, T.ped, 25);
        return;
    case 5:
        log("[coop] clienttest: InflictDamage 25: returned %d, health %d -> %d", o.size() >= 3 ? o[0] : -9,
            o.size() >= 3 ? o[1] : -9, o.size() >= 3 ? o[2] : -9);
        exec(0x0226, {shadow(TEST_PED, T.ped), out(0)});   // GET_CHAR_HEALTH
        return;
    case 6:
        test_check(got && T.health > 0 && o0 < T.health, "a hit through CPed::InflictDamage lowers GET_CHAR_HEALTH (%d -> %d)", T.health,
                   got ? o0 : -1);
        probe(PROBE_DAMAGE, T.ped, 1000);
        return;
    case 7:
        log("[coop] clienttest: InflictDamage 1000: returned %d, health %d -> %d", o.size() >= 3 ? o[0] : -9,
            o.size() >= 3 ? o[1] : -9, o.size() >= 3 ? o[2] : -9);
        exec(0x0118, {shadow(TEST_PED, T.ped)});   // IS_CHAR_DEAD
        return;
    case 8:
        test_check(cond, "IS_CHAR_DEAD on the client after a lethal hit%s", got ? "" : " (no answer)");
        T.wait_until = now + 1500;   // PED_STATE comes 4 times a second
        return;
    case 9:
        if (T.ped > 0 && T.player == leader()) {
            auto it = client_peds_.find(T.ped);
            test_check(it != client_peds_.end() && !it->second, "server IS_CHAR_DEAD from PED_STATE");
        } else if (T.ped > 0) {
            log("[coop] clienttest: server IS_CHAR_DEAD skipped: player %d is no longer the leader", T.player);
        }
        T.car = create_vehicle(TEST_CAR_MODEL, vc_->GetPlayerWorld(T.player), x + 6.0f * std::cos(h), y + 6.0f * std::sin(h),
                                   z + 1.0f, h, -1, -1);   // 6 units to the player's right
        if (T.car < 0) {
            log("[coop] clienttest: CreateVehicle failed, car steps skipped");
            T.step = 13;
            return;
        }
        T.wait_until = now + 1500;   // VC:MP streams it to the client
        return;
    case 10: {
        float cx, cy, cz;
        vc_->GetVehiclePosition(T.car, &cx, &cy, &cz);
        std::string car(1, char(ARG_VEHICLE));
        put(car, VEHICLE_BASE + T.car), put(car, TEST_CAR_MODEL), put(car, cx), put(car, cy), put(car, cz);
        exec(0x0186, {car, out(TEST_CAR_BLIP)});   // ADD_BLIP_FOR_CAR
        return;
    }
    case 11:
        T.car_blip = o0;
        test_check(blip_ok(T.car_blip), "ADD_BLIP_FOR_CAR on server car %d: blip 0x%X%s", T.car, unsigned(T.car_blip),
                   got ? "" : " (no answer: car not found on the client)");
        if (blip_ok(T.car_blip)) probe(PROBE_BLIP, T.car_blip, 0);
        return;
    case 12:
        if (blip_ok(T.car_blip)) {
            const bool r = o.size() >= 6;
            test_check(r && o[0] == 1 && o[1] == 1, "car blip in the radar table (live %d, type %d, entity 0x%X)", r ? o[0] : -1,
                       r ? o[1] : -1, unsigned(r ? o[2] : -1));
            test_check(r && o[3] == 1, "Draw3dMarkers car lookup finds the car (%d; 1 = car, 0 = null)", r ? o[3] : -9);
            test_check(r && (o[5] & 4), "DrawBlips car lookup hooked (sites 0x%X)", unsigned(r ? o[5] : 0));
        }
        [[fallthrough]];
    default:   // cleanup
        if (blip_ok(T.ped_blip)) exec(0x0164, {shadow(TEST_PED_BLIP, T.ped_blip)}, false);   // REMOVE_BLIP
        if (blip_ok(T.car_blip)) exec(0x0164, {shadow(TEST_CAR_BLIP, T.car_blip)}, false);
        if (T.ped > 0) exec(0x009B, {shadow(TEST_PED, T.ped)}, false);                         // DELETE_CHAR
        if (T.car >= 0 && vc_->CheckEntityExists(vcmpEntityPoolVehicle, T.car)) vc_->DeleteVehicle(T.car);
        for (uint32_t k : {TEST_PED, TEST_PED_BLIP, TEST_CAR_BLIP}) shadow_.erase(k);
        client_peds_.erase(T.ped);
        log("[coop] clienttest: %d/%d passed", T.passed, T.total);
        vc_->SendClientMessage(T.asker, T.passed == T.total ? 0x80FF80FF : 0xFF8080FF, "clienttest: %d/%d passed", T.passed, T.total);
        test_.reset();
    }
}

// PROBE_RESULT: u32 request, u8 kind, u8 count, i32 values.
void World::on_probe_result(int32_t player, const uint8_t* p, size_t size) {
    if (size < 6 || !test_ || player != test_->player) return;
    uint32_t request;
    std::memcpy(&request, p, 4);
    if (request != test_->request) return;
    for (size_t i = 0; i < p[5] && 6 + 4 * (i + 1) <= size; ++i) {
        int32_t v;
        std::memcpy(&v, p + 6 + 4 * i, 4);
        test_->out.push_back(v);
    }
    test_->done = true;
}

// ---- coop client messages (shared/coop_protocol.hpp) ----------------------
// Stock clients ignore the script data.

void World::send_client(int32_t player, uint8_t type, const std::string& payload) {
    std::string msg(coop_protocol::MAGIC, 4);
    msg += char(type);
    msg += payload;
    vc_->SendClientScriptData(player, msg.data(), msg.size());
}

void World::send_all(uint8_t type, const std::string& payload) {
    for (int32_t p : players()) send_client(p, type, payload);
}

// One script command on every coop client, plain values, no reply wanted.
void World::exec_all(uint16_t opcode, std::initializer_list<int32_t> args) {
    std::string msg;
    put(msg, uint32_t(0));   // request 0: no answer
    put(msg, opcode);
    msg += char(args.size());
    for (int32_t v : args) msg += char(coop_protocol::ARG_VALUE), put(msg, v);
    send_all(coop_protocol::EXEC, msg);
}

// CCamera::Fade on every coop client.
void World::send_fade(int32_t player, uint32_t ms, uint16_t direction) {
    std::string s;
    put(s, ms), put(s, direction);
    s += char(fade_rgb_ >> 16), s += char(fade_rgb_ >> 8), s += char(fade_rgb_);
    send_client(player, coop_protocol::FADE, s);
}

void World::fade(uint32_t ms, uint16_t direction) {
    fade_end_ = vm_.now + ms;
    for (int32_t p : players()) send_fade(p, ms, direction);
}

// Mission audio plays on every coop client; the script's status checks follow
// the leader's client (queried on demand). Without a coop client leader, or
// when the client stays silent, the checks pass so the story never hangs.
// ponytail: 10 s load / 60 s play timeouts; per-line lengths from the audio
// files if a long line gets cut off.
bool World::audio_command(const scm::Instruction& ins, int32_t slot_1based, const scm::Arg* name, float x, float y, float z) {
    const uint32_t slot = uint32_t(slot_1based - 1);
    if (slot >= audio_.size()) return false;
    Audio& a = audio_[slot];
    std::string s(1, char(slot));
    auto leader_has_client = [&] { return coop_clients && coop_clients->count(leader()); };
    auto query = [&] {
        if (vm_.now - a.queried < 100) return;
        a.queried = vm_.now;
        std::string q(1, char(slot));
        put(q, a.gen);
        send_client(leader(), coop_protocol::AUDIO_QUERY, q);
        if (!audio_logged_) {   // the scene waits on this; log the first exchange
            audio_logged_ = true;
            log("[coop] asked player %d for audio slot %u (gen %u)", leader(), slot + 1, a.gen);
        }
    };
    switch (ins.opcode) {
    case 0x03CF:   // LOAD_MISSION_AUDIO
        a = Audio{uint16_t(a.gen + 1), vm_.now};
        put(s, a.gen);
        s.append(name->text, 8);
        send_all(coop_protocol::AUDIO_LOAD, s);
        return false;
    case 0x03D0:   // HAS_MISSION_AUDIO_LOADED
        if (a.loaded || !leader_has_client()) return true;
        // The wait starts at the first check, not at the load: LAWYER1 loads its
        // line before an 80 s cutscene, so a clock started at the load was
        // already past 10 s when the script first asked, and the client was
        // never queried at all.
        if (!a.asked) a.asked = vm_.now ? vm_.now : 1;
        if (vm_.now - a.asked > 10000) {
            log("[coop] mission audio slot %u: no load report in 10 s, continuing", slot + 1);
            return a.loaded = true;
        }
        query();
        // The script does not wait on this: LAWYER1 asks once and skips the line
        // and its subtitle if the answer is no, so a "not yet, the client is
        // still answering" must hold the thread instead of answering no.
        vm_.retry = true;
        return false;
    case 0x03D1:   // PLAY_MISSION_AUDIO
        // SP: PLAY_MISSION_AUDIO is just DMAudio.PlayLoadedMissionAudio(slot) --
        // calling it again on a sample already playing does nothing, it is not a
        // new playback. A script wait loop (LAWYER1) reissues this opcode every
        // pass, so only the FIRST play after a load may bump `gen`/reset `since`:
        // bumping gen on every repeat would invalidate the in-flight AUDIO_QUERY
        // (on_audio_status drops replies whose gen != a.gen) before the client's
        // answer ever arrives, and resetting `since` every pass would keep
        // pushing the 60 s no-finish timeout out forever. Still forward AUDIO_PLAY
        // every time -- the client just ignores the repeat, as the game does.
        if (!a.playing) ++a.gen, a.since = vm_.now, a.finished = false, a.playing = true;
        put(s, a.gen);
        send_all(coop_protocol::AUDIO_PLAY, s);
        return false;
    case 0x03D2:   // HAS_MISSION_AUDIO_FINISHED
        if (a.finished || !leader_has_client()) return true;
        if (vm_.now - a.since > 60000) {
            log("[coop] mission audio slot %u: no finish report in 60 s, continuing", slot + 1);
            return a.finished = true;
        }
        query();
        return false;
    case 0x040D:   // CLEAR_MISSION_AUDIO
        a = Audio{uint16_t(a.gen + 1), vm_.now};
        put(s, a.gen);
        send_all(coop_protocol::AUDIO_CLEAR, s);
        return false;
    case 0x03D7:   // SET_MISSION_AUDIO_POSITION
        put(s, x), put(s, y), put(s, z);
        send_all(coop_protocol::AUDIO_POSITION, s);
        return false;
    }
    return false;
}

// ---- commands run by the clients' own script engine ------------------------
// Every spawned player runs the command (EXEC). When the script needs its
// result (a condition or outputs), the thread waits on the command until the
// leader's client answers; without a coop client leader, or after 5 s, the
// server's own handling below runs instead.

namespace {
// Cutscenes and the streaming they depend on.
const std::set<uint16_t> CLIENT_COMMANDS = {
    0x023C, 0x023D, 0x0296, 0x02F3,           // LOAD/HAS_..._LOADED/UNLOAD_SPECIAL_CHARACTER, LOAD_SPECIAL_MODEL
    0x0247, 0x0248, 0x0249, 0x038B, 0x03CB,   // REQUEST_MODEL, HAS_MODEL_LOADED, MARK_MODEL_..., LOAD_ALL_MODELS_NOW, LOAD_SCENE
    0x02E4, 0x0244, 0x02E5, 0x02E6, 0x04BC,   // LOAD_CUTSCENE, SET_CUTSCENE_OFFSET, CREATE_CUTSCENE_OBJECT, SET_CUTSCENE_ANIM(_TO_LOOP)
    0x02E7, 0x02E8, 0x02E9, 0x02EA, 0x056A,   // START/GET_TIME/HAS_FINISHED/CLEAR_CUTSCENE, WAS_CUTSCENE_SKIPPED
    0x0569, 0x03EF, 0x041D, 0x04BB,           // LOAD_UNCOMPRESSED_ANIM, MAKE_PLAYER_SAFE_FOR_CUTSCENE, SET_NEAR_CLIP, SET_AREA_VISIBLE
    // Tommy's clothes are special models ('PLAYER', 'PLAY11', ...), not VC:MP
    // skins, so only the client can change them: it runs the real command on
    // its own player ped.
    0x0352, 0x0353,                           // UNDRESS_CHAR, DRESS_CHAR
    0x054C,                                   // LOAD_MISSION_TEXT: counter labels (GEN3_22) are mission text
    0x04F9, 0x04FA, 0x0363,                   // SET/CLEAR_EXTRA_COLOURS, SET_VISIBILITY_OF_CLOSEST_OBJECT_OF_TYPE
    0x054B, 0x0581, 0x041E, 0x03E7,           // ATTACH_CUTSCENE_OBJECT_TO_VEHICLE, DISPLAY_RADAR, SET_RADIO_CHANNEL, FLASH_HUD_OBJECT
    0x01B4,                                   // SET_PLAYER_CONTROL (MakePlayerSafe, the undo of MAKE_PLAYER_SAFE_FOR_CUTSCENE)
    // Where the player looks: the head turn is the client's own ped. Its
    // counterpart PLAYER_LOOK_AT_CHAR_ALWAYS already goes by its char argument.
    0x0230,                                   // STOP_PLAYER_LOOKING
    0x0524, 0x0525, 0x0522,                   // ATTACH_CUTSCENE_OBJECT_TO_BONE/COMPONENT, DISABLE_CUTSCENE_SHADOWS
    0x04E4, 0x058A, 0x0598,                   // REQUEST_COLLISION, ADD_BIG_GUN_FLASH, CREATE_DUST_EFFECT_FOR_CUTSCENE_HELI
    0x044D, 0x0169,                           // LOAD_SPLASH_SCREEN, SET_FADING_COLOUR (2 2 2 = show the splash, at once)
    // SWITCH_STREAMING is back: it was dropped over a crash that turned out to
    // be our own watchdog's trap flag (STATUS_SINGLE_STEP in a Windows wait),
    // and single player switches streaming off exactly so a loaded scene is not
    // unloaded again around the player during a cutscene.
    0x03AF, 0x03AD,                           // SWITCH_STREAMING, SWITCH_RUBBISH
    // Car AI: a car a client ped drives is driven by the client's game.
    0x00A7, 0x02C2, 0x00A8, 0x00A9,           // CAR_GOTO_COORDINATES(_ACCURATE), CAR_WANDER_RANDOMLY, CAR_SET_IDLE
    0x00AD, 0x00AE, 0x00AF, 0x04BA,           // SET_CAR_CRUISE_SPEED, _DRIVING_STYLE, _MISSION, _FORWARD_SPEED
    0x0477, 0x04E0, 0x0466, 0x0428, 0x048B,   // SET_CAR_TEMP_ACTION, _STRAIGHT_LINE_DISTANCE, _CHANGE_LANE, _AVOID_LEVEL_TRANSITIONS, _RANDOM_ROUTE_SEED
    // Story audit (docs/STORY_AUDIT.md), GENERL1 onwards. Boat, heli and plane
    // AI, car physics flags and car actions: the car's physics run in the game
    // of whoever syncs it, so every client sets them on its copy. ponytail: a
    // client that has not streamed the car in drops the command (no reply is
    // asked, so nothing waits); replay flags on stream-in if that shows.
    0x02D3, 0x02D4, 0x02DB, 0x0323,           // BOAT_GOTO_COORDS, BOAT_STOP, SET_BOAT_CRUISE_SPEED, ANCHOR_BOAT
    0x04A2, 0x04D0, 0x04D1, 0x04DF,           // HELI_GOTO_COORDS, SET/CLEAR_HELI_ORIENTATION, SET_HELI_STABILISER
    0x0564, 0x0541, 0x04D2, 0x039F,           // MAKE_HELI_COME_CRASHING_DOWN, FIRE_HUNTER_GUN, PLANE_GOTO_COORDS, TURN_CAR_TO_FACE_COORD
    0x032C, 0x03A2, 0x04BD, 0x0508,           // SET_CAR_RAM_CAR, SET_CAR_STATUS, MARK_CAR_AS_CONVOY_CAR, CLOSE_ALL_CAR_DOORS
    0x04FE, 0x04E1, 0x050B, 0x0221,           // BURST_CAR_TYRE, POP_CAR_BOOT(_USING_PHYSICS), APPLY_BRAKES_TO_PLAYERS_CAR
    0x0519, 0x0574,                           // FREEZE_CAR_POSITION(_AND_DONT_LOAD_COLLISION)
    0x02AA, 0x053F, 0x01EC, 0x03AB, 0x039C,   // SET_CAR_ONLY_DAMAGED_BY_PLAYER, SET_CAN_BURST_CAR_TYRES, SET_CAR_HEAVY, _STRONG, _WATERTIGHT
    0x03ED, 0x0423, 0x03F5, 0x0587, 0x0493,   // SET_UPSIDEDOWN_CAR_NOT_DAMAGED, SET_CAR_TRACTION, SET_CAR_CAN_BE_DAMAGED, SET_LOAD_COLLISION_FOR_CAR_FLAG, SET_TANK_DETONATE_CARS
    0x01E2, 0x03AC,                           // ADD_ROUTE_POINT, REMOVE_ROUTE (ped routes: client AI)
    // The player's own ped (a ped handle goes to the clients anyway, by its
    // char_mask; these add the PLAYER_CHAR case): each client runs it on its
    // own player, as SET_CHAR_ANSWERING_MOBILE below.
    0x0372, 0x053D, 0x0350, 0x04D7,           // SET/CLEAR_CHAR_WAIT_STATE, SET_CHAR_STAY_IN_SAME_PLACE, FREEZE_CHAR_POSITION
    0x01BE, 0x020E, 0x022F, 0x022C,           // TURN_CHAR_TO_FACE_COORD/CHAR, STOP_CHAR_LOOKING, CHAR_LOOK_AT_CHAR_ALWAYS
    0x04EB, 0x0464, 0x0465, 0x0579,           // SET_CHAR_CROUCH, ATTACH/DETACH_CHAR_TO/FROM_CAR, CLEAR_ALL_CHAR_ANIMS
    0x0514, 0x039E,                           // SET_CHAR_CAN_BE_DAMAGED_BY_MEMBERS_OF_GANG, SET_CHAR_CANT_BE_DRAGGED_OUT
    // Client-local effects: fires (START_SCRIPT_FIRE's handle is shadowed like
    // a ped's), particles, the video/lift cameras, announcements, building swaps.
    0x02CF, 0x031A, 0x02D0, 0x02D1, 0x0325,   // START_SCRIPT_FIRE, REMOVE_ALL_SCRIPT_FIRES, IS_SCRIPT_FIRE_EXTINGUISHED, REMOVE_SCRIPT_FIRE, START_CAR_FIRE
    0x039D, 0x0437, 0x03AE,                   // ADD_MOVING_PARTICLE_EFFECT, CREATE_SINGLE_PARTICLE, REMOVE_PARTICLE_EFFECTS_IN_AREA
    0x04C7, 0x0507, 0x032A, 0x057D, 0x03B6,   // SWITCH_SECURITY_CAMERA, SWITCH_LIFT_CAMERA, SET_CAMERA_ZOOM, PLAY_ANNOUNCEMENT, SWAP_NEAREST_BUILDING_MODEL
    // Queries only a game can answer (path nodes, collision): the leader's
    // client answers, the others run it for nothing.
    0x02C1, 0x03D3, 0x04D3, 0x02C0, 0x04B9,   // GET_CLOSEST_CAR_NODE(_WITH_HEADING), GET_NTH_CLOSEST_CAR_NODE, GET_CLOSEST_CHAR_NODE, GET_CLOSEST_STRAIGHT_ROAD
    0x02CE,                                   // GET_GROUND_Z_FOR_3D_COORD
    0x0500, 0x0548, 0x0523,                   // IS_PLAYER_WEARING (the outfit is client-side), CHECK_FOR_PED_MODEL_AROUND_PLAYER, HAS_GLASS_BEEN_SHATTERED_NEARBY
    0x04ED, 0x04EE,                           // REQUEST/HAS_..._LOADED (IFP blocks, streamed like models); REMOVE_ANIMATION: see its case
    0x0540, 0x052C, 0x03FD,                   // SET_PLAYER_AUTO_AIM, SET_PLAYER_DRUNKENNESS, SET_DRUNK_INPUT_DELAY (the local player)
    // Sound and the player's own ped, all client-local: the mission-passed
    // jingle, one-off sounds at a point, the player's voice, and the player ped
    // hidden for a scene (VC:MP has no such state, GTA's own command does it).
    0x0394, 0x018C, 0x04E2, 0x0336,           // PLAY_MISSION_PASSED_TUNE, ADD_ONE_OFF_SOUND, SHUT_PLAYER_UP, SET_PLAYER_VISIBLE
    0x02DF,                                   // IS_PLAYER_SHOOTING: only the leader's game knows
    // The phone call (cellfon, &12 = the player): GTA's PED_ANSWER_MOBILE state
    // puts the phone in the hand and blocks sprinting, attacking and entering cars.
    0x052B,                                   // SET_CHAR_ANSWERING_MOBILE
    // M7 S1: GTA's own population setup, run by each client's game (its CTheZones,
    // path nodes, gang table, ped threat table). Journaled (below), so a client
    // that joins later, or a load, gets the story's current setup.
    0x0152, 0x015C, 0x0324, 0x04EC,           // SET_ZONE_CAR_INFO, SET_ZONE_PED_INFO, SET_ZONE_GROUP, SET_ZONE_CIVILIAN_CAR_INFO
    0x01E7, 0x01E8, 0x022A, 0x022B,           // SWITCH_ROADS_ON/OFF, SWITCH_PED_ROADS_ON/OFF
    0x0236, 0x0237, 0x0592,                   // SET_GANG_CAR_MODEL, SET_GANG_WEAPONS, SET_GANG_ATTACK_PLAYER_WITH_COPS
    0x03F1, 0x03F2,                           // SET/CLEAR_THREAT_FOR_PED_TYPE
    0x01EB, 0x03DE,                           // SET_CAR/PED_DENSITY_MULTIPLIER
    // Side missions (docs/SIDE_MISSIONS_RESEARCH.md §4): the patients sit in the
    // leader's copy of the ambulance, so his game counts them.
    0x01E9, 0x01EA,                           // GET_NUMBER_OF_PASSENGERS, GET_MAXIMUM_NUMBER_OF_PASSENGERS
    0x045F, 0x0216, 0x03AA,                   // SET_ALL_OCCUPANTS_OF_CAR_LEAVE_CAR, SET_TAXI_LIGHTS, POLICE_RADIO_MESSAGE
    // The wanted system's script state, per game (docs/WANTED_RESEARCH.md §3).
    0x03C7, 0x01F7, 0x03BF,                   // SET_WANTED_MULTIPLIER, SET_POLICE_IGNORE_PLAYER, SET_EVERYONE_IGNORE_PLAYER
    // Rampages (docs/RAMPAGES_RESEARCH.md R1): START_KILL_FRENZY goes to the leader
    // alone (World::remote); every game gets FORCE_RANDOM_PED_TYPE.
    0x01F9, 0x03DF,                           // START_KILL_FRENZY, FORCE_RANDOM_PED_TYPE
};
// Checks on the player's char that the server answers from the player's VC:MP state.
const std::set<uint16_t> SERVER_PLAYER_CHAR_CHECKS = {
    0x0118, 0x00DF, 0x0449, 0x00DB, 0x0448, 0x044B,   // IS_CHAR_DEAD, IS_CHAR_IN_ANY_CAR/SITTING, IS_CHAR_IN_CAR/SITTING, ON_FOOT
    0x056C,   // IS_CHAR_IN_ANY_POLICE_VEHICLE (the ambient cop thread polls this on the player every frame)
};
// M6 JRNL: client-run commands whose effect outlives a mission. The server
// replays the last of each after a load. ponytail: SWAP_NEAREST_BUILDING_MODEL
// (not implemented yet) and the outfit (UNDRESS/DRESS_CHAR) belong here too (S7).
const std::set<uint16_t> JOURNALED = {
    0x0363, 0x03B6,                                           // SET_VISIBILITY_OF_CLOSEST_OBJECT_OF_TYPE, SWAP_NEAREST_BUILDING_MODEL
    0x0152, 0x015C, 0x0324, 0x04EC, 0x01E7, 0x01E8, 0x022A, 0x022B,   // M7 S1 zones and roads
    0x0236, 0x0237, 0x0592, 0x03F1, 0x03F2, 0x01EB, 0x03DE,   // gangs, threats, densities
    0x03C7, 0x01F7, 0x03BF,                                   // wanted multiplier, police/everyone ignore the player
};
// The leading args that name the state a JOURNALED command sets (the rest is
// its value); commands that undo each other share a family. A journal entry
// is keyed by family + those args, so the newest value wins.
// ponytail: entries replay in key order, not story order; two overlapping road
// boxes switched in turn could replay in the wrong order.
uint16_t journal_family(uint16_t op) { return op == 0x01E8 ? 0x01E7 : op == 0x022B ? 0x022A : op == 0x03F2 ? 0x03F1 : op; }
size_t journal_key_args(uint16_t op, size_t n) {
    switch (op) {
    case 0x0152: case 0x015C: case 0x0324: case 0x04EC: return 2;   // zone, day/night
    case 0x01E7: case 0x01E8: case 0x022A: case 0x022B: return 6;   // the box
    case 0x0236: case 0x0237: case 0x0592: return 1;                 // the gang
    case 0x03F1: case 0x03F2: return 2;                              // ped type, threat
    case 0x03B6: return 4;                                           // the spot (x, y, z, radius): a swap back replaces it
    case 0x01EB: case 0x03DE: return 0;
    default: return n - 1;                                           // 0x0363: all but the on/off flag
    }
}
// An EXEC body (u16 opcode, u8 count, per arg u8 kind + value) we journal or
// replay: a JOURNALED opcode with plain values and texts only. Also the check
// on a loaded JRNL. With `key`, the entry's journal key.
bool journal_body_ok(const std::string& b, std::string* key = nullptr) {
    if (b.size() < 3) return false;
    uint16_t op;
    std::memcpy(&op, b.data(), 2);
    const size_t n = uint8_t(b[2]);
    if (!JOURNALED.count(op) || n == 0) return false;
    const size_t k = journal_key_args(op, n);
    size_t at = 3, key_end = 3;
    for (size_t i = 0; i < n; ++i) {
        const uint8_t kind = uint8_t(b[at]);
        if (kind != coop_protocol::ARG_VALUE && kind != coop_protocol::ARG_TEXT) return false;
        at += kind == coop_protocol::ARG_TEXT ? 9 : 5;
        if (at > b.size()) return false;
        if (i + 1 == k) key_end = at;
    }
    if (at != b.size()) return false;
    if (key) {
        const uint16_t family = journal_family(op);
        *key = std::string(reinterpret_cast<const char*>(&family), 2) + b.substr(3, key_end - 3);
    }
    return true;
}
const std::set<uint16_t> BLIP_COMMANDS = {0x0164, 0x0165, 0x0166, 0x0168, 0x018B};   // REMOVE, COLOUR, DIM, SCALE, DISPLAY

// Vehicle model classification for IS_PLAYER_IN_TAXI/ANY_BOAT/FLYING_VEHICLE
// and IS_CHAR_IN_ANY_POLICE_VEHICLE below. Ids from the game's model index
// vehicle enum (MI_LANDSTAL = 130 .. MI_VICECHEE = 236); not in models.txt
// since these vehicles are always-resident .ide models, never requested
// through main.scm's dynamic model table.
const std::set<int32_t> TAXI_MODELS = {150, 168, 188, 216};   // TAXI, CABBIE, ZEBRA, KAUFMAN
// Law enforcement per the game's COMMAND_IS_CHAR_IN_ANY_POLICE_VEHICLE, which
// excludes MI_PREDATOR (the police boat) even though it's law-enforcement.
const std::set<int32_t> LAW_ENFORCEMENT_MODELS = {156, 157, 162, 163, 220, 236};   // POLICE, ENFORCER, RHINO, BARRACKS, FBIRANCH, VICECHEE
const std::set<int32_t> BOAT_MODELS = {160, 176, 182, 183, 184, 202, 203, 214, 223};   // PREDATOR, SQUALO, SPEEDER, REEFER, TROPIC, COASTG, DINGHY, MARQUIS, JETMAX
const std::set<int32_t> FLYING_MODELS = {155, 165, 177, 180, 181, 190, 194, 199, 217, 218, 227, 231};   // HUNTER, CHOPPER, SEASPAR, AIRTRAIN, DEADDODO, SKIMMER, RCBARON, SPARROW, MAVERICK, VCNMAV, POLMAV, RCGOBLIN
}

// Peds live in the clients' games: every command with a ped handle runs there.
// Commands on the player's own char stay on the server (VC:MP owns the
// player), except checks the server cannot answer, which the leader's client
// answers for its own player.
bool World::client_side(scm::Thread& t, const scm::Instruction& ins) {
    if (ins.opcode == 0x01FA) return frenzy_on_ && coop_clients && coop_clients->count(frenzy_player_);   // READ_KILL_FRENZY_STATUS
    if (CLIENT_COMMANDS.count(ins.opcode)) return true;
    const auto key = [&](const scm::Arg& a) {
        return a.type == scm::GLOBAL_VAR ? uint32_t(a.i) : 0x80000000u | t.id << 5 | uint32_t(a.i);
    };
    if (BLIP_COMMANDS.count(ins.opcode)) {   // a blip a client made (ADD_BLIP_FOR_CHAR)
        const scm::Arg& a = ins.args[0];
        auto s = a.type == scm::GLOBAL_VAR || a.type == scm::LOCAL_VAR ? shadow_.find(key(a)) : shadow_.end();
        return s != shadow_.end() && s->second == vm_.get_int(t, a);
    }
    // vc.json types DOES_CHAR_EXIST's parameter as a plain int, so it carries no
    // char_mask; it is a ped command like the rest.
    const uint32_t mask = ins.opcode == 0x056D ? 1u : ins.info->char_mask;
    if (!mask || ins.opcode == 0x01F5) return false;   // GET_PLAYER_CHAR
    if (creates_ped_arg(ins) >= 0) return true;
    size_t first = 0;
    while (!(mask >> first & 1)) ++first;
    if (vm_.get_int(t, ins.args[first]) != PLAYER_CHAR) return true;
    return ins.info->is_condition && !SERVER_PLAYER_CHAR_CHECKS.count(ins.opcode);
}

// A command that creates a ped: its first char_mask arg is an output slot.
// client_side and remote both use it (no list of ped-creating opcodes).
int World::creates_ped_arg(const scm::Instruction& ins) const {
    const uint32_t mask = ins.info->char_mask;
    if (!mask) return -1;
    size_t first = 0;
    while (!(mask >> first & 1)) ++first;
    return first >= ins.args.size() - ins.info->num_outputs ? int(first) : -1;
}

bool World::remote(scm::Thread& t, const scm::Instruction& ins, bool& result) {
    if (!client_side(t, ins)) return false;
    const auto& A = ins.args;
    const size_t outs = ins.info->num_outputs;
    const bool wants_reply = ins.info->is_condition || outs;
    auto key = [&](const scm::Arg& a) {
        return a.type == scm::GLOBAL_VAR ? uint32_t(a.i) : 0x80000000u | t.id << 5 | uint32_t(a.i);
    };

    if (auto it = pending_.find(t.id); it != pending_.end() && it->second.ip == ins.offset) {
        Pending& p = it->second;
        if (!p.done && vm_.now - p.sent < 5000) {
            vm_.retry = true;
            return true;
        }
        if (!p.done) {
            log("[coop] %04X %s: no answer from player %d in 5 s, continuing without it", ins.opcode, ins.info->name, p.player);
            pending_.erase(it);
            return false;
        }
        const int ped_arg = creates_ped_arg(ins);
        if (ins.opcode == 0x01FA && !p.outputs.empty()) {   // READ_KILL_FRENZY_STATUS from the starter's game
            int32_t& st = p.outputs[0];
            // 0 = that game has no frenzy: not started yet (EXECs are not ordered;
            // 3 s grace), else over there (a death, a lost start): FAILED, so the
            // script brings the skull back.
            if (st == 0) st = vm_.now - frenzy_at_ < 3000 ? 1 : 3;
            if (st != 1) {
                frenzy_on_ = false;
                log("[coop] rampage %s (player %d)", st == 2 ? "passed" : "failed", p.player);
            }
        }
        for (size_t i = 0; i < outs && i < p.outputs.size(); ++i) {
            const scm::Arg& a = A[A.size() - outs + i];
            vm_.set_int(t, a, p.outputs[i]);
            shadow_[key(a)] = p.outputs[i];
            // A command that creates a ped returns its handle here first, before
            // PED_STATE ever mentions it: default it alive (chars_ defaulting to
            // "dead" for every real ped is the bug IS_CHAR_DEAD had).
            if (ped_arg >= 0 && A.size() - outs + i == size_t(ped_arg))
                client_peds_[p.outputs[i]] = true, ped_drops_.erase(p.outputs[i]);   // a reused handle drops again
        }
        result = p.cond;
        const int32_t answered_by = p.player;
        pending_.erase(it);
        // A model the client never loads must not hang the story (HAS_SPECIAL_CHARACTER_LOADED, HAS_MODEL_LOADED).
        if (ins.opcode == 0x023D || ins.opcode == 0x0248 || ins.opcode == 0x04EE) {   // + HAS_ANIMATION_LOADED
            const uint64_t k = uint64_t(t.id) << 32 | ins.offset;
            if (result) {
                not_loaded_since_.erase(k);
            } else if (auto [s, fresh] = not_loaded_since_.try_emplace(k, vm_.now); !fresh && vm_.now - s->second > 15000) {
                log("[coop] %04X %s %d: still not loaded on player %d after 15 s, continuing", ins.opcode, ins.info->name,
                    vm_.get_int(t, A[0]), answered_by);
                not_loaded_since_.erase(s);
                result = true;
            }
        }
        return true;
    }

    // Script peds' AI runs in the leader's game only (RESEARCH §10 A): the others
    // steer their copies to the leader's PED_STATE. A kill order goes after the
    // player nearest the ped (ARG_NEAREST_PLAYER, chosen by the leader's client);
    // KILL_PLAYER_* (a player index) travels as KILL_CHAR_* on that player's ped.
    const std::string name = ins.info->name;
    const bool kill = name.find("_KILL_") != std::string::npos || name.find("AIM_GUN_AT") != std::string::npos;
    const bool by_index = ins.opcode == 0x01CA || ins.opcode == 0x01CC;   // SET_CHAR_OBJ_KILL_PLAYER_ON_FOOT / _ANY_MEANS
    static const std::set<std::string> AI = {"SET_CHAR_THREAT_SEARCH", "CLEAR_CHAR_THREAT_SEARCH", "SET_CHAR_HEED_THREATS",
        "SET_CHAR_STAY_IN_SAME_PLACE", "SET_CHAR_PERSONALITY", "SET_CHAR_WAIT_STATE", "SET_CHAR_CEASE_ATTACK_TIMER",
        "SET_CHAR_RUNNING", "SET_CHAR_USE_PEDNODE_SEEK", "SET_CHAR_CROUCH_WHEN_THREATENED", "SET_CHAR_AS_LEADER",
        "SET_PLAYER_AS_LEADER"};
    // Plain moves go to every game: a copy that only follows PED_STATE is seconds
    // late, and the intro deletes Ken 3 s after he leaves the car (2026-09-30:
    // the followers' Ken never ran to his office). The sync corrects any drift.
    static const std::set<uint16_t> MOVES = {0x01D3, 0x03E2, 0x0211, 0x0239, 0x0319};   // LEAVE_CAR, LEAVE_ANY_CAR, GOTO/RUN_TO_COORD, SET_CHAR_RUNNING
    const bool ai_only = (name.rfind("SET_CHAR_OBJ_", 0) == 0 || AI.count(name)) && !MOVES.count(ins.opcode) && !A.empty() &&
                         A[0].type != scm::TEXT_LABEL && vm_.get_int(t, A[0]) != PLAYER_CHAR;
    std::string body;
    put(body, uint16_t(by_index ? ins.opcode - 1 : ins.opcode));
    body += char(A.size());
    for (size_t i = 0; i < A.size(); ++i) {
        const scm::Arg& a = A[i];
        const bool is_var = a.type == scm::GLOBAL_VAR || a.type == scm::LOCAL_VAR;
        if (i >= A.size() - outs) {
            body += char(coop_protocol::ARG_OUT);
            put(body, key(a));
        } else if (a.type == scm::TEXT_LABEL) {
            body += char(coop_protocol::ARG_TEXT);
            body.append(a.text, 8);
        } else {
            int32_t v = vm_.get_int(t, a);
            if (a.type == scm::FLOAT) std::memcpy(&v, &a.f, 4);
            if (i < 32 && (ins.info->model_mask >> i & 1) && ins.opcode != 0x01F9) v = model(v);   // START_KILL_FRENZY: raw ids, -1 none, -2 any car [SP]
            auto s = is_var ? shadow_.find(key(a)) : shadow_.end();
            const int32_t car = i < 32 && (ins.info->car_mask >> i & 1) ? vehicle(v) : -1;
            float cx, cy, cz;
            if ((i < 32 && (ins.info->char_mask >> i & 1) && v == PLAYER_CHAR) || (by_index && i == 1)) {
                body += char(i > 0 && (kill || by_index) ? coop_protocol::ARG_NEAREST_PLAYER : coop_protocol::ARG_PLAYER);
                v = leader();   // a ped's target (argument 1+) is the leader's ped on every client
            } else if (car >= 0 && vc_->GetVehiclePosition(car, &cx, &cy, &cz) == vcmpErrorNone) {
                body += char(coop_protocol::ARG_VEHICLE);
                put(body, v);
                put(body, vc_->GetVehicleModel(car));
                put(body, cx), put(body, cy), put(body, cz);
                continue;
            } else if (s != shadow_.end() && s->second == v) {
                body += char(coop_protocol::ARG_SHADOW);
                put(body, key(a));
            } else {
                body += char(coop_protocol::ARG_VALUE);
            }
            put(body, v);
        }
    }

    // M6 JRNL: the last value of a client-state command that outlives a mission,
    // keyed by everything but its last argument (the on/off flag).
    if (std::string jk; journal_body_ok(body, &jk)) journal_[jk] = body;
    const bool frenzy = ins.opcode == 0x01F9 || ins.opcode == 0x01FA;   // the starter's game only (R1: its kills count)
    const int32_t L = ins.opcode == 0x01FA ? frenzy_player_ : leader();
    const bool ask = wants_reply && coop_clients && coop_clients->count(L);
    const uint32_t request = ask ? ++next_request_ : 0;
    // UNDRESS_CHAR / DRESS_CHAR on the player dress only Tommys (is_tommy).
    const bool dress_player = (ins.opcode == 0x0352 || ins.opcode == 0x0353) && !A.empty() && vm_.get_int(t, A[0]) == PLAYER_CHAR;
    for (int32_t p : players()) {
        if (dress_player && !is_tommy(p)) continue;
        if ((ai_only || frenzy) && p != L) continue;
        std::string msg;
        put(msg, p == L ? request : uint32_t(0));
        send_client(p, coop_protocol::EXEC, msg + body);
    }
    // A cutscene turns GTA's widescreen on by itself, and clearing the camera
    // fields on the client was not enough (the bars came back). VC:MP keeps its
    // own widescreen state per player, so that one is turned off here too.
    if (ins.opcode == 0x02EA)   // CLEAR_CUTSCENE
        for (int32_t p : players()) vc_->SetPlayerOption(p, vcmpPlayerOptionWidescreen, 0);
    if (!ask) return false;
    pending_[t.id] = Pending{request, ins.offset, L, vm_.now, false, false, {}};
    vm_.retry = true;
    return true;
}

// The game puts z <= -100 on the ground (FindGroundZForCoord). The server has
// no collision, so the leader's client answers GET_GROUND_Z_FOR_3D_COORD x y
// 1000 through EXEC. Returns false while waiting (Vm::retry is set); without a
// coop client leader or an answer within 5 s, `z` is left as it is.
bool World::ground_z(scm::Thread& t, const scm::Instruction& ins, float x, float y, float& z, bool* answered) {
    if (auto it = pending_.find(t.id); it != pending_.end() && it->second.ip == ins.offset) {
        Pending& p = it->second;
        if (!p.done && vm_.now - p.sent < 5000) {
            vm_.retry = true;
            return false;
        }
        if (p.done && !p.outputs.empty()) {
            std::memcpy(&z, &p.outputs[0], 4);
            log("[coop] ground_z: answer from player %d, z %.2f", p.player, z);
            if (answered) *answered = true;
        }
        else {
            const char* why = p.done ? "empty answer" : "no answer in 5 s";
            // Approximation used only because the client couldn't be asked in
            // time: borrow the leader's own z. Still wrong, but better than the
            // -100 script default, which drops the vehicle 100 units below the
            // map (SP CREATE_CAR) and never gets found again.
            float px, py, pz;
            if (z <= -100.0f && pos_of(p.player, px, py, pz)) {
                z = pz;
                log("[coop] ground_z: %s, using player %d's z %.2f as fallback", why, p.player, z);
            } else {
                log("[coop] no ground height from player %d (%s), teleporting to z %.0f", p.player, why, z);
            }
        }
        pending_.erase(it);
        return true;
    }
    const int32_t L = leader();
    if (!coop_clients || !coop_clients->count(L)) {
        log("[coop] ground_z: no query sent, leader %d, coop_clients %s", L,
            !coop_clients ? "null" : "does not contain leader");
        // Approximation, same reasoning as the no-answer case above: borrow the
        // leader's own z rather than leaving z at -100.
        float px, py, pz;
        if (z <= -100.0f && pos_of(L, px, py, pz)) {
            z = pz;
            log("[coop] ground_z: no leader to ask, using player %d's z %.2f as fallback", L, z);
        }
        return true;
    }
    std::string msg;
    put(msg, ++next_request_);
    put(msg, uint16_t(0x02CE));
    msg += char(4);
    for (float v : {x, y, 1000.0f}) {
        msg += char(coop_protocol::ARG_VALUE);
        put(msg, v);
    }
    msg += char(coop_protocol::ARG_OUT);
    put(msg, uint32_t(0));   // not a script variable
    send_client(L, coop_protocol::EXEC, msg);
    log("[coop] ground_z: query 0x02CE sent to leader %d", L);
    pending_[t.id] = Pending{next_request_, ins.offset, L, vm_.now, false, false, {}};
    vm_.retry = true;
    return false;
}

void World::on_exec_result(int32_t player, const uint8_t* p, size_t size) {
    if (size < 6) return;
    uint32_t request;
    std::memcpy(&request, p, 4);
    for (auto& [id, pending] : pending_) {
        if (pending.request != request || pending.player != player) continue;
        pending.cond = p[4] != 0;
        for (size_t i = 0; i < p[5] && 6 + 4 * (i + 1) <= size; ++i) {
            int32_t v;
            std::memcpy(&v, p + 6 + 4 * i, 4);
            pending.outputs.push_back(v);
        }
        pending.done = true;
    }
    if (auto it = replies_.find(request); it != replies_.end() && it->second.first == player) {   // a command's query
        std::vector<int32_t> out;
        for (size_t i = 0; i < p[5] && 6 + 4 * (i + 1) <= size; ++i) {
            int32_t v;
            std::memcpy(&v, p + 6 + 4 * i, 4);
            out.push_back(v);
        }
        auto done = std::move(it->second.second);
        replies_.erase(it);
        done(out);
    }
    if (test_ && test_->request == request && test_->player == player) {   // /clienttest
        test_->cond = p[4] != 0;
        for (size_t i = 0; i < p[5] && 6 + 4 * (i + 1) <= size; ++i) {
            int32_t v;
            std::memcpy(&v, p + 6 + 4 * i, 4);
            test_->out.push_back(v);
        }
        test_->done = true;
    }
}

void World::on_audio_status(int32_t player, const uint8_t* p, size_t size) {
    if (size < 5 || player != leader() || p[0] >= audio_.size()) return;
    Audio& a = audio_[p[0]];
    uint16_t gen;
    std::memcpy(&gen, p + 1, 2);
    if (audio_status_logged_ < 3) {
        ++audio_status_logged_;
        log("[coop] audio status from %d: slot %u, gen %u (waiting for %u), loaded %u, finished %u", player, p[0] + 1, gen,
            a.gen, p[3], p[4]);
    }
    if (gen != a.gen) return;
    a.loaded = a.loaded || p[3] == 1;
    if (p[4] != 0 && !a.finished) log("[coop] mission audio slot %u finished", p[0] + 1);
    a.finished = a.finished || p[4] != 0;
}

// PED_STATE: leader -> every other coop client, unchanged. u8 count, count*PED_STATE_RECORD bytes.
void World::on_ped_state(int32_t player, const uint8_t* p, size_t size) {
    if (!ped_state_logged_)
        log("[coop] PED_STATE from %d (leader %d): %zu bytes, %d peds", player, leader(), size, size ? p[0] : -1);
    if (player != leader() || size < 1 || size != 1 + size_t(p[0]) * coop_protocol::PED_STATE_RECORD) return;
    if (!ped_state_logged_) {
        log("[coop] relaying PED_STATE from leader %d", player);
        ped_state_logged_ = true;
    }
    // Peds live on the coop clients, not chars_; each PED_STATE record already
    // carries whether its ped is dead (flags bit 1), so remember it instead of
    // only relaying it -- IS_CHAR_DEAD (0x0118) reads client_peds_ from this.
    for (size_t i = 0, n = p[0]; i < n; ++i) {
        const uint8_t* rec = p + 1 + i * coop_protocol::PED_STATE_RECORD;   // u32 key, f32 x,y,z, f32 heading, i32 health, u8 flags, ...
        uint32_t k;
        std::memcpy(&k, rec, 4);
        const bool dead = rec[24] & 1;
        auto s = shadow_.find(k);
        if (s == shadow_.end()) continue;   // key not (yet) mapped to a handle
        bool& alive = client_peds_[s->second];
        if (alive && dead && !ped_death_logged_) {
            log("[coop] PED_STATE: ped %d is dead", s->second);
            ped_death_logged_ = true;
        }
        alive = !dead;
        uint16_t car;
        std::memcpy(&car, rec + 25, 2);
        if (!dead && (rec[24] & 2) && car) ped_cars_[s->second] = car;
        else ped_cars_.erase(s->second);
    }
    std::string payload(reinterpret_cast<const char*>(p), size);
    if (coop_clients)
        for (int32_t c : *coop_clients)
            if (c != player) send_client(c, coop_protocol::PED_STATE, payload);
}

// PED_DAMAGE: non-leader -> leader, unchanged. u8 count, count*9 bytes.
void World::on_ped_damage(int32_t player, const uint8_t* p, size_t size) {
    if (player == leader() || size < 1 || size != 1 + size_t(p[0]) * 9) return;
    const int32_t L = leader();
    if (!coop_clients || !coop_clients->count(L)) return;
    if (!ped_damage_logged_) {
        log("[coop] relaying PED_DAMAGE to leader %d", L);
        ped_damage_logged_ = true;
    }
    send_client(L, coop_protocol::PED_DAMAGE, std::string(reinterpret_cast<const char*>(p), size));
}

// PED_DROP from the leader: what CPed::SetDead leaves behind (SP
// CreateDeadPedWeaponPickups, 1.0 0x43DF30; CreateDeadPedMoney). u32 key, u8 count,
// per entry i32 kind (weapon, -1 money), i32 amount, f32 x, y, z. Once per death:
// only the leader's report counts, and a script ped (key known here) drops once
// per handle; /ped peds (key not a script variable) rely on the client sending once.
void World::on_ped_drop(int32_t player, const uint8_t* p, size_t size) {
    if (size < 5 || size != 5 + size_t(p[4]) * 20) return;
    uint32_t key;
    std::memcpy(&key, p, 4);
    // 0x40000000 | key: an ambient ped (M7 S3), sent once by whichever client owns it.
    if (!(key & 0x40000000u) ? player != leader() : ambient_drop_ok && !ambient_drop_ok(player, key & ~0x40000000u)) return;
    if (auto s = shadow_.find(key); s != shadow_.end() && !ped_drops_.insert(s->second).second) return;
    for (size_t i = 0, n = p[4]; i < n; ++i) {
        const uint8_t* e = p + 5 + i * 20;
        int32_t kind, amount;
        float x, y, z;
        std::memcpy(&kind, e, 4), std::memcpy(&amount, e + 4, 4);
        std::memcpy(&x, e + 8, 4), std::memcpy(&y, e + 12, 4), std::memcpy(&z, e + 16, 4);
        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) || amount < 0) continue;
        if (kind == -1) {   // CPickups::CreateSomeMoney: the client placed each pile
            if (amount > 0 && amount <= 100000) create_pickup(MI_MONEY, PICKUP_MONEY, amount, x, y, z);
            log("[coop] ped drop (key %u): $%d at %.1f %.1f %.1f", key, amount, x, y, z);
            continue;
        }
        // Unarmed, the detonator, and a gun with no ammo drop nothing (melee = types 1..11).
        if (kind <= 0 || kind >= 37 || kind == 34 || (amount == 0 && kind > 11)) continue;
        const int32_t model = WEAPON_MODEL[kind], q = std::min(amount, AMMO_ON_STREET[kind] / 2);
        z += 0.3f;
        // CPickups::TryToMerge_WeaponType: a ONCE_TIMEOUT pickup of the same weapon within 7.5 units takes the ammo.
        bool merged = false;
        for (auto& [h, o] : pickups_) {
            const float dx = o.x - x, dy = o.y - y, dz = o.z - z;
            if (o.type == PICKUP_ONCE_TIMEOUT && o.model == model && dx * dx + dy * dy + dz * dz < 7.5f * 7.5f) {
                o.quantity += q, merged = true;
                break;
            }
        }
        if (!merged) create_pickup(model, PICKUP_ONCE_TIMEOUT, q, x, y, z);
        log("[coop] ped drop (key %u): weapon %d, %d rounds %s at %.1f %.1f %.1f", key, kind, q,
            merged ? "merged into a pickup" : "as a pickup", x, y, z);
    }
}

// ---- players --------------------------------------------------------------

std::vector<int32_t> World::players() {
    std::vector<int32_t> out;
    for (uint32_t i = 0, n = vc_->GetMaxPlayers(); i < n; ++i)
        if (vc_->IsPlayerConnected(int32_t(i)) && vc_->IsPlayerSpawned(int32_t(i))) out.push_back(int32_t(i));
    return out;
}

int32_t World::leader() {
    if (leader_ >= 0 && vc_->IsPlayerConnected(leader_) && vc_->IsPlayerSpawned(leader_)) return leader_;
    auto p = players();
    int32_t next = p.empty() ? -1 : p.front();
    if (next != leader_ && next >= 0) {
        log("[coop] leader is now player %d", next);
        char name[64] = {};
        vc_->GetPlayerName(next, name, sizeof name);
        const char* why = leader_ < 0 ? "" : vc_->IsPlayerConnected(leader_) ? " (the leader died)" : " (the leader left)";
        vc_->SendClientMessage(-1, 0xFFFF00FF, "Player %d (%.24s) is the leader now%s.", next, name, why);
    }
    return leader_ = next;
}

// Tommy is skin 0, his outfits 161..171 and 180 (see UNDRESS_CHAR). A player
// whose class has another skin keeps it (2026-09-29, user: players choose
// their skins; whatever uses Tommy's skin skips them).
bool World::is_tommy(int32_t p) {
    const int32_t s = vc_->GetPlayerSkin(p);
    return s == 0 || (s >= 161 && s <= 171) || s == 180;
}

void World::on_player_spawn(int32_t player) {
    leader();
    if (outfit_skin_ >= 0 && is_tommy(player)) vc_->SetPlayerSkin(player, outfit_skin_);   // the story's outfit, after a death or a late join
    // A respawn's RestorePlayerStuffDuringResurrection resets the game's stars.
    vc_->SetPlayerWantedLevel(player, team_wanted_);
    if (coop_clients && coop_clients->count(player)) send_wanted(player);
    auto it = died_at_.find(player);
    if (it == died_at_.end()) return;   // first spawn: keep the story's start point
    if (respawn_near_leader_.erase(player)) {   // died during a mission, not the leader: back beside him
        const int32_t L = leader();
        float lx, ly, lz;
        if (L >= 0 && L != player && pos_of(L, lx, ly, lz)) {
            const float h = vc_->GetPlayerHeading(L);   // 2 u behind him
            vc_->SetPlayerWorld(player, vc_->GetPlayerWorld(L));
            vc_->SetPlayerPosition(player, lx + 2.0f * std::sin(h), ly - 2.0f * std::cos(h), lz);
            log("[coop] player %d respawned next to leader %d (mission running)", player, L);
            died_at_.erase(it);
            return;
        }
    }
    const std::array<float, 3>& at = it->second;
    if (!hospital_restarts_.empty()) {
        const RestartPoint* best = nullptr;
        float best_d2 = 0;
        // ponytail: SP picks the closest restart on the same island, falling back to
        // nearest overall. navig.zon/info.zon zones carry no island number here, so this
        // is plain nearest-point; add island grouping if a wrong-island respawn shows up.
        for (const RestartPoint& r : hospital_restarts_) {
            float dx = r.x - at[0], dy = r.y - at[1], dz = r.z - at[2];
            float d2 = dx * dx + dy * dy + dz * dz;
            if (!best || d2 < best_d2) best = &r, best_d2 = d2;
        }
        vc_->SetPlayerPosition(player, best->x, best->y, best->z + PED_BASE);
        vc_->SetPlayerHeading(player, best->heading * DEG2RAD);
    }
    died_at_.erase(it);
}

// Mission failure by death (2026-09-29, design rule 1): the leader's death
// fails the mission as SP's death-arrest does; another player's does not, and
// he respawns next to the leader while a mission runs. leader_ is still the dead
// player here: leader() hands the role on only once it sees him unspawned.
void World::on_player_death(int32_t player) {
    float x, y, z;
    if (pos_of(player, x, y, z)) died_at_[player] = {x, y, z};
    if (player == leader_) {
        const std::string failed = vm_.deatharrest();
        if (!failed.empty()) log("[coop] leader %d wasted: mission '%s' failed (death-arrest)", player, failed.c_str());
        set_team_wanted(0, "the leader died");   // SP: the death's Reset clears the stars ...
        respray_wanted_ = 0, respray_at_ = 0;      // ... and the respray's minimum (m_nMinWantedLevel)
    } else if (vm_.mission_running) {
        respawn_near_leader_.insert(player);
    }
}

// VC:MP gives a left player's id to the next one: nothing of his carries over.
void World::on_player_disconnect(int32_t player) {
    died_at_.erase(player), respawn_near_leader_.erase(player);
    held_binds_.erase(player), collect_held_.erase(player), collect_debug_.erase(player), keylog.erase(player);
    for (auto& [h, p] : pickups_) p.touching.erase(player);
    if (learner_ == player) learner_ = -1;
    if (saver_ == player) saver_ = -1;
}

bool World::pos_of(int32_t p, float& x, float& y, float& z) {
    x = y = z = 0;
    return p >= 0 && vc_->GetPlayerPosition(p, &x, &y, &z) == vcmpErrorNone;
}

bool World::in_car(int32_t p) {
    return p >= 0 && vc_->GetPlayerVehicleId(p) > 0 && vc_->GetPlayerInVehicleStatus(p) == vcmpPlayerVehicleIn;
}

bool World::on_mission() {
    if (vm_.mission_flag_offset < 0) return vm_.mission_running;
    scm::Thread globals;
    return vm_.get_int(globals, scm::Arg{scm::GLOBAL_VAR, vm_.mission_flag_offset}) != 0;
}

// /cleanup: what a mission's end does, and more: every script car no player
// sits in is deleted now, held ones included (saves before 2026-09-30 carried
// cars players had driven off as held for ever). Not during a mission.
void World::debug_cleanup(int32_t player) {
    if (vm_.mission_running || on_mission()) {
        vc_->SendClientMessage(player, 0xFF8080FF, "/cleanup: not during a mission.");
        return;
    }
    mission_cleanup();
    std::set<int32_t> occupied;
    for (int32_t p : players())
        if (in_car(p)) occupied.insert(vc_->GetPlayerVehicleId(p));
    int n = 0;
    for (int32_t v : std::set<int32_t>(script_cars_)) {
        if (occupied.count(v)) continue;
        if (vc_->CheckEntityExists(vcmpEntityPoolVehicle, v)) vc_->DeleteVehicle(v), ++n;
        forget_car(v);
    }
    for (int32_t v : std::set<int32_t>(unneeded_cars_))
        if (!occupied.count(v) && vc_->CheckEntityExists(vcmpEntityPoolVehicle, v)) vc_->DeleteVehicle(v), ++n;
    unneeded_cars_.clear();
    log("[coop] player %d used /cleanup: %d script cars deleted", player, n);
    vc_->SendClientMessage(-1, 0xFFFF00FF, "Cleanup: %d script cars deleted, mission state reset.", n);
}

// /fail: the running mission fails as if the leader had died (its own fail
// branch: MISSION FAILED, cleanup), also past SET_DEATHARREST_STATE 0.
void World::debug_fail(int32_t player) {
    const std::string failed = vm_.deatharrest(true);
    if (failed.empty()) {
        vc_->SendClientMessage(player, 0xFF8080FF, "/fail: no mission to fail (or it is not inside a GOSUB yet).");
        return;
    }
    log("[coop] player %d used /fail: mission '%s' failed", player, failed.c_str());
    vc_->SendClientMessage(-1, 0xFFFF00FF, "Mission '%s' failed (/fail).", failed.c_str());
}

// /clearpeds: SP CLEAR_AREA_OF_CHARS over the whole map on every coop client.
// The game removes only peds that CanBeDeleted: released script peds and
// ambient ones, never a mission's live peds or a player.
void World::debug_clearpeds(int32_t player) {
    auto bits = [](float f) { int32_t v; std::memcpy(&v, &f, 4); return v; };
    exec_all(0x042B, {bits(-5000.0f), bits(-5000.0f), bits(-500.0f), bits(5000.0f), bits(5000.0f), bits(5000.0f)});
    log("[coop] player %d used /clearpeds", player);
    vc_->SendClientMessage(-1, 0xFFFF00FF, "Peds cleared (released and ambient ones).");
}

void World::debug_objective(int32_t player) {
    if (last_subtitle_.empty() && last_help_.empty()) {
        vc_->SendClientMessage(player, 0xFF8080FF, "No mission text yet.");
        return;
    }
    if (!last_subtitle_.empty()) message(MSG_SUBTITLE, last_subtitle_, player);
    if (!last_help_.empty()) message(MSG_HELP, last_help_, player);
}

// The zone's name as the game shows it: the smallest navig.zon zone around
// (x, y) whose name is a GXT key (info.zon's names are not).
std::string World::zone_name(float x, float y) const {
    const Zone* best = nullptr;
    for (const Zone& z : zones_)
        if (in_box(x, z.x1, z.x2) && in_box(y, z.y1, z.y2) && gxt_.get(z.name) != z.name &&
            (!best || (z.x2 - z.x1) * (z.y2 - z.y1) < (best->x2 - best->x1) * (best->y2 - best->y1)))
            best = &z;
    return best ? gxt_.get(best->name) : "Vice City";
}

namespace {
const char* compass(float dx, float dy) {   // +y is north, +x east
    static const char* const DIR[] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
    const float deg = std::atan2(dx, dy) * 57.29578f;
    return DIR[int(std::lround((deg < 0 ? deg + 360.0f : deg) / 45.0f)) % 8];
}
}  // namespace

// /where: the mission's blips (off a mission: the contact points), nearest first.
void World::debug_where(int32_t player) {
    float px, py, pz;
    if (!pos_of(player, px, py, pz)) return;
    const bool mission = vm_.mission_running || on_mission();
    struct Spot { float d, x, y; const char* what; };
    std::vector<Spot> spots;
    static const char* const KIND[] = {"marker", "car", "ped", "object", "pickup"};
    for (const auto& [h, b] : blips_) {
        if (b.sprite != 0 || (mission ? b.contact : !b.contact)) continue;
        float x = b.x, y = b.y, z = b.z;
        if (b.kind != 0 && !entity_pos(b.target, x, y, z)) continue;
        spots.push_back({std::hypot(x - px, y - py), x, y, KIND[std::clamp(b.kind, 0, 4)]});
    }
    std::sort(spots.begin(), spots.end(), [](const Spot& a, const Spot& b) { return a.d < b.d; });
    if (spots.empty()) {
        vc_->SendClientMessage(player, 0xFF8080FF, mission ? "No mission blip right now." : "No contact point on the map.");
        return;
    }
    for (size_t i = 0; i < spots.size() && i < 4; ++i)
        vc_->SendClientMessage(player, 0xFFFF00FF, "%s %s: %s, %.0f units %s", mission ? "Mission" : "Contact", spots[i].what,
                               zone_name(spots[i].x, spots[i].y).c_str(), spots[i].d, compass(spots[i].x - px, spots[i].y - py));
}

// /warp: the contact points and the radar icons (safehouses, shops...), in
// blip order. /warp N or /warp PLACE (part of the zone's name): the team there.
void World::debug_warp(int32_t player, const std::string& arg) {
    struct Place { float x, y, z; std::string name; };
    std::vector<Place> places;
    for (const auto& [h, b] : blips_)
        if (b.kind == 0 && (b.contact || (b.sprite != 0 && !b.short_range)))
            places.push_back({b.x, b.y, b.z, zone_name(b.x, b.y) + (b.contact ? " (contact)" : " (icon " + std::to_string(b.sprite) + ")")});
    if (places.empty()) {
        vc_->SendClientMessage(player, 0xFF8080FF, "No places yet (the story sets them up: /startstory or /setup).");
        return;
    }
    if (arg.empty()) {
        std::string line;
        for (size_t i = 0; i < places.size(); ++i) {
            const std::string item = std::to_string(i + 1) + " " + places[i].name;
            if (line.size() + item.size() + 3 > 95) vc_->SendClientMessage(player, 0xFFFF00FF, "%s", line.c_str()), line.clear();
            line += (line.empty() ? "" : " | ") + item;
        }
        if (!line.empty()) vc_->SendClientMessage(player, 0xFFFF00FF, "%s", line.c_str());
        vc_->SendClientMessage(player, 0xFFFF00FF, "/warp N or /warp PLACE brings the team there.");
        return;
    }
    const Place* to = nullptr;
    char* end = nullptr;
    const long n = std::strtol(arg.c_str(), &end, 10);
    if (end && *end == 0 && n >= 1 && size_t(n) <= places.size()) to = &places[size_t(n) - 1];
    auto lower = [](std::string s) { for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c))); return s; };
    for (const Place& p : places)
        if (!to && lower(p.name).find(lower(arg)) != std::string::npos) to = &p;
    if (!to) {
        vc_->SendClientMessage(player, 0xFF8080FF, "No place '%s'. /warp lists them.", arg.c_str());
        return;
    }
    int i = 0;
    for (int32_t p : players()) {
        const float a = float(i++) * 1.2f, x = to->x + (i > 1 ? 2.0f * std::cos(a) : 0.0f), y = to->y + (i > 1 ? 2.0f * std::sin(a) : 0.0f);
        if (to->z > -50.0f) vc_->SetPlayerPosition(p, x, y, to->z + PED_BASE);
        else tp_ground(p, x, y);   // a blip without its height
    }
    log("[coop] player %d warped the team to %s (%.1f, %.1f, %.1f)", player, to->name.c_str(), to->x, to->y, to->z);
    vc_->SendClientMessage(-1, 0xFFFF00FF, "Team warped to %s.", to->name.c_str());
}

void World::debug_team(int32_t player) {
    const int32_t L = leader();
    float lx = 0, ly = 0, lz = 0;
    const bool has_leader = pos_of(L, lx, ly, lz);
    for (uint32_t p = 0, n = vc_->GetMaxPlayers(); p < n; ++p) {
        if (!vc_->IsPlayerConnected(int32_t(p))) continue;
        char nick[64] = {}, where[48] = "not spawned";
        vc_->GetPlayerName(int32_t(p), nick, sizeof nick);
        float x, y, z;
        if (vc_->IsPlayerSpawned(int32_t(p)) && pos_of(int32_t(p), x, y, z)) {
            if (int32_t(p) == L) std::snprintf(where, sizeof where, "leader");
            else if (has_leader) std::snprintf(where, sizeof where, "%.0f u from leader", std::hypot(x - lx, y - ly));
        }
        const int32_t v = in_car(int32_t(p)) ? vc_->GetPlayerVehicleId(int32_t(p)) : -1;
        char car[24] = "on foot";
        if (v >= 0) std::snprintf(car, sizeof car, "car model %d", vc_->GetVehicleModel(v));
        vc_->SendClientMessage(player, 0xFFFF00FF, "%u %.24s: hp %.0f ar %.0f, %s, %s, %s", p, nick, vc_->GetPlayerHealth(int32_t(p)),
                               vc_->GetPlayerArmour(int32_t(p)), where, car,
                               coop_clients && coop_clients->count(int32_t(p)) ? "coop" : "no coop");
    }
}

// /tp X Y: the player goes to (x, y) at z 20, where GTA holds a ped still until
// the collision is loaded; 1.5 s later his own client finds the ground there
// (GET_GROUND_Z_FOR_3D_COORD from z 1000) and he is put on it.
void World::tp_ground(int32_t player, float x, float y) {
    if (!coop_clients || !coop_clients->count(player)) {
        vc_->SendClientMessage(player, 0xFF8080FF, "Finding the ground needs the coop client: give a z too.");
        return;
    }
    vc_->SetPlayerPosition(player, x, y, 20.0f);
    later(1500, [this, player, x, y] {
        if (!vc_->IsPlayerConnected(player)) return;
        const uint32_t request = ++next_request_;
        std::string msg;
        put(msg, request), put(msg, uint16_t(0x02CE));
        msg += char(4);
        for (float v : {x, y, 1000.0f}) msg += char(coop_protocol::ARG_VALUE), put(msg, v);
        msg += char(coop_protocol::ARG_OUT);
        put(msg, uint32_t(0));   // not a script variable
        replies_[request] = {player, [this, player, x, y](const std::vector<int32_t>& out) {
            float z = 0;
            if (!out.empty()) std::memcpy(&z, &out[0], 4);
            if (z == 0.0f) {   // nothing found (no collision): stay at 20
                vc_->SendClientMessage(player, 0xFF8080FF, "No ground found under (%.1f, %.1f).", x, y);
                return;
            }
            vc_->SetPlayerPosition(player, x, y, z + PED_BASE);
            log("[coop] player %d teleported to (%.1f, %.1f, %.1f) on the ground", player, x, y, z);
        }};
        send_client(player, coop_protocol::EXEC, msg);
    });
}

// /anim NAME|GROUP ID: the player plays a ped animation (VC:MP syncs it). A
// group outside ped.ifp is REQUEST_ANIMATION'd on every coop client first
// (VC:MP only plays loaded ones) and played a second later.
// IDs: reference/animations_vc.txt.
namespace {
struct Anim { const char* name; int32_t group, id; const char* ifp; };
const Anim ANIMS[] = {
    {"handsup", 0, 161, nullptr}, {"cower", 0, 162, nullptr}, {"finger", 0, 163, nullptr}, {"phone", 0, 166, nullptr},
    {"sit", 0, 167, nullptr}, {"atm", 0, 171, nullptr}, {"scratch", 0, 152, nullptr}, {"tired", 0, 9, nullptr},
    {"chat", 0, 11, nullptr}, {"taxi", 0, 12, nullptr}, {"duck", 0, 157, nullptr}, {"dive", 0, 151, nullptr},
    {"faint", 0, 147, nullptr}, {"dead", 0, 17, nullptr}, {"drown", 0, 156, nullptr}, {"getup", 0, 137, nullptr},
    {"kick", 0, 50, nullptr}, {"roundhouse", 0, 54, nullptr}, {"headbutt", 0, 49, nullptr}, {"bomber", 0, 62, nullptr},
    {"stomp", 0, 65, nullptr}, {"cpr", 24, 214, "medic"}, {"sunbathe", 25, 210, "sunbathe"}, {"stretch", 26, 215, "playidles"},
    {"watch", 26, 216, "playidles"}, {"shoulders", 26, 217, "playidles"}, {"legs", 26, 218, "playidles"},
    {"angry", 27, 219, "riot"}, {"chant", 27, 221, "riot"}, {"punches", 27, 222, "riot"}, {"shout", 27, 223, "riot"},
    {"fuku", 27, 225, "riot"}, {"dance", 28, 226, "strip"}, {"dance2", 28, 227, "strip"}, {"dance3", 28, 229, "strip"},
    {"lance", 29, 210, "lance"},
};
// /sound NAME|ID: a game sound at the player, heard by everyone near. IDs: reference/sounds.txt.
struct Sound { const char* name; int32_t id; };
const Sound SOUNDS[] = {
    {"horn", 0}, {"siren", 27}, {"ambulance", 29}, {"whoopee", 31}, {"carboom", 47}, {"boom", 48}, {"pistol", 50},
    {"shotgun", 66}, {"minigun", 82}, {"glass", 146}, {"phone", 267}, {"splash", 324}, {"squish", 325}, {"beep", 334},
    {"hydraulics", 336}, {"keepy", 339}, {"degenatron", 340}, {"chainsaw", 419}, {"ding", 465}, {"alarm", 470},
    {"snore", 471}, {"scream", 2914}, {"yell", 3013}, {"grunt", 3048}, {"tommy", 8694},
};
template <class T, size_t N>
void send_names(PluginFuncs* vc, int32_t player, const T (&list)[N], const char* title) {
    std::string line = title;
    for (const T& e : list) {
        if (line.size() + std::strlen(e.name) + 1 > 95) vc->SendClientMessage(player, 0xFFFF00FF, "%s", line.c_str()), line.clear();
        line += (line.empty() ? "" : " ") + std::string(e.name);
    }
    vc->SendClientMessage(player, 0xFFFF00FF, "%s", line.c_str());
}
}  // namespace

void World::debug_anim(int32_t player, const std::string& a, const std::string& b) {
    if (a.empty() || a == "list") {
        if (a.empty()) vc_->SendClientMessage(player, 0xFFFF00FF, "Usage: /anim NAME, /anim GROUP ID, /anim list");
        else send_names(vc_, player, ANIMS, "Anims:");
        return;
    }
    int32_t group = -1, id = -1;
    const char* ifp = nullptr;
    for (const Anim& e : ANIMS)
        if (a == e.name) group = e.group, id = e.id, ifp = e.ifp;
    if (group < 0 && !b.empty()) group = std::atoi(a.c_str()), id = std::atoi(b.c_str());
    if (group < 0 || id < 0) {
        vc_->SendClientMessage(player, 0xFF8080FF, "No anim '%s'. /anim list shows the names; or /anim GROUP ID.", a.c_str());
        return;
    }
    static const char* const IFP[] = {nullptr, nullptr, nullptr, nullptr, "bikev", "bikeh", "biked", nullptr, nullptr, "knife",
        nullptr, nullptr, nullptr, "python", nullptr, "shotgun", "buddy", "tec", "uzi", "rifle", "m60", "sniper", "grenade",
        "flame", "medic", "sunbathe", "playidles", "riot", "strip", "lance"};
    if (!ifp && group >= 0 && group < int32_t(std::size(IFP))) ifp = IFP[group];
    if (!ifp) {
        vc_->SetPlayerAnimation(player, group, id);
        return;
    }
    std::string msg;
    put(msg, uint32_t(0)), put(msg, uint16_t(0x04ED));   // REQUEST_ANIMATION ifp
    msg += char(1), msg += char(coop_protocol::ARG_TEXT);
    char text[8] = {};
    std::strncpy(text, ifp, 7);
    msg.append(text, 8);
    send_all(coop_protocol::EXEC, msg);
    later(1000, [this, player, group, id] {
        if (vc_->IsPlayerSpawned(player)) vc_->SetPlayerAnimation(player, group, id);
    });
}

void World::debug_sound(int32_t player, const std::string& a) {
    if (a.empty() || a == "list") {
        if (a.empty()) vc_->SendClientMessage(player, 0xFFFF00FF, "Usage: /sound NAME, /sound ID, /sound list");
        else send_names(vc_, player, SOUNDS, "Sounds:");
        return;
    }
    int32_t id = -1;
    for (const Sound& e : SOUNDS)
        if (a == e.name) id = e.id;
    char* end = nullptr;
    if (id < 0) {
        const long n = std::strtol(a.c_str(), &end, 10);
        if (end && *end == 0 && n >= 0) id = int32_t(n);
    }
    float x, y, z;
    if (id < 0) {
        vc_->SendClientMessage(player, 0xFF8080FF, "No sound '%s'. /sound list shows the names; or /sound ID.", a.c_str());
    } else if (pos_of(player, x, y, z)) {
        vc_->PlaySound(vc_->GetPlayerWorld(player), id, x, y, z);
    }
}

// /rampage N: the leader onto rampage N's skull (the script's handles &5616 +
// 4 N, done flags &5756 + 4 N; docs/RAMPAGES_RESEARCH.md 1.1).
void World::debug_rampage(int32_t player, int32_t n) {
    scm::Thread globals;
    auto global = [&](int32_t offset) { return vm_.get_int(globals, scm::Arg{scm::GLOBAL_VAR, offset}); };
    auto it = n >= 0 && n < 35 ? pickups_.find(global(5616 + 4 * n)) : pickups_.end();
    if (n < 0 || n > 34) {
        vc_->SendClientMessage(player, 0xFF8080FF, "Usage: /rampage 0-34");
    } else if (global(5756 + 4 * n)) {
        vc_->SendClientMessage(player, 0xFF8080FF, "Rampage %d is passed already.", n);
    } else if (it == pickups_.end() || it->second.model != MI_PICKUP_KILLFRENZY) {
        vc_->SendClientMessage(player, 0xFF8080FF, "Rampage %d has no skull now (story not started?).", n);
    } else if (on_mission() || frenzy_on_) {
        vc_->SendClientMessage(player, 0xFF8080FF, "Not while a mission or rampage runs.");
    } else {
        vc_->RemovePlayerFromVehicle(player);
        vc_->SetPlayerPosition(player, it->second.x, it->second.y, it->second.z + PED_BASE);
        log("[coop] debug: player %d to rampage %d's skull", player, n);
    }
}

// Ammu-Nation and Tooled Up (AMMU1-3, HARD1-3): what is bought is the buyer's,
// paid with his own money (2026-09-29, design rule). Only the leader can shop
// for now (docs/SHOPS_RESEARCH.md §5).
bool World::shop_thread(const scm::Thread& t) { return t.name.rfind("ammu", 0) == 0 || t.name.rfind("hard", 0) == 0; }

// Only the leader starts and progresses missions (2026-09-28, design rule); the
// role moves with /leader.
bool World::any_player(const scm::Thread&, const std::function<bool(int32_t)>& test) {
    const int32_t l = leader();
    return l >= 0 && test(l);
}

// ---- helpers --------------------------------------------------------------

int32_t World::model(int32_t m) const {
    if (m >= 0) return m;
    return -m < int32_t(models_.size()) ? models_[-m] : -1;
}

int32_t World::vehicle(int32_t h) const {
    auto a = vehicle_alias_.find(h);
    int32_t id = a != vehicle_alias_.end() ? a->second : h - VEHICLE_BASE;
    return h > VEHICLE_BASE && h < OBJECT_BASE && !wrecked_cars_.count(id) && vc_->CheckEntityExists(vcmpEntityPoolVehicle, id)
               ? id
               : -1;
}

int32_t World::vehicle_handle(int32_t id) const {
    for (const auto& [h, v] : vehicle_alias_)
        if (v == id) return h;
    return VEHICLE_BASE + id;
}

int32_t World::object(int32_t h) const {
    if (h < OBJECT_BASE || h >= PICKUP_BASE) return -1;   // object id 0 exists (measured): its handle is OBJECT_BASE
    auto a = object_alias_.find(h);
    return a != object_alias_.end() ? a->second : h - OBJECT_BASE;
}

// The handle of a new server entity: base + id, unless a loaded entity (M6)
// holds that key under another id; then a key from the alias range
// base + 0x4000.., which no server id reaches.
int32_t World::new_handle(std::map<int32_t, int32_t>& alias, int32_t base, int32_t id) {
    // A handle aliased to this id (the old one of a deleted entity) no longer names it.
    std::erase_if(alias, [&](const auto& e) { return e.second == id; });
    if (!alias.count(base + id)) return base + id;
    int32_t h = base + 0x4000;
    while (alias.count(h)) ++h;
    alias[h] = id;
    return h;
}

void World::on_vehicle_explode(int32_t v) {
    if (script_cars_.count(v)) exploded_cars_.insert(v);
}

// Stand-in cars (coop_protocol STANDIN_STATE): the leader's client drives a
// local copy of a far-away story car; the server vehicle waits in a hidden
// world (so it never streams in beside the copy), follows the copy's position
// for the server's own queries, and is wrecked when the copy is.
void World::on_standin_state(int32_t player, const uint8_t* p, size_t n) {
    if (player != leader() || n < 1 || n != 1 + p[0] * 15u) return;
    for (int i = 0; i < p[0]; ++i) {
        const uint8_t* e = p + 1 + i * 15;
        const int32_t v = e[0] | e[1] << 8;
        float xyz[3];
        std::memcpy(xyz, e + 2, 12);
        if (!vc_->CheckEntityExists(vcmpEntityPoolVehicle, v)) continue;
        if (e[14] & 2) {   // the real car streamed in there and took over
            if (standins_.erase(v)) vc_->SetVehicleWorld(v, WORLD_ID);
            log("[coop] vehicle %d: player %d's stand-in handed over to it", v, player);
            continue;
        }
        if (standins_.insert(v).second) log("[coop] vehicle %d is a stand-in on player %d's client: hidden here, following it", v, player);
        // Hidden while the leader is far (it would stand empty on other screens);
        // shown 3 u above the stand-in once he is near, so VC:MP streams it to him
        // and his client swaps it in (2026-09-28: LAWYER2's Infernus never came back).
        float lx, ly, lz;
        const bool near = pos_of(player, lx, ly, lz) && std::hypot(lx - xyz[0], ly - xyz[1]) < 120.0f;
        const int32_t world = near ? WORLD_ID : HIDDEN_PICKUP_WORLD;
        if (vc_->GetVehicleWorld(v) != world) vc_->SetVehicleWorld(v, world);
        xyz[2] += near ? 3.0f : 0.0f;
        if (e[14] & 1) {
            standins_.erase(v);
            wrecked_cars_.insert(v);
            script_cars_.erase(v), mission_cars_.erase(v), unneeded_cars_.erase(v), exploded_cars_.erase(v);
            vc_->DeleteVehicle(v);
            log("[coop] stand-in of vehicle %d wrecked or gone: deleted, IS_CAR_DEAD true", v);
        } else if (std::isfinite(xyz[0]) && std::isfinite(xyz[1]) && std::isfinite(xyz[2])) {
            vc_->SetVehiclePosition(v, xyz[0], xyz[1], xyz[2], 0);
        }
    }
}

void World::drop_standin(int32_t v) {
    if (!standins_.erase(v)) return;
    std::string id(2, char(0));
    id[0] = char(v), id[1] = char(v >> 8);
    send_all(coop_protocol::STANDIN_DROP, id);
}

void World::on_vehicle_respawn(int32_t v) {
    if (!exploded_cars_.erase(v) || !script_cars_.erase(v)) return;
    wrecked_cars_.insert(v);
    mission_cars_.erase(v), unneeded_cars_.erase(v);
    vc_->DeleteVehicle(v);
    log("[coop] script car %d exploded: deleted at its respawn, IS_CAR_DEAD stays true", v);
}

// VC:MP reports shots at objects whose shot report is on (HAS_OBJECT_BEEN_DAMAGED
// turns it on at its first ask). ponytail: bullets only; explosions and rams
// never reach the server, those would need the client's CObject damage.
void World::on_object_shot(int32_t o) {
    if (shot_reported_.count(o)) shot_objects_.insert(o);
}

// GetUp().z of the car's matrix: 1 - 2(x^2 + y^2) of its rotation quaternion,
// the same for either quaternion sign convention. `still` adds the game's
// CUpsideDownCarCheck speed limits (move 0.01, turn 0.02 per frame).
bool World::car_upside_down(int32_t v, bool still) {
    float qx, qy, qz, qw;
    if (v < 0 || vc_->GetVehicleRotation(v, &qx, &qy, &qz, &qw) != vcmpErrorNone) return false;
    if (1.0f - 2.0f * (qx * qx + qy * qy) > -0.97f) return false;
    if (!still) return true;
    float sx, sy, sz, tx, ty, tz;
    vc_->GetVehicleSpeed(v, &sx, &sy, &sz, 0);
    vc_->GetVehicleTurnSpeed(v, &tx, &ty, &tz, 0);
    return sx * sx + sy * sy + sz * sz < 0.01f * 0.01f && tx * tx + ty * ty + tz * tz < 0.02f * 0.02f;
}

// Per frame: the stuck and upside-down car checks, and the script's onscreen
// clocks, which the game itself counts (the script only reads the variable).
void World::update_car_checks(uint32_t dt) {
    for (auto& [h, c] : stuck_checks_) {   // CStuckCarCheck::Process
        if (now_ <= c.last + c.time) continue;
        float x, y, z;
        const int32_t v = vehicle(h);
        if (v < 0 || vc_->GetVehiclePosition(v, &x, &y, &z) != vcmpErrorNone) continue;
        c.stuck = std::sqrt((x - c.x) * (x - c.x) + (y - c.y) * (y - c.y) + (z - c.z) * (z - c.z)) < c.radius;
        c.x = x, c.y = y, c.z = z, c.last = now_;
    }
    for (auto& [h, ms] : upsidedown_checks_)   // CUpsideDownCarCheck::UpdateTimers
        ms = car_upside_down(vehicle(h), true) ? ms + dt : 0;
    if (clocks_frozen_ || clocks_.empty() || vm_.threads.empty()) return;
    scm::Thread& any = *vm_.threads.front();   // globals only: the thread is not used
    for (auto it = clocks_.begin(); it != clocks_.end();) {   // COnscreenTimerEntry::Process
        scm::Arg var{scm::GLOBAL_VAR, it->offset};
        const int32_t t = vm_.get_int(any, var) + (it->down ? -int32_t(dt) : int32_t(dt));
        if (it->down && t < 0) {   // ran out: the clock goes away, the variable stays 0
            vm_.set_int(any, var, 0);
            it = clocks_.erase(it);
            continue;
        }
        vm_.set_int(any, var, t);
        ++it;
    }
}

// The team shares one wanted level (2026-09-28, TREACHEROUS SWINE: each player
// had his own stars and the mission waited on the leader's). The server owns it
// (docs/WANTED_RESEARCH.md §3): VC:MP's SetPlayerWantedLevel keeps its own
// value and HUD in step, WANTED_LEVEL makes each coop client's game set it
// through CWanted::SetWantedLevel (chaos and the cop limits with it). Each
// game's cops then chase that game's own player.
void World::send_wanted(int32_t to) {
    std::string s;
    s += char(team_wanted_), s += char(max_wanted_), s += char(police_ ? 1 : 0);
    send_client(to, coop_protocol::WANTED_LEVEL, s);
}

void World::set_team_wanted(int32_t level, const char* why) {
    level = std::clamp(level, 0, max_wanted_);
    const bool changed = level != team_wanted_;
    team_wanted_ = level;
    for (int32_t p : players())
        if (vc_->GetPlayerWantedLevel(p) != level) vc_->SetPlayerWantedLevel(p, level);
    if (coop_clients)
        for (int32_t p : *coop_clients) send_wanted(p);
    if (changed && wanted_logged_ < 100 && ++wanted_logged_) log("[coop] team wanted level %d (%s)", level, why);
}

// A client's own game changed its level (a crime, or SP's 1-star decay away
// from the cops). A rise counts for the team; 1 -> 0 is SP's only natural drop;
// any other drop (a death's Reset, VC:MP's raw write losing a race) is put back.
void World::on_wanted_report(int32_t player, int32_t level) {
    if (!police_) return;
    if (level > team_wanted_) set_team_wanted(level, "a crime");
    else if (level == 0 && team_wanted_ == 1) set_team_wanted(0, "the cops lost the team");
    else if (level != team_wanted_) send_wanted(player);
}

void World::set_police(bool on) {
    police_ = on;
    if (coop_clients)
        for (int32_t p : *coop_clients) send_wanted(p);
    log("[coop] police %s", on ? "on" : "off");
}

// Vehicles inside `inside` that SP could delete: not the mission's own, not a
// stand-in, nobody in them. A car generator's car goes back to its spot
// (RespawnVehicle) instead, so the generator keeps it. Returns how many.
int World::clear_cars(const std::function<bool(float, float, float)>& inside) {
    std::set<int32_t> occupied, cargen;
    for (int32_t p : players())
        if (vc_->GetPlayerVehicleId(p) > 0) occupied.insert(vc_->GetPlayerVehicleId(p));
    // SP CanBeDeleted: not with a mission ped inside (2026-09-30, GENERL3: the
    // player's car went with Lance in it and the deal stalled).
    for (const auto& [h, v] : ped_cars_) occupied.insert(v);
    for (const auto& [h, g] : cargens_) cargen.insert(g.vehicle);
    int n = 0;
    for (int32_t v = 0; v < 1000; ++v) {
        float x, y, z;
        if (!vc_->CheckEntityExists(vcmpEntityPoolVehicle, v) || mission_cars_.count(v) || standins_.count(v) || occupied.count(v) ||
            (script_cars_.count(v) && !unneeded_cars_.count(v)))   // a script's car is a mission vehicle in SP
            continue;
        if (vc_->GetVehiclePosition(v, &x, &y, &z) != vcmpErrorNone || !inside(x, y, z)) continue;
        if (cargen.count(v)) {
            // SP deletes it and its generator waits for the player to leave; back at
            // its spot it still blocked the car park (2026-09-29, GENERL3: Lance's car
            // stuck). Hidden in another world until nobody is near (restore_cargens).
            vc_->RespawnVehicle(v);
            vc_->SetVehicleWorld(v, HIDDEN_PICKUP_WORLD);
            cleared_cargens_.insert(v);
        } else {
            vc_->DeleteVehicle(v);
            unneeded_cars_.erase(v), script_cars_.erase(v);
        }
        ++n;
    }
    return n;
}

// Car-generator cars CLEAR_AREA hid come back once no player is within 100 u of
// their spot (SP: the generator makes a new one out of the player's sight).
void World::restore_cargens() {
    if (cleared_cargens_.empty() || now_ - cargens_at_ < 1000) return;
    cargens_at_ = now_;
    for (auto it = cleared_cargens_.begin(); it != cleared_cargens_.end();) {
        const int32_t v = *it;
        float x, y, z;
        if (!vc_->CheckEntityExists(vcmpEntityPoolVehicle, v) || vc_->GetVehiclePosition(v, &x, &y, &z) != vcmpErrorNone) {
            it = cleared_cargens_.erase(it);
            continue;
        }
        bool near = false;
        for (int32_t p : players()) {
            float px, py, pz;
            near |= pos_of(p, px, py, pz) && std::hypot(px - x, py - y) < 100.0f;
        }
        if (near) {
            ++it;
            continue;
        }
        vc_->SetVehicleWorld(v, WORLD_ID);
        it = cleared_cargens_.erase(it);
    }
}

// ONSCREEN twice a second while a clock or counter shows, once more when none does.
void World::send_hud() {
    const bool any = !clocks_.empty() || !counters_.empty();
    if ((!any && !hud_shown_) || now_ - hud_sent_at_ < 500 || vm_.threads.empty()) return;
    hud_sent_at_ = now_, hud_shown_ = any;
    scm::Thread& t = *vm_.threads.front();   // globals only
    std::string out;
    out += char(clocks_frozen_), out += char(clocks_.size() + counters_.size());
    auto item = [&](uint8_t kind, int32_t offset, uint8_t type, const std::string& text) {
        const int32_t value = vm_.get_int(t, scm::Arg{scm::GLOBAL_VAR, offset});
        char label[8] = {};
        std::memcpy(label, text.data(), std::min<size_t>(text.size(), 8));
        out += char(kind), out += char(offset), out += char(offset >> 8);
        out.append(reinterpret_cast<const char*>(&value), 4);
        out += char(type), out.append(label, 8);
    };
    for (const Clock& c : clocks_) item(c.down ? 0 : 1, c.offset, 0, c.text);
    for (const Counter& c : counters_) item(2, c.offset, uint8_t(c.type | c.slot << 4), c.text);   // the NTH slot above the type
    send_all(coop_protocol::ONSCREEN, out);
}

bool World::entity_pos(int32_t h, float& x, float& y, float& z) {
    x = y = z = 0;
    if (h == PLAYER_CHAR) return pos_of(leader(), x, y, z);
    if (int32_t v = vehicle(h); v >= 0) return vc_->GetVehiclePosition(v, &x, &y, &z) == vcmpErrorNone;
    if (int32_t o = object(h); o >= 0) return vc_->GetObjectPosition(o, &x, &y, &z) == vcmpErrorNone;
    if (auto it = pickups_.find(h); it != pickups_.end()) {
        x = it->second.x, y = it->second.y, z = it->second.z;
        return true;
    }
    if (auto it = chars_.find(h); it != chars_.end()) {
        if (it->second.car) return entity_pos(it->second.car, x, y, z);
        x = it->second.x, y = it->second.y, z = it->second.z;
        return true;
    }
    return false;
}

std::string World::text(const scm::Arg& key, int32_t number) const {
    return text(std::string(key.text), number);
}

std::string World::text(const std::string& key, int32_t number) const {
    std::string s = gxt_.get(key);
    if (number != INT32_MIN)
        if (auto p = s.find("~1~"); p != std::string::npos) s.replace(p, 3, std::to_string(number));
    // `~k~~PED_LOCK_TARGET~` asks the game to insert every key bound to the
    // action (CMessages::InsertPlayerControlKeysInString, in place, 256-wchar
    // buffer, no bound). Suspected of overflowing the help box in LAWYER2
    // (GUN_2A has two); send a plain label instead: "~k~~PED_LOCK_TARGET~" ->
    // "LOCK TARGET". ponytail: not the player's real key; send the key name
    // from the client if that matters.
    for (size_t p; (p = s.find("~k~~")) != std::string::npos;) {
        const size_t end = s.find('~', p + 4);
        if (end == std::string::npos) break;
        std::string action = s.substr(p + 4, end - p - 4);
        if (action == "PED_ANSWER_PHONE") {   // pad button 4: Y in keys.txt, VC:MP keeps Tab
            s.replace(p, end + 1 - p, "Y");
            continue;
        }
        for (const char* prefix : {"PED_", "VEHICLE_", "GO_", "CAMERA_"})
            if (action.rfind(prefix, 0) == 0) action.erase(0, std::strlen(prefix));
        std::replace(action.begin(), action.end(), '_', ' ');
        s.replace(p, end + 1 - p, action);
    }
    return s;
}

// VC:MP cuts a game message at 99 characters (the client log showed GUN_2A
// arriving as "...~h~fir"). A cut inside a `~x~` token leaves a `~` whose
// closing one CFont::ParseToken then searches for past the string's end,
// overrunning the font buffer (the LAWYER2 crash, RESEARCH §9.9). Over-long
// texts lose their colour tokens first; a cut that still falls inside a token
// drops the unclosed part.
void World::message(int type, const std::string& text, int32_t player) {
    constexpr size_t VCMP_MESSAGE_MAX = 99;
    std::string s = text;
    if (s.size() > VCMP_MESSAGE_MAX) {
        for (size_t p = 0; (p = s.find('~', p)) != std::string::npos;) {
            if (p + 2 < s.size() && s[p + 2] == '~' && s[p + 1] != 'n') s.erase(p, 3);
            else ++p;
        }
    }
    if (s.size() > VCMP_MESSAGE_MAX) {
        s.resize(VCMP_MESSAGE_MAX);
        if (std::count(s.begin(), s.end(), '~') % 2) s.resize(s.rfind('~'));
    }
    vc_->SendGameMessage(player, type, "%s", s.c_str());
    if (player == -1 && type == MSG_SUBTITLE) last_subtitle_ = s;
    if (player == -1 && type == MSG_HELP) last_help_ = s;
}

// Only contact-point blips get a ground marker, and only off-mission: the game's
// CRadar::DrawBlips (the switch on blip type) calls C3dMarkers::PlaceMarkerSet
// for BLIP_CONTACT_POINT alone, guarded by !CTheScripts::IsPlayerOnAMission(),
// with radius 2.0; BLIP_COORD falls straight through with no 3D marker at all,
// radar icon only. A coop client draws our stand-in cylinder itself (MARKERS,
// send_markers below): isSphere 0 is VC:MP's disc+beam checkpoint, the nearest
// match for players without one (1 is a floating ball, which single player
// never draws here) -- DRAW_SPHERE/MARKERTYPE_CYLINDER with SPHERE_MARKER
// colours, not the game's own type-4 contact-point marker, so colour and
// shape are a close stand-in, not exact. Entity blips (car/char/object/
// pickup) need none: the entity itself is already visible in the world.
constexpr float BLIP_MARKER_RADIUS = 2.0f;

// The engine's 3D marker table (C3dMarkers) has exactly 32 slots, and
// PlaceMarkerSet/DRAW_SPHERE places 3 concentric rings per marker (3 slots
// each) -- floor(32/3) = 10, not 16. Past this, PlaceMarker silently returns
// null and the marker never draws, so a bigger cap starves later markers in
// the list. Must match MAX_MARKERS in the client.
constexpr int MAX_MARKERS = 10;

// MARKERS: every ground cylinder the story wants -- script spheres and
// contact-point blips -- as one list. Script spheres go first: if the 10-slot
// cap is ever hit, it is the ambient blips at the end that get dropped, not
// the mission markers the story depends on. A coop client redraws the whole
// list every frame, so it goes out whenever it changes, and twice a second
// otherwise in case a client joined or missed one.
void World::send_markers() {
    if (!markers_logged_) {
        markers_logged_ = true;
        log("[coop] send_markers: running");
    }

    std::string payload(1, char(0));
    int n = 0;
    auto add = [&](float x, float y, float z, float r) {
        if (n++ >= MAX_MARKERS) return;
        put(payload, x), put(payload, y), put(payload, z), put(payload, r);
    };
    int cnt_blips = 0, cnt_script_spheres = 0, cnt_spheres = 0;
    for (const auto& [h, s] : script_spheres_) add(s.x, s.y, s.z, s.radius), ++cnt_script_spheres;
    for (const auto& [k, s] : spheres_) add(s.x, s.y, s.z, s.radius), ++cnt_spheres;   // LOCATE with the draw flag
    if (!vm_.mission_running)
        for (const auto& [h, b] : blips_)
            if (b.kind == 0 && b.contact && (b.display & 1)) add(b.x, b.y, b.z, BLIP_MARKER_RADIUS), ++cnt_blips;
    payload[0] = char(n > MAX_MARKERS ? MAX_MARKERS : n);

    if (const std::array<int, 4> counts{n, cnt_blips, cnt_script_spheres, cnt_spheres}; counts != markers_counts_) {
        markers_counts_ = counts;
        log("[coop] send_markers: total=%d sent=%d blips=%d script_spheres=%d spheres=%d capped=%d mission=%d", n,
            int(uint8_t(payload[0])), cnt_blips, cnt_script_spheres, cnt_spheres, n > MAX_MARKERS ? 1 : 0,
            vm_.mission_running ? 1 : 0);   // mission=1 suppresses contact-point blips, as stock VC does
    }

    if (payload == markers_sent_ && now_ - markers_at_ < 500) return;
    markers_sent_ = payload, markers_at_ = now_;
    send_all(coop_protocol::MARKERS, payload);
}

// A coop client draws the real cylinder marker itself (MARKERS); the VC:MP
// checkpoint is only there for players without one.
bool World::needs_checkpoint() {
    for (int32_t p : players())
        if (!coop_clients || !coop_clients->count(p)) return true;
    return false;
}

void World::show_blip(Blip& b) {
    if (b.index >= 0) vc_->DestroyCoordBlip(b.index);
    b.index = -1;
    if (b.checkpoint >= 0) vc_->DeleteCheckPoint(b.checkpoint);
    b.checkpoint = -1;
    if (b.kind != 0 && !entity_pos(b.target, b.x, b.y, b.z)) return;
    uint32_t colour = BLIP_COLOURS[std::clamp(b.colour, 0, 6)];
    if ((b.display & 2) && (!b.short_range || blip_near_player(b)))
        b.index = vc_->CreateCoordBlip(-1, WORLD_ID, b.x, b.y, b.z, b.scale, colour, b.sprite);
    if (b.kind != 0) return;
    // The cylinder marker goes to coop clients in the MARKERS list (send_markers,
    // from frame()).
    if (needs_checkpoint() && (b.display & 1))
        b.checkpoint = vc_->CreateCheckPoint(-1, WORLD_ID, 0, b.x, b.y, b.z, uint8_t(colour >> 24),
                                              uint8_t(colour >> 16), uint8_t(colour >> 8), 120, BLIP_MARKER_RADIUS);
}

// The game draws a short-range blip (the shops) only inside the radar circle
// [SP CRadar::DrawBlips: m_bShortRange and dist > 1 is skipped], and the
// on-foot radar reaches RADAR_MIN_RANGE, 120 units. VC:MP blips are global, so
// it shows while any player is that close. ponytail: fixed 120 (the game widens
// the radar to 350 with speed), and not on the pause map as the game does.
bool World::blip_near_player(const Blip& b) {
    for (int32_t p : players()) {
        float x, y, z;
        if (pos_of(p, x, y, z) && (x - b.x) * (x - b.x) + (y - b.y) * (y - b.y) <= 120.0f * 120.0f) return true;
    }
    return false;
}

// LOCATE_* with the draw flag: a marker that lives while the script keeps
// asking. [the game draws it for the frame of the call] isSphere 0: SP draws
// this as the same MARKERTYPE_CYLINDER ground marker as blips/ADD_SPHERE, not a
// floating ball.
void World::draw_sphere(float x, float y, float z, float r) {
    char key[64];
    std::snprintf(key, sizeof key, "%.1f,%.1f,%.1f", x, y, z);
    auto it = spheres_.find(key);
    if (it == spheres_.end()) {
        // The coop clients draw the real cylinder from the MARKERS list; the
        // VC:MP checkpoint is the stand-in for players without the coop client.
        const int32_t cp = needs_checkpoint() ? vc_->CreateCheckPoint(-1, WORLD_ID, 0, x, y, z, 255, 0, 0, 120, r) : -1;
        it = spheres_.emplace(key, Sphere{cp, now_, x, y, z, r}).first;
    }
    it->second.last_seen = now_;
}

// Ped sync heartbeat: 4 Hz on the real clock (not the story clock, so /crowd and
// /ped work before /startstory). Tells each coop client whether it owns the peds.
void World::ped_heartbeat(uint32_t now_ms) {
    real_now_ = now_ms;
    for (auto it = later_.begin(); it != later_.end();) {   // commands' delayed steps (real clock)
        if (now_ms < it->first) {
            ++it;
            continue;
        }
        auto step = std::move(it->second);
        it = later_.erase(it);
        step();
    }
    if (!coop_clients || now_ms - ped_tick_sent_ < 250) return;
    ped_tick_sent_ = now_ms;
    const int32_t L = leader();
    int sent = 0;
    for (int32_t p : players())
        if (coop_clients->count(p)) send_client(p, coop_protocol::PED_TICK, std::string{char(p == L ? 1 : 0), char(L), char(p)}), ++sent;
    if (sent && !ped_tick_logged_) ped_tick_logged_ = true, log("[coop] ped tick going to %d coop client(s), leader %d", sent, L);
}

// ---- garages (docs/GARAGES_RESEARCH.md) -------------------------------------

// SP moves a door 0.035 (open) / 0.04 (close) per 1/50 s step over its
// height, about 4: ~2.3 s / 2 s; a rotating door (half height) 0.015 / 0.02:
// ~2.5 s / 1.9 s. ponytail: one time for all; the clients' doors run on
// their own clock and only need to be done before the script looks.
constexpr uint32_t GARAGE_DOOR_MS = 2500;

bool World::Garage::inside(float x, float y, float z, float margin, float zmargin) const {
    if (std::isnan(zmargin)) zmargin = margin;
    if (z < z1 - zmargin || z > z3 + zmargin) return false;
    const float d1x = x2 - x1, d1y = y2 - y1, d2x = x3 - x1, d2y = y3 - y1;
    const float l1 = std::hypot(d1x, d1y), l2 = std::hypot(d2x, d2y);
    if (l1 <= 0 || l2 <= 0) return false;
    const float a = ((x - x1) * d1x + (y - y1) * d1y) / l1, b = ((x - x1) * d2x + (y - y1) * d2y) / l2;
    return a >= -margin && a <= l1 + margin && b >= -margin && b <= l2 + margin;
}

// Sunshine Autos' lists, SP gaCarsToCollectInCraigsGarages (the same 24
// model ids sit at file offset 0x285008 of the 1.0 exe). Garage types 8, 9,
// 10 and 22 are lists 0..3.
constexpr int32_t COLLECT_CARS[4][6] = {
    {130, 131, 149, 169, 219, 226},   // Landstalker, Idaho, Esperanto, Stallion, Rancher, Blista Compact
    {205, 221, 135, 139, 151, 175},   // Sabre, Virgo, Sentinel, Stretch, Washington, Admiral
    {145, 141, 159, 207, 210, 132},   // Cheetah, Infernus, Banshee, Phoenix, Comet, Stinger
    {142, 164, 187, 215, 153, 178},   // Voodoo, Cuban Hermes, Caddy, Baggage, Mr Whoopee, Pizza Boy
};

int World::collect_list(int32_t type) {
    return type == 8 ? 0 : type == 9 ? 1 : type == 10 ? 2 : type == 22 ? 3 : -1;
}

int World::collect_slot(int list, int32_t model) {   // SP DoesCraigNeedThisCar: a VICE Cheetah (236) counts as a Cheetah
    for (int i = 0; i < 6; ++i)
        if (model == COLLECT_CARS[list][i] || (COLLECT_CARS[list][i] == 145 && model == 236)) return i;
    return -1;
}

// SP MarkThisCarAsCollectedForCraig: $500 a car, $20500 more for the list.
// Rewards go to every player, as the story's do.
void World::collect_car(int list, int32_t model) {
    const int slot = collect_slot(list, model);
    if (slot < 0) return;
    cars_collected_[list] |= 1u << slot;
    const bool all = cars_collected_[list] == 0x3F;
    for (int32_t p : players()) vc_->GivePlayerMoney(p, all ? 500 + 20500 : 500);
    message(MSG_SUBTITLE, text(all ? "GA_14" : "GA_13"));
    log("[coop] import list %d: model %d collected (0x%02X)", list, model, cars_collected_[list]);
}

void World::garage_start(Garage& g) {   // SP AddOne: respray, bomb shops and crusher start open
    g.state = (g.type >= 2 && g.type <= 5) || g.type == 11 ? 1 : 0;
    g.target = 0, g.dirty = true;
}

void World::update_garages() {
    if (now_ - money_sent_ >= 500 && coop_clients) {   // DRIVER_MONEY to passengers, twice a second
        money_sent_ = now_;
        for (int32_t q : *coop_clients) {
            if (!in_car(q) || vc_->GetPlayerInVehicleSlot(q) == 0) continue;
            for (int32_t d : players())
                if (d != q && in_car(d) && vc_->GetPlayerVehicleId(d) == vc_->GetPlayerVehicleId(q) && vc_->GetPlayerInVehicleSlot(d) == 0) {
                    std::string out;
                    put(out, vc_->GetPlayerMoney(d));
                    send_client(q, coop_protocol::DRIVER_MONEY, out);
                }
        }
    }
    struct Near {   // a spawned player, as the garage rules see them
        int32_t id, car;   // car: server vehicle id, -1 on foot
        bool driver;
        float x, y, z;
    };
    std::vector<Near> near;
    for (int32_t p : players()) {
        Near n{p, -1, false, 0, 0, 0};
        if (!pos_of(p, n.x, n.y, n.z)) continue;
        if (in_car(p)) n.car = vc_->GetPlayerVehicleId(p), n.driver = vc_->GetPlayerInVehicleSlot(p) == 0;
        near.push_back(n);
    }
    for (auto& [h, g] : garages_) {
        const uint8_t was = g.state;
        const float cx = (g.x2 + g.x3) / 2, cy = (g.y2 + g.y3) / 2;   // SP GetGarageCenterX/Y
        // SP CalcDistToGarageRectangleSquared: to the axis-aligned bounds.
        const float bx = std::max({g.x1, g.x2, g.x3}), sx = std::min({g.x1, g.x2, g.x3, g.x2 + g.x3 - g.x1});
        const float by = std::max({g.y1, g.y2, g.y3}), sy = std::min({g.y1, g.y2, g.y3, g.y2 + g.y3 - g.y1});
        auto rect_d2 = [&](float x, float y) {
            const float dx = x < sx ? sx - x : x > bx ? x - bx : 0, dy = y < sy ? sy - y : y > by ? y - by : 0;
            return dx * dx + dy * dy;
        };
        const int list = collect_list(g.type);
        const bool hideout = (g.type >= 16 && g.type <= 18) || (g.type >= 24 && g.type <= 32);
        // Collect-cars garages take the car a player drives up in (within 8, as
        // case 0), if the list wants it; a target still that near stays.
        float tx, ty, tz;
        const int32_t old = g.target ? vehicle(g.target) : -1;
        const bool keep = old >= 0 && vc_->GetVehiclePosition(old, &tx, &ty, &tz) == vcmpErrorNone && rect_d2(tx, ty) < 64.0f;
        if (list >= 0 && (g.state == 1 || g.state == 3) && !keep)
            for (const Near& n : near)
                if (n.driver && rect_d2(n.x, n.y) < 64.0f && collect_slot(list, vc_->GetVehicleModel(n.car)) >= 0 &&
                    !(cars_collected_[list] >> collect_slot(list, vc_->GetVehicleModel(n.car)) & 1))
                    g.target = vehicle_handle(n.car);
        const int32_t v = g.target ? vehicle(g.target) : -1;
        float vx = 0, vy = 0, vz = 0;
        if (v >= 0) vc_->GetVehiclePosition(v, &vx, &vy, &vz);
        bool anyone_in_target = false, all_outside = true, all_far = true, target_driven_near = false, anyone_inside = false;
        for (const Near& n : near) {
            anyone_in_target |= v >= 0 && n.car == v;
            if (g.inside(n.x, n.y, n.z, 2.0f)) all_outside = false;   // SP IsEntityEntirelyOutside(player, 2)
            if (g.inside(n.x, n.y, n.z, 0.0f)) anyone_inside = true;   // SP !IsPlayerOutsideGarage
            if (std::hypot(n.x - cx, n.y - cy) <= 30.0f) all_far = false;
            if (v >= 0 && n.car == v && rect_d2(vx, vy) < 64.0f) target_driven_near = true;   // SP GS_FULLYCLOSED: within 8
        }
        // ponytail: the car's centre 1.5 inside the box stands in for the game's
        // "every collision sphere inside" (IsEntityEntirelyInside3D).
        // Shrunk sideways only: height kept, with 1 to spare (2026-09-29: Sunshine
        // Autos is 5.5 high, and a parked car's centre never reached 1.5 above its floor).
        const bool target_inside = v >= 0 && g.inside(vx, vy, vz, -1.5f, 1.0f);
        auto start = [&](uint8_t state, bool with_target = false) {
            g.state = state, g.door_until = now_ + GARAGE_DOOR_MS, g.closing_with_target = with_target;
        };
        auto say = [&](int32_t p, const char* key) {   // SP TriggerMessage, 5 s; ours at most every 5 s
            if (now_ - g.message_at < 5000) return;
            g.message_at = now_;
            message(MSG_SUBTITLE, text(key), p);
        };
        switch (g.state) {
        case 3:   // opening
            if (int32_t(now_ - g.door_until) >= 0) g.state = 1;
            break;
        case 2:   // closing
            if (hideout && anyone_inside) {   // SP: a player inside a hideout opens it again
                start(3);
                break;
            }
            if (int32_t(now_ - g.door_until) < 0) break;
            g.state = 0;
            if ((g.type == 1 || list >= 0) && g.closing_with_target && v >= 0) {   // SP DestroyVehicleAndDriverAndPassengers
                if (list >= 0) collect_car(list, vc_->GetVehicleModel(v));
                log("[coop] garage %d: car %d (model %d) delivered", h, v, vc_->GetVehicleModel(v));
                drop_standin(v), vc_->DeleteVehicle(v), mission_cars_.erase(v), script_cars_.erase(v);
                if (g.type == 1) g.state = 5;
                g.target = 0;
            }
            break;
        case 0:   // closed
            if (g.type == 1 && target_driven_near) start(3);
            if (hideout)   // SP: a player on foot within 2.8, or in a car within 10
                for (const Near& n : near)
                    if (rect_d2(n.x, n.y) < (n.car >= 0 ? 100.0f : 2.8f * 2.8f)) start(3);
            if (list >= 0)   // SP: a driver within 8 of the door (ours: of the box)
                for (const Near& n : near) {
                    if (!n.driver || rect_d2(n.x, n.y) >= 64.0f) continue;
                    const int slot = collect_slot(list, vc_->GetVehicleModel(n.car));
                    if (slot >= 0 && !(cars_collected_[list] >> slot & 1)) {
                        if (script_cars_.count(n.car) && !unneeded_cars_.count(n.car)) say(n.id, "GA_1A");   // a mission vehicle: not so busy...
                        else start(3), g.target = vehicle_handle(n.car);
                    } else if (slot >= 0) {
                        say(n.id, "GA_20");   // we got more of these than we can shift
                    } else {
                        say(n.id, "GA_19");   // we're not interested in that model
                    }
                }
            break;
        case 1:   // open
            if (g.type == 1 && all_far) {
                start(2);
            } else if ((g.type == 1 || g.type == 23 || list >= 0) && target_inside && !anyone_in_target && all_outside) {
                start(2, true);
            } else if (list >= 0) {   // SP: every player over 40 from the centre on an axis
                bool far = true;
                for (const Near& n : near) far &= std::fabs(n.x - cx) > 40.0f || std::fabs(n.y - cy) > 40.0f;
                if (far) start(2), g.target = 0;
            } else if (hideout) {
                // SP: every player beyond 15 in a car or 3.2 on foot, and no car
                // in the doorway. ponytail: "in the doorway" is a car centre just
                // outside the box (within 1.5); a car parked inside does not block
                // (2026-09-29: one did, and the door never closed). No car storage
                // (VC:MP keeps its cars).
                // A blocked doorway is looked at again only after 500 ms (the scan walks every vehicle).
                bool away = true;
                for (const Near& n : near) away &= rect_d2(n.x, n.y) > (n.car >= 0 ? 225.0f : 3.2f * 3.2f);
                if (away && now_ - g.blocked_at < 500) away = false;
                for (int32_t c = 0; away && c < 1000; ++c) {
                    float x, y, z;
                    if (vc_->CheckEntityExists(vcmpEntityPoolVehicle, c) && vc_->GetVehiclePosition(c, &x, &y, &z) == vcmpErrorNone &&
                        g.inside(x, y, z, 1.5f) && !g.inside(x, y, z, 0.0f))
                        away = false, g.blocked_at = now_;
                }
                if (away) start(2);
            }
            break;
        }
        if (g.state != was) {
            log("[coop] garage %d (type %d): state %d -> %d", h, g.type, was, g.state);
            const bool open = g.state == 1 || g.state == 3 || g.state == 4, was_open = was == 1 || was == 3 || was == 4;
            if (open != was_open) g.dirty = true;
        }
    }
    send_garages(-1, false);
}

void World::on_client_hello(int32_t p) { send_garages(p, true), send_wanted(p); }

void World::debug_garages(int32_t player) {
    float x, y, z;
    if (!pos_of(player, x, y, z)) return;
    int n = 0;
    for (const auto& [h, g] : garages_) {
        const float d = std::hypot((g.x2 + g.x3) / 2 - x, (g.y2 + g.y3) / 2 - y);
        if (d > 150.0f) continue;
        ++n;
        vc_->SendClientMessage(player, 0xFFFF00FF, "garage %d: type %d, state %d, %.0f u away", h, g.type, g.state, d);
    }
    if (!n) vc_->SendClientMessage(player, 0xFFFF00FF, "No garage within 150 u (%zu in all).", garages_.size());
    for (int list = 0; list < 4; ++list)
        if (cars_collected_[list]) vc_->SendClientMessage(player, 0xFFFF00FF, "import list %d: 0x%02X", list, cars_collected_[list]);
}

void World::debug_garage_type(int32_t player, int32_t handle, int32_t type) {
    auto it = garages_.find(handle);
    if (it == garages_.end() || type < 1 || type > 32) {
        vc_->SendClientMessage(player, 0xFF8080FF, "Usage: /garage HANDLE TYPE (1..32; /garages lists handles)");
        return;
    }
    it->second.type = type, it->second.state = 0, it->second.dirty = true;
    log("[coop] debug: player %d made garage %d type %d", player, handle, type);
    vc_->SendClientMessage(player, 0xFFFF00FF, "Garage %d is type %d now.", handle, type);
}

// A client's own Pay'n'Spray (type 5 there) resprayed its player's car. The
// game took the money and cleared the stars locally, but VC:MP's money and
// wanted level are the server's, so both happen here [SP CGarage::Update,
// GARAGE_RESPRAY: $100 only with the GA_2 message; CWanted::Suspend].
void World::on_garage_event(int32_t player, const uint8_t* p, size_t n) {
    if (n < 13) return;
    int32_t h, colour[2];
    std::memcpy(&h, p, 4), std::memcpy(colour, p + 5, 8);
    auto it = garages_.find(h);
    if (it == garages_.end() || it->second.type != 5) return;
    if (float x, y, z; !pos_of(player, x, y, z) || !it->second.inside(x, y, z, 5.0f)) {   // a client's claim: he must be there
        log("[coop] garage %d: respray from player %d ignored, not at the garage", h, player);
        return;
    }
    // A passenger's game runs the respray too (SP IsStaticPlayerCarEntirelyInside
    // takes PED_DRIVING, which passengers have): only the driver's counts
    // (2026-09-29: the passenger's game refused it for want of money).
    if (!in_car(player) || vc_->GetPlayerInVehicleSlot(player) != 0) {
        // Its game picked its own colour, often after the driver's reached it
        // (2026-09-29: colours differed): the car's colour again. VC:MP sends a
        // colour only when it changes, hence the step through another one.
        // ponytail: a one-frame flicker on the others; a per-player send if it shows.
        const int32_t v = vc_->GetPlayerVehicleId(player);
        int32_t a = 0, b = 0;
        if (v > 0 && vc_->GetVehicleColour(v, &a, &b) == vcmpErrorNone)
            vc_->SetVehicleColour(v, a == 0 ? 1 : 0, b), vc_->SetVehicleColour(v, a, b);
        log("[coop] garage %d: respray from passenger %d ignored; car %d colours %d %d sent again", h, player, v, a, b);
        return;
    }
    it->second.resprayed = true;
    const bool charge = p[4] && !free_resprays_;
    if (charge) vc_->GivePlayerMoney(player, -100);
    const int32_t before = team_wanted_;   // the driver's own game already shows 0
    if (before > 0) respray_wanted_ = before, respray_at_ = now_;
    if (before > 0 && coop_clients)
        for (int32_t q : *coop_clients) send_client(q, coop_protocol::RESPRAY_STARS, std::string(1, char(before)));
    set_team_wanted(0, "Pay'n'Spray");
    // The repair and colour happened in the driver's game only: VC:MP's own
    // values put them in every game (damage data 0 = no damage).
    const int32_t v = vc_->GetPlayerVehicleId(player);
    if (v > 0) vc_->SetVehicleHealth(v, 1000.0f), vc_->SetVehicleDamageData(v, 0);
    if (v > 0 && colour[0] >= 0 && colour[1] >= 0) vc_->SetVehicleColour(v, colour[0], colour[1]);
    log("[coop] garage %d: player %d resprayed car %d (colours %d %d)%s; wanted level 0 for everyone", h, player, v, colour[0],
        colour[1], charge ? ", $100" : "");
}

// GARAGES (coop_protocol.hpp): every garage to `to`, or the changed ones to
// every coop client (-1).
void World::send_garages(int32_t to, bool all) {
    std::string out(1, '\0');
    uint8_t n = 0;
    for (auto& [h, g] : garages_) {
        if (!all && !g.dirty) continue;
        if (to < 0) g.dirty = false;
        const uint8_t client_type = g.type == 5 ? 5 : 19;   // the rest only move their doors
        const bool open = g.state == 1 || g.state == 3 || g.state == 4;
        put(out, h);
        for (float f : {g.x1, g.y1, g.z1, g.x2, g.y2, g.x3, g.y3, g.z3}) put(out, f);
        out += char(client_type);
        out += char((g.rotating ? 1 : 0) | (g.no_camera ? 2 : 0) | (open ? 4 : 0));
        if (++n == 60) break;   // 38 bytes each; main.scm has 21
    }
    if (!n) return;
    out[0] = char(n);
    if (to >= 0) send_client(to, coop_protocol::GARAGES, out);
    else if (coop_clients)
        for (int32_t p : *coop_clients) send_client(p, coop_protocol::GARAGES, out);
}

void World::frame(uint32_t now_ms) {
    const uint32_t dt = now_ms - now_;
    now_ = now_ms;
    update_garages();
    restore_cargens();
    update_pickups(dt);
    update_car_checks(dt);
    send_hud();
    send_markers();
    for (auto it = spheres_.begin(); it != spheres_.end();)
        if (now_ms - it->second.last_seen > 500) {
            vc_->DeleteCheckPoint(it->second.checkpoint);
            it = spheres_.erase(it);
        } else {
            ++it;
        }
    // Entity blips follow their entity. ponytail: recreated once a second,
    // move the stock blip in place if the flicker shows.
    if (now_ms - blips_refreshed_ >= 1000) {
        blips_refreshed_ = now_ms;
        // A request whose thread ended (a mission killed) is never answered for it.
        std::erase_if(pending_, [&](const auto& e) {
            return std::none_of(vm_.threads.begin(), vm_.threads.end(), [&](const auto& t) { return t->alive && t->id == e.first; });
        });
        for (auto& [h, b] : blips_)
            if (b.kind != 0) show_blip(b);
            else if (b.short_range && (b.display & 2) && blip_near_player(b) != (b.index >= 0)) {
                if (b.index >= 0) vc_->DestroyCoordBlip(b.index), b.index = -1;
                else b.index = vc_->CreateCoordBlip(-1, WORLD_ID, b.x, b.y, b.z, b.scale,
                                                    BLIP_COLOURS[std::clamp(b.colour, 0, 6)], b.sprite);
            }
        // Whether the VC:MP checkpoint is needed changes when a player joins or
        // leaves, and a coord blip is never refreshed, so it was possible to see
        // both the checkpoint and the client's own cylinder.
        if (!needs_checkpoint()) {
            for (auto& [h, b] : blips_)
                if (b.checkpoint >= 0) vc_->DeleteCheckPoint(b.checkpoint), b.checkpoint = -1;
            for (auto& [h, s] : script_spheres_)
                if (s.checkpoint >= 0) vc_->DeleteCheckPoint(s.checkpoint), s.checkpoint = -1;
            for (auto& [k, s] : spheres_)
                if (s.checkpoint >= 0) vc_->DeleteCheckPoint(s.checkpoint), s.checkpoint = -1;
        }

        // Cars the script let go of disappear once nobody is near, as the
        // game's world cleanup does. A car a player drives is theirs to keep.
        auto ps = players();
        for (auto it = unneeded_cars_.begin(); it != unneeded_cars_.end();) {
            int32_t v = *it;
            float x, y, z;
            bool keep = false, gone = !vc_->CheckEntityExists(vcmpEntityPoolVehicle, v) ||
                                     vc_->GetVehiclePosition(v, &x, &y, &z) != vcmpErrorNone;
            for (int32_t p : ps) {
                float px, py, pz;
                // Taken: a random car now (SP), no longer held. Staying in script_cars_
                // made it a held car in every save after, which CLEAR_AREA skipped
                // (2026-09-30, GENERL3 softlock on the player's car).
                if (in_car(p) && vc_->GetPlayerVehicleId(p) == v) gone = true, script_cars_.erase(v);
                else if (!gone && pos_of(p, px, py, pz) && (px - x) * (px - x) + (py - y) * (py - y) < 150.0f * 150.0f)
                    keep = true;
            }
            if (gone) {
                it = unneeded_cars_.erase(it);
            } else if (!keep) {
                vc_->DeleteVehicle(v);
                it = unneeded_cars_.erase(it);
            } else {
                ++it;
            }
        }
    }
}

// CMissionCleanup::Process: what a mission created is let go of. Cars go the
// MARK_CAR_AS_NO_LONGER_NEEDED way (removed once nobody is near). ponytail:
// objects are deleted at once; fade them out of sight like cars if it shows.
void World::mission_cleanup() {
    // Stand-ins are released on the clients (MISSION_CLEANUP); their hidden server vehicles go.
    for (int32_t v : standins_)
        if (vc_->CheckEntityExists(vcmpEntityPoolVehicle, v)) vc_->DeleteVehicle(v), mission_cars_.erase(v), script_cars_.erase(v);
    standins_.clear();
    for (int32_t v : mission_cars_) unneeded_cars_.insert(v);
    for (int32_t o : mission_objects_) vc_->DeleteObject(o);
    send_all(coop_protocol::MISSION_CLEANUP, {});   // client peds
    // A mission that ends (or fails) after MAKE_PLAYER_SAFE_FOR_CUTSCENE /
    // SET_PLAYER_CONTROL 0 leaves the player safe, without a pad and with no HUD:
    // single player has the same commands on the other side of the mission, so
    // give control back to everyone here instead of needing /unstuck.
    exec_all(0x01B4, {0, 1});   // SET_PLAYER_CONTROL 0 1
    exec_all(0x02A3, {0});      // SWITCH_WIDESCREEN 0
    // CMissionCleanup::Process also turns the video/lift cameras off, unfreezes
    // the onscreen clocks and empties the stuck/upside-down car checks.
    exec_all(0x04C7, {0});      // SWITCH_SECURITY_CAMERA 0
    exec_all(0x0507, {0});      // SWITCH_LIFT_CAMERA 0
    // ... and puts the population, the crime sensitivity, the ignore flags and
    // the forced ped type back to their defaults. The journal forgets the
    // mission's values, so a late joiner or a load does not get them back.
    // (CLEAR_ALL_SCRIPT_ROADBLOCKS is not routed to the clients.)
    constexpr int32_t ONE = 0x3F800000;   // 1.0f as its bits, as remote() sends a FLOAT
    exec_all(0x01EB, {ONE});    // SET_CAR_DENSITY_MULTIPLIER 1.0
    exec_all(0x03DE, {ONE});    // SET_PED_DENSITY_MULTIPLIER 1.0
    exec_all(0x03C7, {ONE});    // SET_WANTED_MULTIPLIER 1.0
    exec_all(0x01F7, {0, 0});   // SET_POLICE_IGNORE_PLAYER 0 off
    exec_all(0x03BF, {0, 0});   // SET_EVERYONE_IGNORE_PLAYER 0 off
    exec_all(0x03DF, {-1});     // FORCE_RANDOM_PED_TYPE -1
    std::erase_if(journal_, [](const auto& e) {   // a key starts with its u16 family
        uint16_t f;
        std::memcpy(&f, e.first.data(), 2);
        return f == 0x01EB || f == 0x03DE || f == 0x03C7 || f == 0x01F7 || f == 0x03BF;
    });
    // The clients let go of every ped they made (MISSION_CLEANUP above).
    client_peds_.clear(), ped_cars_.clear(), ped_drops_.clear(), not_loaded_since_.clear();
    clocks_frozen_ = false;
    stuck_checks_.clear(), upsidedown_checks_.clear();
    for (int32_t p : players()) {
        vc_->SetPlayerOption(p, vcmpPlayerOptionControllable, 1);
        vc_->SetPlayerOption(p, vcmpPlayerOptionWidescreen, 0);
    }
    log("[coop] mission cleanup: %zu cars released, %zu objects deleted", mission_cars_.size(), mission_objects_.size());
    mission_cars_.clear();
    mission_objects_.clear();
}

// /restartstory and a load: delete every entity the running story left in the
// world. Walks the VC:MP pools rather than our own lists, so nothing is
// orphaned. The bookkeeping goes with the World, which both callers destroy next.
void World::clear_world() {
    for (int32_t v = 0; v < 1000; ++v)
        if (vc_->CheckEntityExists(vcmpEntityPoolVehicle, v)) vc_->DeleteVehicle(v);
    for (int32_t o = 0; o < 1000; ++o)
        if (vc_->CheckEntityExists(vcmpEntityPoolObject, o)) vc_->DeleteObject(o);
    for (int32_t p = 0; p < 1000; ++p)
        if (vc_->CheckEntityExists(vcmpEntityPoolPickup, p)) vc_->DeletePickup(p);
    for (int32_t c = 0; c < 1000; ++c)
        if (vc_->CheckEntityExists(vcmpEntityPoolCheckPoint, c)) vc_->DeleteCheckPoint(c);
    for (int32_t b = 0; b < 1000; ++b)
        if (vc_->CheckEntityExists(vcmpEntityPoolBlip, b)) vc_->DestroyCoordBlip(b);
}

// ---- M6 saves: WRLD and JRNL blocks (SAVES_RESEARCH §3.2, §6 S2) -------------
//
// WRLD v1: u32 next_handle_, next_path_, packages_; u16 pickup_gen_[0x800];
// str last_mission_; then counted lists (u32 n): missions passed (str),
// pickups, collected pickup handles, blips, car generators, garages, hospital
// and police restarts, script cars, objects (fields in save_state's order).
// str = u8 length + bytes. Dropped, as SP drops them: virtual chars and client
// peds, spheres, pending client commands, mission audio, cutscene and fade.
// JRNL: u32 n, then n x (u16 length + an EXEC body, journal_body_ok).

namespace {
void put_str(std::string& s, const std::string& v) {
    s += char(std::min<size_t>(v.size(), 255));
    s.append(v, 0, std::min<size_t>(v.size(), 255));
}
}  // namespace

void World::save_state(std::string& w, std::string& j) {
    w.clear(), j.clear();
    put(w, uint32_t(next_handle_)), put(w, uint32_t(next_path_)), put(w, uint32_t(packages_));
    for (int32_t g : pickup_gen_) put(w, uint16_t(g));
    put_str(w, last_mission_);
    put(w, uint32_t(missions_passed_.size()));
    for (const std::string& m : missions_passed_) put_str(w, m);
    put(w, uint32_t(pickups_.size()));
    for (const auto& [h, p] : pickups_) {
        put(w, h), put(w, p.type), put(w, p.model), put(w, p.quantity), put(w, p.x), put(w, p.y), put(w, p.z);
        put_str(w, p.label);
        put(w, p.timer), put(w, uint8_t(p.hidden)), put(w, p.revenue), put(w, p.rate);
    }
    put(w, uint32_t(collected_.size()));
    for (int32_t h : collected_) put(w, h);
    put(w, uint32_t(blips_.size()));
    for (const auto& [h, b] : blips_) {
        put(w, h), put(w, int32_t(b.kind)), put(w, uint8_t(b.contact)), put(w, uint8_t(b.short_range)), put(w, b.display);
        put(w, b.target), put(w, b.x), put(w, b.y), put(w, b.z), put(w, b.colour), put(w, b.scale), put(w, b.sprite);
    }
    put(w, uint32_t(cargens_.size()));
    for (const auto& [h, g] : cargens_)
        put(w, h), put(w, g.x), put(w, g.y), put(w, g.z), put(w, g.heading), put(w, g.model), put(w, g.c1), put(w, g.c2),
            put(w, uint8_t(g.vehicle >= 0));
    put(w, uint32_t(garages_.size()));
    for (const auto& [h, g] : garages_)
        put(w, h), put(w, g.x1), put(w, g.y1), put(w, g.z1), put(w, g.x2), put(w, g.y2), put(w, g.x3), put(w, g.y3),
            put(w, g.z3), put(w, g.type | (g.rotating ? 0x100 : 0) | (g.no_camera ? 0x200 : 0));   // door flags above the type byte
    for (const auto* list : {&hospital_restarts_, &police_restarts_}) {
        put(w, uint32_t(list->size()));
        for (const RestartPoint& r : *list) put(w, r.x), put(w, r.y), put(w, r.z), put(w, r.heading);
    }
    // Script cars the story still holds (not let go of, not a mission's), and
    // every object: MAIN's own objects live for the whole game.
    std::string cars;
    uint32_t n = 0;
    for (int32_t v : script_cars_) {
        float x, y, z, rx, ry, rz;
        int32_t c1, c2;
        if (unneeded_cars_.count(v) || mission_cars_.count(v) || vehicle(vehicle_handle(v)) < 0 ||
            vc_->GetVehiclePosition(v, &x, &y, &z) != vcmpErrorNone || vc_->GetVehicleRotationEuler(v, &rx, &ry, &rz) != vcmpErrorNone ||
            vc_->GetVehicleColour(v, &c1, &c2) != vcmpErrorNone)
            continue;
        put(cars, vehicle_handle(v)), put(cars, vc_->GetVehicleModel(v)), put(cars, x), put(cars, y), put(cars, z), put(cars, rz);
        put(cars, c1), put(cars, c2);
        ++n;
    }
    put(w, n), w += cars;
    std::string objects;
    n = 0;
    for (int32_t o = 0; o < 1000; ++o) {
        float x, y, z, rx, ry, rz;
        if (mission_objects_.count(o) || !vc_->CheckEntityExists(vcmpEntityPoolObject, o) ||
            vc_->GetObjectPosition(o, &x, &y, &z) != vcmpErrorNone || vc_->GetObjectRotationEuler(o, &rx, &ry, &rz) != vcmpErrorNone)
            continue;
        int32_t h = OBJECT_BASE + o;
        for (const auto& [ah, id] : object_alias_)
            if (id == o) h = ah;
        put(objects, h), put(objects, vc_->GetObjectModel(o)), put(objects, x), put(objects, y), put(objects, z);
        put(objects, rx), put(objects, ry), put(objects, rz);
        ++n;
    }
    put(w, n), w += objects;
    for (uint32_t bits : cars_collected_) put(w, bits);   // 2026-09-29; older saves end before it

    put(j, uint32_t(journal_.size()));
    for (const auto& [k, body] : journal_) put(j, uint16_t(body.size())), j += body;
}

bool World::load_state(const std::string& wrld, const std::string& jrnl, uint32_t now_ms, std::string& err, bool check_only) {
    Reader r(wrld);
    auto fail = [&](const std::string& m) {
        err = "WRLD: " + m;
        return false;
    };
    auto finite = [](std::initializer_list<float> fs) {
        for (float f : fs)
            if (!std::isfinite(f) || std::fabs(f) > 100000.0f) return false;
        return true;
    };
    auto count = [&](uint32_t max) {   // a list length, bounded before anything is allocated
        uint32_t c = r.get<uint32_t>();
        if (c > max) r.ok = false;
        return r.ok ? c : 0;
    };
    const int32_t next_handle = int32_t(r.get<uint32_t>()), next_path = int32_t(r.get<uint32_t>()),
                  packages = int32_t(r.get<uint32_t>());
    if (next_handle < 1 || next_handle > 0x10000000 || next_path < 0 || packages < 0 || packages > 100)
        return fail("bad counters");
    std::array<int32_t, 0x800> gen{};
    for (int32_t& g : gen)
        if ((g = r.get<uint16_t>()) > 415) return fail("pickup generation out of range");
    const std::string last = r.str();
    std::set<std::string> passed;
    for (uint32_t i = 0, c = count(200); i < c; ++i) passed.insert(r.str());

    std::map<int32_t, Pickup> pickups;
    for (uint32_t i = 0, c = count(0x800); i < c; ++i) {
        const int32_t h = r.get<int32_t>();
        Pickup p;
        p.type = r.get<int32_t>(), p.model = r.get<int32_t>(), p.quantity = r.get<int32_t>();
        p.x = r.get<float>(), p.y = r.get<float>(), p.z = r.get<float>();
        p.label = r.str();
        p.timer = r.get<uint32_t>(), p.hidden = r.get<uint8_t>(), p.revenue = r.get<float>(), p.rate = r.get<int32_t>();
        if (p.type == PICKUP_ASSET_REVENUE) p.revenue = std::min(p.revenue, float(p.quantity));   // as update_pickups caps it
        if (r.ok && (h <= PICKUP_BASE || h >= RECORD_BASE || p.type < 1 || p.type > 18 || p.model < 0 || p.model > 10000 ||
                     p.quantity < 0 || p.quantity > 1000000 || p.rate < 0 || p.rate > 100000 || !(p.revenue >= 0) ||
                     p.label.size() > 8 || !finite({p.x, p.y, p.z, p.revenue}) || !pickups.emplace(h, p).second))
            return fail("bad pickup " + std::to_string(h));
    }
    std::set<int32_t> collected;
    for (uint32_t i = 0, c = count(0x10000); i < c; ++i) collected.insert(r.get<int32_t>());
    std::map<int32_t, Blip> blips;
    for (uint32_t i = 0, c = count(0x1000); i < c; ++i) {
        const int32_t h = r.get<int32_t>();
        Blip b{r.get<int32_t>()};
        b.contact = r.get<uint8_t>(), b.short_range = r.get<uint8_t>(), b.display = r.get<int32_t>(), b.target = r.get<int32_t>();
        b.x = r.get<float>(), b.y = r.get<float>(), b.z = r.get<float>();
        b.colour = r.get<int32_t>(), b.scale = r.get<int32_t>(), b.sprite = r.get<int32_t>();
        if (r.ok && (h < RECORD_BASE || b.kind < 0 || b.kind > 4 || b.scale < 0 || b.scale > 10 || b.sprite < 0 ||
                     b.sprite > 100 || !finite({b.x, b.y, b.z}) || !blips.emplace(h, b).second))
            return fail("bad blip " + std::to_string(h));
    }
    std::map<int32_t, CarGen> cargens;
    std::set<int32_t> spawned;
    for (uint32_t i = 0, c = count(0x1000); i < c; ++i) {
        const int32_t h = r.get<int32_t>();
        CarGen g{r.get<float>(), r.get<float>(), r.get<float>(), r.get<float>(), r.get<int32_t>(), r.get<int32_t>(), r.get<int32_t>()};
        if (r.get<uint8_t>()) spawned.insert(h);
        if (r.ok && (h < RECORD_BASE || g.model < -1 || g.model > 10000 || !finite({g.x, g.y, g.z, g.heading}) ||
                     !cargens.emplace(h, g).second))
            return fail("bad car generator " + std::to_string(h));
    }
    std::map<int32_t, Garage> garages;
    for (uint32_t i = 0, c = count(0x1000); i < c; ++i) {
        const int32_t h = r.get<int32_t>();
        Garage g{r.get<float>(), r.get<float>(), r.get<float>(), r.get<float>(), r.get<float>(), r.get<float>(), r.get<float>(),
                 r.get<float>(), r.get<int32_t>()};
        g.rotating = g.type & 0x100, g.no_camera = g.type & 0x200, g.type &= 0xFF;
        garage_start(g);   // ponytail: door states are not saved; each starts as a new one of its type
        if (r.ok && (h < RECORD_BASE || !finite({g.x1, g.y1, g.z1, g.x2, g.y2, g.x3, g.y3, g.z3}) || !garages.emplace(h, g).second))
            return fail("bad garage " + std::to_string(h));
    }
    std::vector<RestartPoint> restarts[2];
    for (auto& list : restarts)
        for (uint32_t i = 0, c = count(0x100); i < c; ++i) {
            RestartPoint p{r.get<float>(), r.get<float>(), r.get<float>(), r.get<float>()};
            if (r.ok && !finite({p.x, p.y, p.z, p.heading})) return fail("bad restart point");
            list.push_back(p);
        }
    struct Saved {   // a script car or an object
        int32_t handle, model;
        float x, y, z, rx, ry, rz;
        int32_t c1, c2;
    };
    std::vector<Saved> cars, objects;
    for (uint32_t i = 0, c = count(1000); i < c; ++i) {
        Saved s{r.get<int32_t>(), r.get<int32_t>(), r.get<float>(), r.get<float>(), r.get<float>(), 0, 0, r.get<float>(),
                r.get<int32_t>(), r.get<int32_t>()};
        if (r.ok && (s.handle <= VEHICLE_BASE || s.handle >= OBJECT_BASE || s.model < 130 || s.model > 236 ||
                     !finite({s.x, s.y, s.z, s.rz})))
            return fail("bad car " + std::to_string(s.handle));
        cars.push_back(s);
    }
    for (uint32_t i = 0, c = count(1000); i < c; ++i) {
        Saved s{r.get<int32_t>(), r.get<int32_t>(), r.get<float>(), r.get<float>(), r.get<float>(),
                r.get<float>(), r.get<float>(), r.get<float>(), 0, 0};
        if (r.ok && (s.handle < OBJECT_BASE || s.handle >= PICKUP_BASE || s.model < 0 || s.model > 10000 ||
                     !finite({s.x, s.y, s.z, s.rx, s.ry, s.rz})))
            return fail("bad object " + std::to_string(s.handle));
        objects.push_back(s);
    }
    std::array<uint32_t, 4> collected_cars{};   // Sunshine Autos' lists: absent from saves before 2026-09-29
    if (r.ok && r.n - r.at == 16)
        for (uint32_t& bits : collected_cars)
            if ((bits = r.get<uint32_t>()) > 0x3F) return fail("bad import list");
    if (!r.ok || r.at != r.n) return fail(r.ok ? "trailing bytes" : "truncated");

    Reader jr(jrnl);
    std::map<std::string, std::string> journal;
    for (uint32_t i = 0, c = jr.get<uint32_t>(); jr.ok && i < c && i < 0x10000; ++i) {
        const uint16_t len = jr.get<uint16_t>();
        if (!jr.ok || jr.n - jr.at < len) {
            jr.ok = false;
            break;
        }
        std::string body(reinterpret_cast<const char*>(jr.p + jr.at), len);
        jr.at += len;
        std::string jk;
        if (!journal_body_ok(body, &jk)) return err = "JRNL: a command we do not replay", false;
        journal[jk] = body;
    }
    if (!jr.ok || jr.at != jr.n) return err = "JRNL: truncated or trailing bytes", false;
    if (check_only) return true;

    // ---- apply ----
    next_handle_ = next_handle, next_path_ = next_path, packages_ = packages;
    pickup_gen_ = gen;
    last_mission_ = last, missions_passed_ = passed;
    now_ = blips_refreshed_ = now_ms;
    garages_ = garages, hospital_restarts_ = restarts[0], police_restarts_ = restarts[1];
    cars_collected_ = collected_cars;
    journal_ = journal;
    collected_ = collected;

    // Script cars and objects under their old server ids, so the handles in
    // the globals stay valid. [assumed] VC:MP hands out the lowest free id, so
    // ids below a wanted one are taken by throwaway fillers, deleted once all
    // are made. An entity that still gets another id goes to the alias map
    // (logged). Sorted by id; entities in the alias range come last.
    auto recreate = [&](std::vector<Saved>& list, int32_t base, std::map<int32_t, int32_t>& alias, const char* what,
                        const std::function<int32_t(const Saved&)>& create, const std::function<void(int32_t)>& destroy) {
        auto want = [&](const Saved& s) { return s.handle - base < 0x4000 ? s.handle - base : INT32_MAX; };
        std::sort(list.begin(), list.end(), [&](const Saved& a, const Saved& b) { return want(a) < want(b); });
        std::vector<int32_t> fillers;
        int same = 0;
        for (const Saved& s : list) {
            int32_t id = create(s);
            while (id >= 0 && id < want(s) && want(s) != INT32_MAX) fillers.push_back(id), id = create(s);
            if (id < 0) {
                log("[coop] load: could not create %s %d (model %d)", what, s.handle, s.model);
            } else if (id == want(s)) {
                ++same;
            } else {
                alias[s.handle] = id;
                log("[coop] load: %s handle 0x%X got server id %d, not %d: aliased", what, s.handle, id, want(s));
            }
        }
        for (int32_t f : fillers) destroy(f);
        log("[coop] load: %zu %ss, %d under their old id, %zu fillers", list.size(), what, same, fillers.size());
    };
    recreate(
        cars, VEHICLE_BASE, vehicle_alias_, "car",
        [&](const Saved& s) {
            const int32_t id = create_vehicle(s.model, WORLD_ID, s.x, s.y, s.z, s.rz, s.c1, s.c2);
            if (id >= 0) vc_->SetVehicleIdleRespawnTimer(id, 0x7FFFFFFF);
            return id;
        },
        [&](int32_t id) { vc_->DeleteVehicle(id); });
    for (const Saved& s : cars)
        if (int32_t v = vehicle(s.handle); v >= 0) script_cars_.insert(v);
    recreate(
        objects, OBJECT_BASE, object_alias_, "object",
        [&](const Saved& s) {
            const int32_t id = vc_->CreateObject(s.model, WORLD_ID, s.x, s.y, s.z, 255);
            if (id >= 0) vc_->RotateObjectToEuler(id, s.rx, s.ry, s.rz, 0);
            shot_objects_.erase(id), shot_reported_.erase(id);
            return id;
        },
        [&](int32_t id) { vc_->DeleteObject(id); });
    // Car generators: the SWITCH_CAR_GENERATOR vehicle again where it was switched on.
    cargens_ = cargens;
    for (auto& [h, g] : cargens_)
        if (spawned.count(h) && g.model > 0)
            g.vehicle = create_vehicle(g.model, WORLD_ID, g.x, g.y, g.z + vehicle_base_[g.model], g.heading * DEG2RAD, g.c1, g.c2);
    // Pickups keep their handles under whatever server id they get now.
    for (auto& [h, p] : pickups) {
        p.id = vc_->CreatePickup(p.model, p.hidden ? HIDDEN_PICKUP_WORLD : WORLD_ID, p.quantity, p.x, p.y, p.z, 255, 0);
        if (p.id < 0 || p.id > 0x7FF) {
            if (p.id >= 0) vc_->DeletePickup(p.id);
            log("[coop] load: could not create pickup 0x%X (model %d)", h, p.model);
            continue;
        }
        pickups_[h] = p;
    }
    blips_ = blips;   // after the entities, so entity blips find their target
    for (auto& [h, b] : blips_) show_blip(b);
    log("[coop] load: world restored: %zu pickups, %zu blips, %zu car generators (%zu spawned), %zu garages, %zu objects, "
        "%zu cars, %zu journal entries",
        pickups_.size(), blips_.size(), cargens_.size(), spawned.size(), garages_.size(), objects.size(), cars.size(),
        journal_.size());
    return true;
}

void World::replay_journal(int32_t to) {
    for (const auto& [k, body] : journal_) {
        std::string msg;
        put(msg, uint32_t(0));   // request 0: no answer
        if (to >= 0) send_client(to, coop_protocol::EXEC, msg + body);
        else send_all(coop_protocol::EXEC, msg + body);
    }
    if (!journal_.empty()) log("[coop] %zu journal commands replayed to %s", journal_.size(), to >= 0 ? "a joining coop client" : "the coop clients");
}

// ---- pickups ---------------------------------------------------------------
//
// The stock server's own pickup handling (its
// 0x50 claim handler) is not the game's: with isAutomatic set it adds the
// pickup's quantity to health (model 366) or armour (368), clamped at 100, gives
// weapons 259-269 one round and 270-290 `quantity` rounds, adds money (337), and
// never hides anything unless SetPickupAutoTimer was used. So pickups are created
// with isAutomatic 0 and this file does what the game's CPickup::Update does. The
// client claims a pickup (0x50, u32 id) when within 1 unit on foot or 2.5 in a
// car, at most every 2 s, while it has the object.
// A taken pickup waits in HIDDEN_PICKUP_WORLD until it respawns
// (alpha 0 alone left the game's glow drawn).

int32_t World::create_pickup(int32_t model, int32_t type, int32_t quantity, float x, float y, float z,
                             const std::string& label, int32_t rate) {
    int32_t id = vc_->CreatePickup(model, WORLD_ID, quantity, x, y, z, 255, 0);
    if (id < 0 || id > 0x7FF) return 0;
    if (!pickup_gen_[id]) pickup_gen_[id] = 1;
    int32_t h = PICKUP_BASE + (pickup_gen_[id] << 11 | id);
    while (pickups_.count(h))   // a loaded pickup (M6) holds this handle under another id
        pickup_gen_[id] = pickup_gen_[id] % 415 + 1, h = PICKUP_BASE + (pickup_gen_[id] << 11 | id);
    Pickup p;
    p.id = id;
    p.type = type, p.model = model, p.quantity = quantity, p.x = x, p.y = y, p.z = z, p.label = label, p.rate = rate;
    // CPickups::GenerateNewOne: these types vanish on their own if nobody takes them.
    if (type == PICKUP_ONCE_TIMEOUT) p.timer = now_ + 20000;
    else if (type == PICKUP_ONCE_TIMEOUT_SLOW) p.timer = now_ + 120000;
    else if (type == PICKUP_MONEY) p.timer = now_ + 30000;
    pickups_[h] = p;
    collected_.erase(h);   // the server reuses pickup ids: a new pickup must not inherit "collected"
    return h;
}

void World::remove_pickup(int32_t h) {
    auto it = pickups_.find(h);
    if (it == pickups_.end()) return;
    const int32_t id = it->second.id;
    vc_->DeletePickup(id);
    pickups_.erase(it);
    pickup_gen_[id] = pickup_gen_[id] % 415 + 1;
}

// The pickup's front-end sound on the collecting player's coop client
// (PICKUP_SOUND; players without the client hear nothing).
void World::pickup_sound(int32_t player, uint32_t sound, uint32_t param) {
    if (!coop_clients || !coop_clients->count(player)) return;
    std::string payload(8, '\0');
    std::memcpy(payload.data(), &sound, 4);
    std::memcpy(payload.data() + 4, &param, 4);
    send_client(player, coop_protocol::PICKUP_SOUND, payload);
}

// CPickups::GivePlayerGoodiesWithPickUpMI: true if the model is one of the
// non-weapon goodies (and plays its sound).
bool World::pickup_goodies(int32_t model, int32_t player) {
    uint32_t sound = SOUND_PICKUP_BONUS;   // info, bonus, bribe, kill frenzy
    switch (model) {
    case MI_PICKUP_ADRENALINE:
        // ponytail: the game's effect is client-only (CPlayerPed::m_bAdrenalineActive
        // for 20 s: time scale 1/3, fists x20, stamina refilled); no server call does
        // it. Needs the coop client to set the flag (RESEARCH §7).
        sound = SOUND_PICKUP_ADRENALINE;
        break;
    case MI_PICKUP_BODYARMOUR: vc_->SetPlayerArmour(player, 100.0f); sound = SOUND_PICKUP_ARMOUR; break;   // m_nMaxArmour; INCREASE_PLAYER_MAX_ARMOUR is not implemented
    case MI_PICKUP_HEALTH: vc_->SetPlayerHealth(player, 100.0f); sound = SOUND_PICKUP_HEALTH; break;       // m_nMaxHealth, likewise
    case MI_PICKUP_BRIBE: set_team_wanted(team_wanted_ - 1, "a bribe"); break;
    case MI_PICKUP_INFO: case MI_PICKUP_BONUS: case MI_PICKUP_KILLFRENZY: break;
    default: return false;
    }
    pickup_sound(player, sound, 0);
    return true;
}

// CPickup::Update, the "touched" half. Property pickups are handled in
// update_pickups (they need the collect button, not a claim).
void World::on_pickup_picked(int32_t pickup, int32_t player) {
    auto it = std::find_if(pickups_.begin(), pickups_.end(), [&](const auto& e) { return e.second.id == pickup; });
    if (it == pickups_.end() || it->second.hidden) return;   // a claim sent before it was hidden
    const int32_t h = it->first;
    Pickup& p = it->second;
    if (p.model == MI_PICKUP_SAVEGAME) saver_ = player;   // M6: the save goes to this player
    if (in_car(player) && p.model != MI_PICKUP_BRIBE) return;   // on foot only; bribes also from a car
    // CPickup::CanBePickedUp
    if ((p.model == MI_PICKUP_BODYARMOUR && vc_->GetPlayerArmour(player) > 100.0f - 0.2f) ||
        (p.model == MI_PICKUP_HEALTH && vc_->GetPlayerHealth(player) > 100.0f - 0.2f) ||
        (p.model == MI_PICKUP_BRIBE && team_wanted_ == 0) ||
        (p.model == MI_PICKUP_KILLFRENZY && (player != leader() || on_mission() || frenzy_on_)) ||   // the leader starts rampages
        (p.type == PICKUP_ASSET_REVENUE && p.revenue < 10.0f))
        return;
    // ponytail: the game asks for the collect button (PU_CF1) before a weapon
    // replaces a different one in the same slot; here it replaces it at once.
    const int32_t w = weapon_for_model(p.model);
    const bool weapon = w > 0 && w < 37;
    const int32_t q = p.quantity;
    switch (p.type) {
    case PICKUP_IN_SHOP:
        if (vc_->GetPlayerMoney(player) < COST_OF_WEAPON[w]) {
            message(MSG_HELP, text("PU_MONY"), player);
            return;
        }
        vc_->GivePlayerMoney(player, -COST_OF_WEAPON[w]);
        if (!pickup_goodies(p.model, player) && weapon) {
            vc_->GivePlayerWeapon(player, w, AMMO_FOR_WEAPON[w]);
            pickup_sound(player, SOUND_PICKUP_WEAPON_BOUGHT, p.model - MI_GRENADE);
        }
        break;
    case PICKUP_ON_STREET:
    case PICKUP_ON_STREET_SLOW:
        if (!pickup_goodies(p.model, player) && weapon) {
            vc_->GivePlayerWeapon(player, w, q ? q : AMMO_ON_STREET[w]);
            pickup_sound(player, SOUND_PICKUP_WEAPON, p.model - MI_GRENADE);
        }
        // Hidden, back after 30 s (ON_STREET) or 12 min (5 for a bribe), once nobody is near.
        p.timer = now_ + (p.type == PICKUP_ON_STREET ? 30000 : p.model == MI_PICKUP_BRIBE ? 300000 : 720000);
        p.hidden = true;
        vc_->SetPickupWorld(pickup, HIDDEN_PICKUP_WORLD);
        collected_.insert(h);
        log("[coop] pickup %d (model %d, type %d) taken by player %d, back in %u s", pickup, p.model, p.type, player,
            (p.timer - now_) / 1000);
        return;
    case PICKUP_ONCE:
    case PICKUP_ONCE_TIMEOUT:
    case PICKUP_ONCE_TIMEOUT_SLOW:
        if (!pickup_goodies(p.model, player)) {
            if (weapon) vc_->GivePlayerWeapon(player, w, q ? q : AMMO_FOR_WEAPON[w]);
            if (p.model != MI_PICKUP_SAVEGAME) pickup_sound(player, SOUND_PICKUP_WEAPON, p.model - MI_GRENADE);
        }
        break;
    case PICKUP_COLLECTABLE1:
        pickup_sound(player, SOUND_PICKUP_HIDDEN_PACKAGE, 0);
        ++packages_;
        vc_->GivePlayerMoney(player, 100);
        if (packages_ == 100) {
            vc_->GivePlayerMoney(player, 100000);
            message(MSG_SUBTITLE, text("CO_ALL"));
        } else {
            message(MSG_SUBTITLE, "Hidden Package " + std::to_string(packages_) + " of 100");   // CO_ONE, two numbers
        }
        break;
    case PICKUP_MONEY:
        vc_->GivePlayerMoney(player, q);
        pickup_sound(player, SOUND_PICKUP_MONEY, 0);
        break;
    case PICKUP_ASSET_REVENUE:   // stays; not "collected"
        vc_->GivePlayerMoney(player, int32_t(p.revenue));
        pickup_sound(player, SOUND_PICKUP_MONEY, 0);
        p.revenue = 0;
        return;
    default:
        return;
    }
    // Taken for good (CPickup::Remove).
    log("[coop] pickup %d (model %d, type %d, quantity %d) taken by player %d", pickup, p.model, p.type, q, player);
    collected_.insert(h);
    remove_pickup(h);
}

// Once per frame: respawn, expiry, asset revenue, and the property pickups,
// which the game handles on touch plus the collect button (Tab on PC,
// CPad::CollectPickupJustDown = LeftShoulder1, pad button 4 in keys.txt).
void World::update_pickups(uint32_t dt) {
    const auto ps = players();
    auto near = [&](const Pickup& p, float r) {   // any player within r units horizontally
        for (int32_t pl : ps) {
            float x, y, z;
            if (pos_of(pl, x, y, z) && (x - p.x) * (x - p.x) + (y - p.y) * (y - p.y) < r * r) return true;
        }
        return false;
    };
    std::map<int32_t, bool> pressed;   // collect button went down this frame
    for (int32_t pl : ps) {
        const bool held = button_held(pl, 4);
        pressed[pl] = (held && !collect_held_[pl]) || collect_debug_.erase(pl);
        collect_held_[pl] = held;
    }
    const bool away = on_mission();
    for (auto it = pickups_.begin(); it != pickups_.end();) {
        const int32_t h = it->first;
        Pickup& p = it->second;
        ++it;   // remove_pickup below erases the current entry
        // Rampage skulls go while any mission runs (2026-09-29, design rule).
        if (p.model == MI_PICKUP_KILLFRENZY && !p.hidden && p.parked != away) {
            p.parked = away;
            vc_->SetPickupWorld(p.id, away ? HIDDEN_PICKUP_WORLD : WORLD_ID);
        }
        if (p.hidden) {
            if (int32_t(now_ - p.timer) > 0 && !near(p, 10.0f)) {
                p.hidden = false;
                vc_->SetPickupWorld(p.id, WORLD_ID);
                log("[coop] pickup %d (model %d) is back", p.id, p.model);
            }
            continue;
        }
        if (p.timer && int32_t(now_ - p.timer) > 0 &&
            (p.type == PICKUP_ONCE_TIMEOUT || p.type == PICKUP_ONCE_TIMEOUT_SLOW || p.type == PICKUP_MONEY)) {
            remove_pickup(h);
            continue;
        }
        if (p.type == PICKUP_ASSET_REVENUE) {   // m_fRevenue += dt * rate / 1200^2 while nobody is within 10 units
            if (!near(p, 10.0f))
                p.revenue = std::min(p.revenue + float(dt) * float(p.rate) / (1200.0f * 1200.0f), float(p.quantity));
            continue;
        }
        if (p.type != PICKUP_PROPERTY_LOCKED && p.type != PICKUP_PROPERTY_FORSALE) continue;
        for (int32_t pl : ps) {
            float x, y, z;
            const bool touching = pos_of(pl, x, y, z) && !in_car(pl) && std::fabs(z - p.z) < 2.0f &&
                                  (x - p.x) * (x - p.x) + (y - p.y) * (y - p.y) < 1.8f;
            if (!touching) {
                p.touching.erase(pl);
                continue;
            }
            if (p.touching.insert(pl).second)   // the help text, once per visit
                message(MSG_HELP, p.type == PICKUP_PROPERTY_LOCKED ? text(p.label) : text(p.label, p.quantity), pl);
            if (p.type != PICKUP_PROPERTY_FORSALE || !pressed[pl]) continue;
            if (vm_.mission_running) {
                message(MSG_HELP, text("PROP_2"), pl);
            } else if (vc_->GetPlayerMoney(pl) < p.quantity) {
                message(MSG_HELP, text("PROP_1"), pl);
            } else {
                vc_->GivePlayerMoney(pl, -p.quantity);
                log("[coop] player %d bought property pickup %d (%s) for $%d", pl, p.id, p.label.c_str(),
                    p.quantity);
                collected_.insert(h);
                remove_pickup(h);
                break;
            }
        }
    }
}

void World::debug_pickups(int32_t player) {
    float px, py, pz;
    if (!pos_of(player, px, py, pz)) return;
    int n = 0;
    for (const auto& [h, p] : pickups_) {
        const float d = std::sqrt((p.x - px) * (p.x - px) + (p.y - py) * (p.y - py) + (p.z - pz) * (p.z - pz));
        if (d > 30.0f) continue;
        ++n;
        vc_->SendClientMessage(player, 0xFFFF00FF, "pickup %d: model %d type %d qty %d %sat (%.1f, %.1f, %.1f) %.1f u %s",
                               p.id, p.model, p.type, p.quantity, p.hidden ? "HIDDEN " : "", p.x, p.y, p.z, d,
                               p.label.c_str());
    }
    vc_->SendClientMessage(player, 0xFFFF00FF, "%d script pickups within 30 units (%zu in all)", n, pickups_.size());
}

void World::debug_pickup(int32_t player, int32_t model, int32_t type, int32_t quantity, bool here) {
    float x, y, z;
    if (!pos_of(player, x, y, z)) return;
    const float a = vc_->GetPlayerHeading(player), d = here ? 0.0f : 2.0f;   // radians, 0 = north (+y)
    const char* label = type == PICKUP_PROPERTY_FORSALE ? "NBMN_L" : type == PICKUP_PROPERTY_LOCKED ? "PRNT_NO" : "";
    const int32_t h = create_pickup(model, type, quantity, x - d * std::sin(a), y + d * std::cos(a), z, label,
                                    type == PICKUP_ASSET_REVENUE ? 10000 : 0);
    if (auto it = pickups_.find(h); it != pickups_.end())
        vc_->SendClientMessage(player, 0xFFFF00FF, "pickup %d: model %d type %d qty %d at (%.2f, %.2f, %.2f)", it->second.id,
                               model, type, quantity, it->second.x, it->second.y, it->second.z);
}

// ---- commands -------------------------------------------------------------

// Every vehicle the story makes goes through here, so main.cpp can forget a
// server id it had as an ambient car: VC:MP reuses ids, and a stale ambient id
// let SP's removal rule delete ASSIN1's target car (2026-09-26 run).
int32_t World::create_vehicle(int32_t model, int32_t world, float x, float y, float z, float angle, int32_t c1, int32_t c2) {
    const int32_t id = vc_->CreateVehicle(model, world, x, y, z, angle, c1, c2);
    if (id >= 0 && vehicle_created) vehicle_created(id);
    forget_car(id), standins_.erase(id);   // a reused id: no marks left from its last car (a released one would be swept)
    return id;
}

bool World::call(scm::Thread& t, const scm::Instruction& ins) {
    const auto& A = ins.args;
    auto I = [&](size_t i) { return vm_.get_int(t, A[i]); };
    auto F = [&](size_t i) { return vm_.get_float(t, A[i]); };
    auto out_i = [&](size_t i, int32_t v) { vm_.set_int(t, A[i], v); };
    auto out_f = [&](size_t i, float v) { vm_.set_float(t, A[i], v); };
    auto record = [&] { return RECORD_BASE + next_handle_++; };
    int32_t L = leader();

    // An outfit (UNDRESS_CHAR player "PLAYERn"): every client dresses its own player
    // ped, but the others see a player by his VC:MP skin, so the skin follows
    // (2026-09-28: a clothes change showed only on one's own screen). VC:MP skins
    // 107..195 are special models by name (vcmp+0x1078C7: table[skin - 107]
    // at vcmp+0x418E08); the outfits sit at 161..171 ("player".."play11") and 180 ("play12").
    if (ins.opcode == 0x0352 && ins.args.size() >= 2 && ins.args[1].type == scm::TEXT_LABEL && I(0) == PLAYER_CHAR) {
        std::string name = ins.args[1].text;
        for (char& c : name) c = char(std::tolower(uint8_t(c)));
        static const std::map<std::string, int32_t> OUTFITS = {
            {"player", 161}, {"player2", 162}, {"player3", 163}, {"player4", 164}, {"player5", 165}, {"player6", 166},
            {"player7", 167}, {"player8", 168}, {"player9", 169}, {"play10", 170}, {"play11", 171}, {"play12", 180}};
        if (auto o = OUTFITS.find(name); o != OUTFITS.end()) {
            outfit_skin_ = o->second;
            for (int32_t p : players())
                if (is_tommy(p)) vc_->SetPlayerSkin(p, o->second);
            log("[coop] outfit '%s': VC:MP skin %d for every Tommy", name.c_str(), o->second);
        }
    }
    if (bool r; remote(t, ins, r)) return r;
    // Char commands the switch maps to VC:MP's player state (the "(player)"
    // cases) mean nothing for a ped: the clients already ran those on the ped.
    // Without this, GIVE_WEAPON_TO_CHAR on Lance (LAWYER2, 9999 rounds) armed
    // every player (2026-09-26).
    static const std::set<uint16_t> PLAYER_CHAR_CASES = {0x00D9, 0x035F, 0x01B2, 0x01B9, 0x04B8, 0x0470, 0x04DD, 0x04C4};
    if (PLAYER_CHAR_CASES.count(ins.opcode) && I(0) != PLAYER_CHAR) return false;

    switch (ins.opcode) {
    case 0x00D8: if (t.is_mission) mission_cleanup(); return false;   // MISSION_HAS_FINISHED

    // -- player ---------------------------------------------------------------
    case 0x0053: out_i(4, 0); return false;                       // CREATE_PLAYER: player 0
    case 0x01F5: out_i(1, PLAYER_CHAR); return false;             // GET_PLAYER_CHAR
    case 0x0256: return L >= 0;                                   // IS_PLAYER_PLAYING
    case 0x0117: return L >= 0 && vc_->GetPlayerHealth(L) <= 0;   // IS_PLAYER_DEAD
    // SP checks IsPedInControl()||driving (ragdoll/ladder/cutscene control state).
    // ponytail: the server can't see that, so approximate with alive+spawned.
    case 0x03EE: return L >= 0 && vc_->GetPlayerHealth(L) > 0;    // CAN_PLAYER_START_MISSION
    case 0x057B: return respray_minimum() > team_wanted_;         // WANTED_STARS_ARE_FLASHING: a respray's minimum [SP]
    case 0x0241: return false;                                    // IS_PLAYER_IN_REMOTE_MODE: no remote-control vehicles
    case 0x0054: {                                                // GET_PLAYER_COORDINATES
        float x, y, z;
        pos_of(L, x, y, z);
        out_f(1, x), out_f(2, y), out_f(3, z);
        return false;
    }
    case 0x00A1:                                                  // SET_CHAR_COORDINATES
        if (I(0) != PLAYER_CHAR) {
            if (auto it = chars_.find(I(0)); it != chars_.end())
                it->second.x = F(1), it->second.y = F(2), it->second.z = F(3), it->second.car = 0;
            return false;
        }
        [[fallthrough]];   // on scplayer (25 uses: BANKJO1/2/4, COUNT1, BARON5...): the player, so everyone
    case 0x0055: {                                                // SET_PLAYER_COORDINATES: everyone
        float x = F(1), y = F(2), z = F(3);
        if (debug_stay) return false;                               // /startcutscene NAME stay
        if (z <= -100.0f && !ground_z(t, ins, x, y, z)) return false;   // -100 = on the ground (the thread waits)
        int n = 0;
        for (int32_t p : players()) {
            float ox = n ? 1.5f * std::cos(n * 1.2f) : 0, oy = n ? 1.5f * std::sin(n * 1.2f) : 0;
            if (in_car(p) && p == L) {
                int32_t v = vc_->GetPlayerVehicleId(p);
                vc_->SetVehiclePosition(v, x, y, z + vehicle_base_[vc_->GetVehicleModel(v)], 0);
            }
            else vc_->SetPlayerPosition(p, x + ox, y + oy, z + PED_BASE);
            ++n;
        }
        return false;
    }
    case 0x0170: out_f(1, L >= 0 ? vc_->GetPlayerHeading(L) / DEG2RAD : 0); return false;   // GET_PLAYER_HEADING
    case 0x0171:                                                  // SET_PLAYER_HEADING
        for (int32_t p : players()) vc_->SetPlayerHeading(p, F(1) * DEG2RAD);
        return false;
    case 0x0056: case 0x0057: case 0x019C: case 0x019D: {         // IS_PLAYER_IN_AREA_2D/3D/ON_FOOT/IN_CAR
        bool three = ins.opcode != 0x0056;
        float x1 = F(1), y1 = F(2), z1 = three ? F(3) : 0, x2 = F(three ? 4 : 3), y2 = F(three ? 5 : 4),
              z2 = three ? F(6) : 0;
        int mode = ins.opcode == 0x019C ? 1 : ins.opcode == 0x019D ? 2 : 0;
        return any_player(t, [&](int32_t p) {
            float x, y, z;
            if (!pos_of(p, x, y, z) || (mode == 1 && in_car(p)) || (mode == 2 && !in_car(p))) return false;
            return in_box(x, x1, x2) && in_box(y, y1, y2) && (!three || in_box(z, z1, z2));
        });
    }
    case 0x02B3: {                                                 // IS_PLAYER_IN_ANGLED_AREA_3D
        float x1 = F(1), y1 = F(2), z1 = F(3), x2 = F(4), y2 = F(5), z2 = F(6), width = F(7);
        return any_player(t, [&](int32_t p) {
            float x, y, z;
            return pos_of(p, x, y, z) && in_angled_area_3d(x, y, z, x1, y1, z1, x2, y2, z2, width);
        });
    }
    case 0x00E3: case 0x00E4: case 0x00E5: case 0x00E6: case 0x00E7: case 0x00E8:   // LOCATE_*PLAYER*_2D
    case 0x00F5: case 0x00F6: case 0x00F7: case 0x00F8: case 0x00F9: case 0x00FA: { // LOCATE_*PLAYER*_3D
        bool three = ins.opcode >= 0x00F5;
        int mode = ins.opcode - (three ? 0x00F5 : 0x00E3);   // 0 any, 1 foot, 2 car, 3..5 stopped
        float cx = F(1), cy = F(2), cz = three ? F(3) : 0;
        float rx = F(three ? 4 : 3), ry = F(three ? 5 : 4), rz = three ? F(6) : 0;
        if (I(three ? 7 : 5)) {
            float px, py, pz;
            pos_of(L, px, py, pz);
            draw_sphere(cx, cy, three ? cz : pz, std::max(rx, ry));
        }
        // A true answer from a mission thread is logged with both positions: it
        // is what showed that LAWYER1 did not fail, the player really had
        // reached the party. The check runs every frame, so the same area says
        // it at most once every 5 s (it filled the log otherwise).
        const bool hit = any_player(t, [&](int32_t p) {
            float x, y, z;
            if (!pos_of(p, x, y, z)) return false;
            bool car = in_car(p);
            if ((mode % 3 == 1 && car) || (mode % 3 == 2 && !car)) return false;
            if (mode >= 3) {   // stopped: the car's speed in a car [SP CTheScripts::IsPlayerStopped]
                float sx = 1, sy = 0, sz = 0;
                if (car) vc_->GetVehicleSpeed(vc_->GetPlayerVehicleId(p), &sx, &sy, &sz, 0);
                else vc_->GetPlayerSpeed(p, &sx, &sy, &sz);
                if (sx * sx + sy * sy + sz * sz > 0.0001f) return false;
            }
            return std::fabs(x - cx) <= rx && std::fabs(y - cy) <= ry && (!three || std::fabs(z - cz) <= rz);
        });
        uint32_t& logged = locate_logged_[uint64_t(ins.opcode) << 32 | ins.offset];
        if (hit && t.is_mission && (!logged || now_ - logged >= 5000)) {
            logged = now_ ? now_ : 1;
            float px = 0, py = 0, pz = 0;
            pos_of(L, px, py, pz);
            log("[coop] locate %04X true in '%s': player %d at (%.1f, %.1f, %.1f), area (%.1f, %.1f, %.1f) +- (%.1f, %.1f, %.1f)",
                ins.opcode, t.name.c_str(), L, px, py, pz, cx, cy, cz, rx, ry, rz);
        }
        return hit;
    }
    case 0x0121: case 0x0583: {                                   // IS_PLAYER_IN_ZONE / IS_PLAYER_IN_INFO_ZONE
        float x, y, z;
        if (!pos_of(L, x, y, z)) return false;
        for (const Zone& zn : zones_)
            if (_stricmp(zn.name.c_str(), A[1].text) == 0 && in_box(x, zn.x1, zn.x2) && in_box(y, zn.y1, zn.y2) &&
                in_box(z, zn.z1, zn.z2))
                return true;
        return false;
    }
    // Pad input comes from the leader's VC:MP game keys, mapped per button
    // by server/scm/keys.txt (CPad buttons: 10/11 D-pad left/right, 15
    // triangle, 16 cross, ...). Pseudo buttons 100..103 = left stick
    // left/right/up/down for GET_POSITION_OF_ANALOGUE_STICKS.
    case 0x00E1: return button_held(L, I(1));                     // IS_BUTTON_PRESSED
    case 0x0494: {                                                // GET_POSITION_OF_ANALOGUE_STICKS
        auto held = [&](int b) { return button_held(L, b); };
        out_i(1, held(100) ? -128 : held(101) ? 127 : 0);
        out_i(2, held(102) ? -128 : held(103) ? 127 : 0);
        out_i(3, 0), out_i(4, 0);
        return false;
    }
    case 0x0293: out_i(0, 0); return false;                       // GET_CONTROLLER_MODE
    case 0x00E0: case 0x0443: return in_car(L);                   // IS_PLAYER_IN_ANY_CAR / SITTING_IN_ANY_CAR
    case 0x044A: return L >= 0 && !in_car(L);                     // IS_PLAYER_ON_FOOT
    case 0x00DC: return in_car(L) && vc_->GetPlayerVehicleId(L) == vehicle(I(1));   // IS_PLAYER_IN_CAR
    case 0x00DE: return in_car(L) && vc_->GetVehicleModel(vc_->GetPlayerVehicleId(L)) == model(I(1));   // IS_PLAYER_IN_MODEL
    case 0x047E: {                                                // IS_PLAYER_ON_ANY_BIKE
        int32_t m = in_car(L) ? vc_->GetVehicleModel(vc_->GetPlayerVehicleId(L)) : 0;
        return m == 166 || m == 178 || m == 191 || m == 192 || m == 193 || m == 198;   // default.ide bikes
    }
    case 0x02DE: return in_car(L) && TAXI_MODELS.count(vc_->GetVehicleModel(vc_->GetPlayerVehicleId(L)));     // IS_PLAYER_IN_TAXI
    case 0x04A8: return in_car(L) && BOAT_MODELS.count(vc_->GetVehicleModel(vc_->GetPlayerVehicleId(L)));     // IS_PLAYER_IN_ANY_BOAT
    case 0x04C9: return in_car(L) && FLYING_MODELS.count(vc_->GetVehicleModel(vc_->GetPlayerVehicleId(L)));   // IS_PLAYER_IN_FLYING_VEHICLE
    case 0x00DA: case 0x03C1: case 0x00D9:                        // STORE_CAR_PLAYER_IS_IN(_NO_SAVE), STORE_CAR_CHAR_IS_IN (player)
        out_i(1, in_car(L) ? vehicle_handle(vc_->GetPlayerVehicleId(L)) : 0);
        return false;
    case 0x0369:                                                  // WARP_PLAYER_INTO_CAR
        if (int32_t v = vehicle(I(1)); v >= 0 && L >= 0) vc_->PutPlayerInVehicle(L, v, 0, 1, 1);
        return false;
    case 0x012A:                                                  // WARP_PLAYER_FROM_CAR_TO_COORD
        if (L >= 0) {
            vc_->RemovePlayerFromVehicle(L);
            vc_->SetPlayerPosition(L, F(1), F(2), F(3) + PED_BASE);
        }
        return false;
    case 0x01B4:                                                  // SET_PLAYER_CONTROL
        // A coop client runs this itself (CLIENT_COMMANDS): GTA disables the pad
        // and MakePlayerSafe(true/false), which is also what undoes
        // MAKE_PLAYER_SAFE_FOR_CUTSCENE. VC:MP's own "controllable" flag hides the
        // whole HUD *and* the subtitles with it, so it is only for players
        // without the coop client.
        for (int32_t p : players())
            if (!coop_clients || !coop_clients->count(p))
                vc_->SetPlayerOption(p, vcmpPlayerOptionControllable, uint8_t(I(1) != 0));
        return false;
    case 0x02A3:                                                  // SWITCH_WIDESCREEN
        for (int32_t p : players()) vc_->SetPlayerOption(p, vcmpPlayerOptionWidescreen, uint8_t(I(0) != 0));
        return false;
    case 0x0109:                                                  // ADD_SCORE: everyone gets paid, a shop charges its buyer
        for (int32_t p : players())
            if (!shop_thread(t) || p == L) vc_->GivePlayerMoney(p, I(1));
        return false;
    case 0x010B: out_i(1, L >= 0 ? vc_->GetPlayerMoney(L) : 0); return false;   // STORE_SCORE
    case 0x010A: return L >= 0 && vc_->GetPlayerMoney(L) > I(1);                // IS_SCORE_GREATER
    case 0x010D:                                                  // ALTER_WANTED_LEVEL
        set_team_wanted(I(1), t.name.c_str());
        return false;
    case 0x010E:                                                  // ALTER_WANTED_LEVEL_NO_DROP [SP SetWantedLevelNoDrop]
        set_team_wanted(std::max({team_wanted_, respray_minimum(), I(1)}), t.name.c_str());
        return false;
    case 0x0110:                                                  // CLEAR_WANTED_LEVEL
        set_team_wanted(0, t.name.c_str());
        return false;
    case 0x010F: return team_wanted_ > I(1);                      // IS_WANTED_LEVEL_GREATER
    case 0x01C0: out_i(1, team_wanted_); return false;            // STORE_WANTED_LEVEL
    case 0x01F0:                                                  // SET_MAX_WANTED_LEVEL [SP]
        // Only the cap changes: SP keeps a higher level until the next crime or
        // ALTER (BARON2 sets 0 for a moment and 5 again; PROTEC3 0, then 6).
        max_wanted_ = std::clamp(I(0), 0, 6);
        if (coop_clients)
            for (int32_t p : *coop_clients) send_wanted(p);
        return false;
    case 0x0222:                                                  // SET_PLAYER_HEALTH: the save's 200 heals up to the maximum
        // ponytail: max health is 100 until INCREASE_PLAYER_MAX_HEALTH (a side-mission reward) exists.
        if (L >= 0) vc_->SetPlayerHealth(L, float(std::min(I(1), 100)));
        return false;
    case 0x0225: out_i(1, L >= 0 ? int32_t(vc_->GetPlayerHealth(L)) : 0); return false;   // GET_PLAYER_HEALTH
    case 0x0183: return L >= 0 && vc_->GetPlayerHealth(L) > float(I(1));          // IS_PLAYER_HEALTH_GREATER
    case 0x035E: case 0x035F:                                     // ADD_ARMOUR_TO_PLAYER, ADD_ARMOUR_TO_CHAR (player)
        for (int32_t p : players())
            if (!shop_thread(t) || p == L) vc_->SetPlayerArmour(p, std::min(100.0f, vc_->GetPlayerArmour(p) + float(I(1))));
        return false;
    case 0x01B1: case 0x01B2:                                     // GIVE_WEAPON_TO_PLAYER, GIVE_WEAPON_TO_CHAR (player)
        log("[coop] %04X at 0x%X in '%s': weapon %d, %d rounds to the players (arg 0 = 0x%X)", ins.opcode, ins.offset, t.name.c_str(),
            I(1), I(2), unsigned(I(0)));
        for (int32_t p : players())
            if (!shop_thread(t) || p == L) vc_->GivePlayerWeapon(p, I(1), I(2));
        return false;
    case 0x01B8: case 0x01B9:                                     // SET_CURRENT_PLAYER_WEAPON, SET_CURRENT_CHAR_WEAPON (player)
        // Select the slot holding it. SetPlayerWeapon(p, w, GetPlayerWeaponAmmo(p))
        // gave the new weapon the ammo of the one in hand (fists: 0), so LAWYER2's
        // colt arrived with negative ammo and vanished after one shot.
        for (int32_t p : players())
            for (int32_t s = 0; s < 9; ++s)
                if (vc_->GetPlayerWeaponAtSlot(p, s) == I(1)) {
                    vc_->SetPlayerWeaponSlot(p, s);
                    break;
                }
        return false;
    case 0x03B8:                                                  // REMOVE_ALL_PLAYER_WEAPONS
        for (int32_t p : players()) vc_->RemoveAllWeapons(p);
        return false;
    case 0x02D7: return L >= 0 && vc_->GetPlayerWeapon(L) == I(1);   // IS_CURRENT_PLAYER_WEAPON
    case 0x0490:                                                  // HAS_PLAYER_GOT_WEAPON
        for (int32_t s = 0; L >= 0 && s < 9; ++s)
            if (vc_->GetPlayerWeaponAtSlot(L, s) == I(1)) return true;
        return false;

    // -- story audit (docs/STORY_AUDIT.md): GENERL1 onwards --------------------
    // Ped commands on the player's char stay on the server when they read or
    // set what VC:MP owns (weapons, armour, position); a ped's go to the clients.
    case 0x04B8: {                                                // GET_CHAR_WEAPON_IN_SLOT (player): weapon, ammo, model [SP]
        const int32_t s = I(1) - 1;   // script slots are 1-based
        const int32_t w = L >= 0 && s >= 0 && s < 10 ? vc_->GetPlayerWeaponAtSlot(L, s) : 0;
        out_i(2, w);
        out_i(3, w > 0 ? vc_->GetPlayerAmmoAtSlot(L, s) : 0);
        out_i(4, w >= 0 && w < 37 ? WEAPON_MODEL[w] : -1);
        return false;
    }
    case 0x0419: {                                                // GET_AMMO_IN_PLAYER_WEAPON
        int32_t ammo = 0;
        for (int32_t s = 0; L >= 0 && s < 10; ++s)
            if (vc_->GetPlayerWeaponAtSlot(L, s) == I(1)) ammo = vc_->GetPlayerAmmoAtSlot(L, s);
        out_i(2, ammo);
        return false;
    }
    case 0x017A:                                                  // SET_PLAYER_AMMO: players who have the weapon
        // ponytail: remove + give, since SetPlayerWeapon's effect on the
        // current weapon is unverified; the weapon in hand may change.
        for (int32_t p : players())
            for (int32_t s = 0; s < 10; ++s)
                if (vc_->GetPlayerWeaponAtSlot(p, s) == I(1)) {
                    vc_->RemovePlayerWeapon(p, I(1));
                    if (I(2) > 0) vc_->GivePlayerWeapon(p, I(1), I(2));
                    break;
                }
        return false;
    case 0x046F: case 0x0470: out_i(1, L >= 0 ? vc_->GetPlayerWeapon(L) : 0); return false;   // GET_CURRENT_PLAYER/CHAR_WEAPON
    case 0x04DD: out_i(1, L >= 0 ? int32_t(vc_->GetPlayerArmour(L)) : 0); return false;       // GET_CHAR_ARMOUR (player)
    case 0x04C4: {                                                // GET_OFFSET_FROM_CHAR_IN_WORLD_COORDS (player)
        // A ped's matrix is its heading only: right (cos h, sin h), forward (-sin h, cos h).
        float x = 0, y = 0, z = 0;
        pos_of(L, x, y, z);
        const float h = L >= 0 ? vc_->GetPlayerHeading(L) : 0, c = std::cos(h), s = std::sin(h);
        out_f(4, x + F(1) * c - F(2) * s), out_f(5, y + F(1) * s + F(2) * c), out_f(6, z + F(3));
        return false;
    }
    case 0x0322:                                                  // EXPLODE_PLAYER_HEAD: a 1000-damage headshot = dead
        if (L >= 0) vc_->SetPlayerHealth(L, 0);
        return false;
    case 0x029F: {                                                // IS_PLAYER_STOPPED [SP CTheScripts::IsPlayerStopped]
        if (L < 0) return false;
        float sx, sy, sz;
        if (in_car(L)) vc_->GetVehicleSpeed(vc_->GetPlayerVehicleId(L), &sx, &sy, &sz, 0);
        else vc_->GetPlayerSpeed(L, &sx, &sy, &sz);
        return sx * sx + sy * sy + sz * sz <= 0.0001f;
    }
    case 0x0442: return in_car(L) && vc_->GetPlayerVehicleId(L) == vehicle(I(1));   // IS_PLAYER_SITTING_IN_CAR
    case 0x04AA: {                                                // IS_PLAYER_IN_ANY_HELI: FLYING_MODELS minus planes
        const int32_t m = in_car(L) ? vc_->GetVehicleModel(vc_->GetPlayerVehicleId(L)) : 0;
        return FLYING_MODELS.count(m) && m != 180 && m != 181 && m != 190 && m != 194;   // AIRTRAIN, DEADDODO, SKIMMER, RCBARON
    }
    case 0x02AD: case 0x02B4: case 0x02B5: {                      // IS_PLAYER_IN_ANGLED_AREA_2D / _ON_FOOT_3D / _IN_CAR_3D
        const bool three = ins.opcode != 0x02AD;
        const float x1 = F(1), y1 = F(2), z1 = three ? F(3) : -1e9f, x2 = F(three ? 4 : 3), y2 = F(three ? 5 : 4),
                    z2 = three ? F(6) : 1e9f, width = F(three ? 7 : 5);
        return any_player(t, [&](int32_t p) {
            float x, y, z;
            if (!pos_of(p, x, y, z) || (ins.opcode == 0x02B4 && in_car(p)) || (ins.opcode == 0x02B5 && !in_car(p))) return false;
            return in_angled_area_3d(x, y, z, x1, y1, z1, x2, y2, z2, width);
        });
    }
    case 0x01FC: case 0x01FD: case 0x01FE: case 0x01FF: case 0x0200: case 0x0201: {   // LOCATE_PLAYER_*_CAR_2D/3D [SP LocatePlayerCarCommand]
        const bool three = ins.opcode >= 0x01FF;
        const int mode = ins.opcode - (three ? 0x01FF : 0x01FC);   // 0 any means, 1 on foot, 2 in a car
        float cx, cy, cz;
        const int32_t v = vehicle(I(1));
        if (v < 0 || vc_->GetVehiclePosition(v, &cx, &cy, &cz) != vcmpErrorNone) return false;
        return any_player(t, [&](int32_t p) {
            float x, y, z;
            if (!pos_of(p, x, y, z) || (mode == 1 && in_car(p)) || (mode == 2 && !in_car(p))) return false;
            return std::fabs(x - cx) <= F(2) && std::fabs(y - cy) <= F(3) && (!three || std::fabs(z - cz) <= F(4));
        });
    }
    // Car state from the server's copy of the car. Physics-only answers
    // (bIsInWater, the fire object) would need the syncing client.
    case 0x01C1: {                                                // IS_CAR_STOPPED [SP IsVehicleStopped: < 0.01 per frame]
        float sx, sy, sz;
        const int32_t v = vehicle(I(0));
        return v >= 0 && vc_->GetVehicleSpeed(v, &sx, &sy, &sz, 0) == vcmpErrorNone && sx * sx + sy * sy + sz * sz <= 0.0001f;
    }
    case 0x01F4: return car_upside_down(vehicle(I(0)), false);   // IS_CAR_UPSIDEDOWN: up.z <= -0.97
    case 0x020D: {                                                // IS_CAR_UPRIGHT: up.z >= 0
        float qx, qy, qz, qw;
        const int32_t v = vehicle(I(0));
        return v >= 0 && vc_->GetVehicleRotation(v, &qx, &qy, &qz, &qw) == vcmpErrorNone && 1.0f - 2.0f * (qx * qx + qy * qy) >= 0.0f;
    }
    case 0x0495: {                                                // IS_CAR_ON_FIRE: the game's health < 250 test only
        const int32_t v = vehicle(I(0));
        return v >= 0 && vc_->GetVehicleHealth(v) < 250.0f;
    }
    case 0x02BF: return false;   // IS_CAR_IN_WATER: bIsInWater is physics state the server lacks. ponytail: never in water; ask the syncing client if a mission needs it
    case 0x0407: case 0x0400: {                                   // GET_OFFSET_FROM_CAR/OBJECT_IN_WORLD_COORDS
        // ponytail: heading only (GetVehicle/ObjectRotationEuler z, as
        // GET_CAR_HEADING reads it); pitch and roll are ignored.
        float x = 0, y = 0, z = 0, rx = 0, ry = 0, rz = 0;
        if (ins.opcode == 0x0407) {
            if (int32_t v = vehicle(I(0)); v >= 0)
                vc_->GetVehiclePosition(v, &x, &y, &z), vc_->GetVehicleRotationEuler(v, &rx, &ry, &rz);
        } else if (int32_t o = object(I(0)); o >= 0) {
            vc_->GetObjectPosition(o, &x, &y, &z), vc_->GetObjectRotationEuler(o, &rx, &ry, &rz);
        }
        const float c = std::cos(rz), s = std::sin(rz);
        out_f(4, x + F(1) * c - F(2) * s), out_f(5, y + F(1) * s + F(2) * c), out_f(6, z + F(3));
        return false;
    }
    case 0x02F8: case 0x02F9: {                                   // GET_CAR_FORWARD_X/Y: forward = (-sin h, cos h), heading only
        float rx = 0, ry = 0, rz = 0;
        if (int32_t v = vehicle(I(0)); v >= 0) vc_->GetVehicleRotationEuler(v, &rx, &ry, &rz);
        out_f(1, ins.opcode == 0x02F8 ? -std::sin(rz) : std::cos(rz));
        return false;
    }
    case 0x0176: {                                                // GET_OBJECT_HEADING
        float rx = 0, ry = 0, rz = 0;
        if (int32_t o = object(I(0)); o >= 0) vc_->GetObjectRotationEuler(o, &rx, &ry, &rz);
        out_f(1, std::fmod(rz / DEG2RAD + 360.0f, 360.0f));
        return false;
    }
    case 0x04E5: case 0x04E6: {                                   // LOCATE_OBJECT_2D/3D
        const bool three = ins.opcode == 0x04E6;
        float x, y, z;
        const int32_t o = object(I(0));
        if (o < 0 || vc_->GetObjectPosition(o, &x, &y, &z) != vcmpErrorNone) return false;
        const float cx = F(1), cy = F(2), cz = three ? F(3) : z, rx = F(three ? 4 : 3), ry = F(three ? 5 : 4);
        if (I(three ? 7 : 5)) draw_sphere(cx, cy, cz, std::max(rx, ry));
        return std::fabs(x - cx) <= rx && std::fabs(y - cy) <= ry && (!three || std::fabs(z - cz) <= F(6));
    }
    case 0x04EA: {                                                // IS_OBJECT_IN_AREA_3D
        float x, y, z;
        const int32_t o = object(I(0));
        return o >= 0 && vc_->GetObjectPosition(o, &x, &y, &z) == vcmpErrorNone && in_box(x, F(1), F(4)) &&
               in_box(y, F(2), F(5)) && in_box(z, F(3), F(6));
    }
    case 0x0366: {                                                // HAS_OBJECT_BEEN_DAMAGED: shot, per on_object_shot
        const int32_t o = object(I(0));
        if (o < 0) return false;
        if (shot_reported_.insert(o).second) vc_->SetObjectShotReportEnabled(o, 1);
        return shot_objects_.count(o) > 0;
    }
    case 0x0161: {                                                // ADD_BLIP_FOR_CAR_OLD: car, colour, display
        Blip b{1};
        b.target = I(0), b.colour = I(1), b.display = I(2);
        const int32_t h = record();
        show_blip(blips_[h] = b);
        out_i(3, h);
        return false;
    }
    case 0x0157: case 0x0158: case 0x0159: {                      // POINT_CAMERA_AT_PLAYER/CAR/CHAR (a ped's goes to the clients)
        // ponytail: aimed once at where the target is now; the game follows it.
        float x, y, z;
        const bool ok = ins.opcode == 0x0158 ? entity_pos(I(0), x, y, z) : pos_of(L, x, y, z);
        if (ok) for (int32_t p : players()) vc_->SetCameraPosition(p, cam_x_, cam_y_, cam_z_, x, y, z);
        return false;
    }
    case 0x03CC: {                                                // ADD_STUCK_CAR_CHECK: car, distance, ms
        float x, y, z;
        if (int32_t v = vehicle(I(0)); v >= 0 && vc_->GetVehiclePosition(v, &x, &y, &z) == vcmpErrorNone)
            stuck_checks_[I(0)] = StuckCheck{x, y, z, F(1), uint32_t(I(2)), now_};
        return false;
    }
    case 0x03CD: stuck_checks_.erase(I(0)); return false;         // REMOVE_STUCK_CAR_CHECK
    case 0x03CE: {                                                // IS_CAR_STUCK
        auto it = stuck_checks_.find(I(0));
        return it != stuck_checks_.end() && it->second.stuck;
    }
    case 0x0190: upsidedown_checks_[I(0)] = 0; return false;      // ADD_UPSIDEDOWN_CAR_CHECK
    case 0x0191: upsidedown_checks_.erase(I(0)); return false;    // REMOVE_UPSIDEDOWN_CAR_CHECK
    case 0x018F: {                                                // IS_CAR_STUCK_ON_ROOF: upside down and still for 1 s
        auto it = upsidedown_checks_.find(I(0));
        return it != upsidedown_checks_.end() && it->second > 1000;
    }
    case 0x0327: case 0x053E: {                                   // GET_RANDOM_CAR_OF_TYPE_IN_AREA(_NO_SAVE) [SP]
        // A traffic car (SP: RANDOM_VEHICLE only; not a player's /v car nor a
        // car generator's) in the box; -1 = none. 0327 makes it a mission car
        // and takes it out of the traffic table, so the traffic culler cannot
        // delete it (docs/TRAFFIC_RESEARCH.md §4.6); 053E (_NO_SAVE) leaves it a
        // random car, as SP does. The 1.0 exe stops at the
        // first match and skips law enforcers (0x45B64A, 0x45B6D8), which are
        // never traffic here. ponytail: the lowest id wins, not SP's pool order.
        int32_t found = -1;
        for (int32_t id = 0; id < 1000 && found < 0; ++id) {
            float x, y, z;
            const int32_t m = vc_->CheckEntityExists(vcmpEntityPoolVehicle, id) ? vc_->GetVehicleModel(id) : -1;
            if (m < 0 || (I(4) >= 0 && m != model(I(4))) || BOAT_MODELS.count(m) || FLYING_MODELS.count(m) ||
                !is_ambient_car || !is_ambient_car(id) || script_cars_.count(id) || vc_->IsVehicleWrecked(id) ||
                vc_->GetVehiclePosition(id, &x, &y, &z) != vcmpErrorNone || !in_box(x, F(0), F(2)) || !in_box(y, F(1), F(3)))
                continue;
            found = id;
        }
        if (found >= 0 && ins.opcode == 0x0327) {
            script_cars_.insert(found);
            if (t.is_mission) mission_cars_.insert(found);
            if (vehicle_created) vehicle_created(found);   // out of the traffic table
        }
        out_i(5, found >= 0 ? vehicle_handle(found) : -1);
        return false;
    }
    // Onscreen clocks: the game counts the variable itself (update_car_checks).
    // ponytail: nothing is drawn; the time is only in the variable.
    case 0x014E: case 0x03C3:                                     // DISPLAY_ONSCREEN_TIMER(_WITH_STRING): var, down
        if (A[0].type == scm::GLOBAL_VAR && clocks_.empty())   // one clock [SP AddClock]
            clocks_.push_back({A[0].i, I(1) != 0, ins.opcode == 0x03C3 ? std::string(A[2].text) : std::string()});
        return false;
    case 0x014F:                                                  // CLEAR_ONSCREEN_TIMER
        std::erase_if(clocks_, [&](const Clock& c) { return c.offset == A[0].i; });
        return false;
    case 0x0396: clocks_frozen_ = I(0) != 0; return false;        // FREEZE_ONSCREEN_TIMER
    case 0x02FD: case 0x036D: case 0x02FF: case 0x0302: case 0x0308: {   // PRINT_WITH_2_NUMBERS_NOW/_BIG, _3_, _4_, _6_NUMBERS
        const size_t n = ins.opcode == 0x02FF ? 3 : ins.opcode == 0x0302 ? 4 : ins.opcode == 0x0308 ? 6 : 2;
        std::string s = text(A[0], I(1));   // each ~1~ in turn takes the next number
        for (size_t i = 2, p = 0; i <= n && (p = s.find("~1~")) != std::string::npos; ++i) s.replace(p, 3, std::to_string(I(i)));
        message(ins.opcode == 0x036D ? MSG_BIG + std::clamp(I(4) - 1, 0, 6) : MSG_SUBTITLE, s);
        return false;
    }
    case 0x0217: message(MSG_BIG + std::clamp(I(2) - 1, 0, 6), text(A[0])); return false;   // PRINT_BIG_Q: as PRINT_BIG (no queue)
    case 0x0253: stored_hour_ = vc_->GetHour(), stored_minute_ = vc_->GetMinute(); return false;   // STORE_CLOCK
    case 0x0254: vc_->SetHour(stored_hour_), vc_->SetMinute(stored_minute_); return false;       // RESTORE_CLOCK
    case 0x00C1: {                                                // GET_MINUTES_TO_TIME_OF_DAY [SP CClock::GetGameClockMinutesUntil]
        const int32_t now = vc_->GetHour() * 60 + vc_->GetMinute();
        int32_t then = I(0) * 60 + I(1);
        if (then < now) then += 24 * 60;
        out_i(2, then - now);
        return false;
    }
    // Answered "no" on purpose: the scripts use these to pick a spawn point out
    // of sight, and "not on screen / not obscured" lets them go ahead.
    case 0x00C2: case 0x02CA: case 0x02CC: case 0x038A: return false;   // IS_POINT/CAR/OBJECT_ON_SCREEN, IS_POINT_OBSCURED_BY_A_MISSION_ENTITY
    case 0x040B: case 0x059A: return false;                             // IS_FRENCH_GAME, IS_AUSTRALIAN_GAME: English files
    case 0x0003: return false;   // SHAKE_CAM: commands 0-99 cannot run on the client (VC:MP NOPs ProcessCommands0To99)
    case 0x03C7: case 0x057C: return false;                             // SET_WANTED_MULTIPLIER, SET_ALLOW_HURRICANES: wanted system, weather type
    case 0x0528: case 0x04CF: case 0x0531: case 0x0529: case 0x0542:    // stats: money spent, stores, property
    case 0x0533: case 0x0534: case 0x0536: case 0x0543: case 0x0544:    // stats: assassinations, pizzas, ice creams, blood ring
    case 0x030E: case 0x030F: case 0x0310: case 0x0311: case 0x0312: case 0x0313:   // stats: jumps
    case 0x0582: case 0x0578: case 0x0402: case 0x0401: case 0x0403:    // stats: races, vigilante, ambulance
    case 0x0404: case 0x0599: case 0x0316: case 0x0315: case 0x042E: case 0x042F: case 0x0595:   // fire, taxi, records, odd jobs
        return false;                                                   // CStats bookkeeping we keep none of

    // -- vehicles -------------------------------------------------------------
    case 0x00A5: {                                                // CREATE_CAR
        int32_t m = model(I(0));
        // z <= MAP_Z_LOW_LIMIT means "on the ground" [SP CREATE_CAR]; the
        // leader's client answers with the ground height (the thread waits).
        // LAWYER1 creates the bike for its ped that way, and it was underground.
        float z = F(3);
        const float script_z = z;
        const bool needed_ground_z = z <= -100.0f;
        bool ground_z_answered = false;
        if (needed_ground_z && !ground_z(t, ins, F(1), F(2), z, &ground_z_answered)) return false;
        // An ambient script (the bus one) lets its car go and makes a new one at
        // the same stop. The game removes the released car once it is out of
        // sight; we keep it for 150 units, so the two piled up. A released car of
        // the same model on the spot goes now.
        for (auto it = unneeded_cars_.begin(); it != unneeded_cars_.end();) {
            float vx, vy, vz;
            if (vc_->GetVehicleModel(*it) == m && vc_->GetVehiclePosition(*it, &vx, &vy, &vz) == vcmpErrorNone &&
                (vx - F(1)) * (vx - F(1)) + (vy - F(2)) * (vy - F(2)) < 25.0f) {
                vc_->DeleteVehicle(*it);
                it = unneeded_cars_.erase(it);
            } else {
                ++it;
            }
        }
        int32_t id = create_vehicle(m, WORLD_ID, F(1), F(2), z + vehicle_base_[m], 0, -1, -1);
        if (id >= 0 && t.is_mission) mission_cars_.insert(id);
        if (id >= 0) {
            script_cars_.insert(id);
            vc_->SetVehicleIdleRespawnTimer(id, 0x7FFFFFFF);   // no idle respawn back to this spot
        }
        out_i(4, id >= 0 ? new_handle(vehicle_alias_, VEHICLE_BASE, id) : 0);
        log("[coop] CREATE_CAR: model %d at (%.1f, %.1f), script z %.2f, used z %.2f, ground query %s",
            m, F(1), F(2), script_z, z,
            !needed_ground_z ? "not needed" : (ground_z_answered ? "answered" : "gave up"));
        return false;
    }
    case 0x00A6:                                                  // DELETE_CAR
        if (int32_t v = vehicle(I(0)); v >= 0) drop_standin(v), vc_->DeleteVehicle(v), mission_cars_.erase(v), script_cars_.erase(v);
        return false;
    case 0x0119: {                                                // IS_CAR_DEAD
        int32_t v = vehicle(I(0));
        return v < 0 || vc_->IsVehicleWrecked(v);
    }
    case 0x00AA: {                                                // GET_CAR_COORDINATES
        float x, y, z;
        entity_pos(I(0), x, y, z);
        out_f(1, x), out_f(2, y), out_f(3, z);
        return false;
    }
    case 0x00AB:                                                  // SET_CAR_COORDINATES
        if (int32_t v = vehicle(I(0)); v >= 0)   // + wheel height, like CREATE_CAR [SP]
            vc_->SetVehiclePosition(v, F(1), F(2), F(3) + vehicle_base_[vc_->GetVehicleModel(v)], 0);
        return false;
    case 0x0174: {                                                // GET_CAR_HEADING
        float rx = 0, ry = 0, rz = 0;
        if (int32_t v = vehicle(I(0)); v >= 0) vc_->GetVehicleRotationEuler(v, &rx, &ry, &rz);
        out_f(1, std::fmod(rz / DEG2RAD + 360.0f, 360.0f));
        return false;
    }
    case 0x0175:                                                  // SET_CAR_HEADING
        if (int32_t v = vehicle(I(0)); v >= 0) vc_->SetVehicleRotationEuler(v, 0, 0, F(1) * DEG2RAD);
        return false;
    case 0x0229:                                                  // CHANGE_CAR_COLOUR
        if (int32_t v = vehicle(I(0)); v >= 0) vc_->SetVehicleColour(v, I(1), I(2));
        return false;
    case 0x0224:                                                  // SET_CAR_HEALTH
        if (int32_t v = vehicle(I(0)); v >= 0) vc_->SetVehicleHealth(v, float(I(1)));
        return false;
    case 0x0227: {                                                // GET_CAR_HEALTH
        int32_t v = vehicle(I(0));
        out_i(1, v >= 0 ? int32_t(vc_->GetVehicleHealth(v)) : 0);
        return false;
    }
    case 0x0185: {                                                // IS_CAR_HEALTH_GREATER
        int32_t v = vehicle(I(0));
        return v >= 0 && vc_->GetVehicleHealth(v) > float(I(1));
    }
    case 0x02E3: {                                                // GET_CAR_SPEED
        int32_t v = vehicle(I(0));
        float sx = 0, sy = 0, sz = 0;
        if (v >= 0) vc_->GetVehicleSpeed(v, &sx, &sy, &sz, 0);
        out_f(1, std::sqrt(sx * sx + sy * sy + sz * sz) * GAME_SPEED_TO_METERS_PER_SECOND);
        return false;
    }
    case 0x01F3: return false;   // IS_CAR_IN_AIR_PROPER: SP checks wheel-collision records; ponytail: not visible to the server, always false
    case 0x04FC:                                                  // GET_WHEELIE_STATS: no stats system kept
        out_i(1, 0), out_f(2, 0.0f), out_i(3, 0), out_f(4, 0.0f), out_i(5, 0), out_f(6, 0.0f);   // ponytail: all zero, wire to a real tally if wheelie stats matter
        return false;
    case 0x020A:                                                  // LOCK_CAR_DOORS: 2 = locked
        if (int32_t v = vehicle(I(0)); v >= 0) vc_->SetVehicleOption(v, vcmpVehicleOptionDoorsLocked, uint8_t(I(1) == 2));
        return false;
    case 0x020B:                                                  // EXPLODE_CAR
        if (int32_t v = vehicle(I(0)); v >= 0) vc_->ExplodeVehicle(v);
        return false;
    case 0x01C3:                                                  // MARK_CAR_AS_NO_LONGER_NEEDED
        if (int32_t v = vehicle(I(0)); v >= 0) unneeded_cars_.insert(v), mission_cars_.erase(v);   // frame() removes it out of sight
        return false;
    case 0x0594: return false;                                    // SET_VEHICLE_TO_FADE_IN
    case 0x00B0: case 0x00B1: {                                   // IS_CAR_IN_AREA_2D/3D
        // The draw flag highlights the area in the game (HighlightImportantArea);
        // not drawn here. ponytail: add it if a mission needs it to be found.
        bool three = ins.opcode == 0x00B1;
        float x, y, z;
        if (!entity_pos(I(0), x, y, z)) return false;
        return in_box(x, F(1), F(three ? 4 : 3)) && in_box(y, F(2), F(three ? 5 : 4)) &&
               (!three || in_box(z, F(3), F(6)));
    }
    case 0x01AD: case 0x01AF: case 0x01AE: case 0x01B0: {         // LOCATE_(STOPPED_)CAR_2D/3D
        bool three = ins.opcode == 0x01AF || ins.opcode == 0x01B0;
        float x, y, z;
        if (!entity_pos(I(0), x, y, z)) return false;
        if (ins.opcode == 0x01AE || ins.opcode == 0x01B0) {   // stopped: < 0.01 per frame [SP IsVehicleStopped]
            float sx, sy, sz;
            if (vc_->GetVehicleSpeed(vehicle(I(0)), &sx, &sy, &sz, 0) != vcmpErrorNone || sx * sx + sy * sy + sz * sz > 0.0001f) return false;
        }
        float cx = F(1), cy = F(2), cz = three ? F(3) : 0, rx = F(three ? 4 : 3), ry = F(three ? 5 : 4),
              rz = three ? F(6) : 0;
        if (I(three ? 7 : 5)) draw_sphere(cx, cy, three ? cz : z, std::max(rx, ry));
        return std::fabs(x - cx) <= rx && std::fabs(y - cy) <= ry && (!three || std::fabs(z - cz) <= rz);
    }
    case 0x0441: {                                                // GET_CAR_MODEL
        int32_t v = vehicle(I(0));
        out_i(1, v >= 0 ? vc_->GetVehicleModel(v) : 0);
        return false;
    }
    case 0x0137: {                                                // IS_CAR_MODEL
        int32_t v = vehicle(I(0));
        return v >= 0 && vc_->GetVehicleModel(v) == model(I(1));
    }
    case 0x014B: {                                                // CREATE_CAR_GENERATOR
        int32_t h = record();
        cargens_[h] = CarGen{F(0), F(1), F(2), F(3), model(I(4)), I(5), I(6)};
        out_i(12, h);
        return false;
    }
    case 0x014C: {                                                // SWITCH_CAR_GENERATOR
        auto it = cargens_.find(I(0));
        if (it == cargens_.end()) return false;
        CarGen& g = it->second;
        // ponytail: one persistent server vehicle per generator (the server
        // respawns it). Random-model generators (-1) stay empty.
        if (I(1) > 0 && g.vehicle < 0 && g.model > 0)
            g.vehicle = create_vehicle(g.model, WORLD_ID, g.x, g.y, g.z + vehicle_base_[g.model],
                                           g.heading * DEG2RAD, g.c1, g.c2);
        return false;
    }

    // -- objects --------------------------------------------------------------
    case 0x0107: case 0x029B: {                                   // CREATE_OBJECT(_NO_OFFSET)
        int32_t id = vc_->CreateObject(model(I(0)), WORLD_ID, F(1), F(2), F(3), 255);
        if (id >= 0 && t.is_mission) mission_objects_.insert(id);
        shot_objects_.erase(id), shot_reported_.erase(id);   // VC:MP reuses ids: no shot state from the id's last object
        out_i(4, id >= 0 ? new_handle(object_alias_, OBJECT_BASE, id) : 0);
        return false;
    }
    case 0x0108:                                                  // DELETE_OBJECT
        if (int32_t o = object(I(0)); o >= 0) vc_->DeleteObject(o), mission_objects_.erase(o);
        return false;
    case 0x01BB: {                                                // GET_OBJECT_COORDINATES
        float x, y, z;
        entity_pos(I(0), x, y, z);
        out_f(1, x), out_f(2, y), out_f(3, z);
        return false;
    }
    case 0x01BC:                                                  // SET_OBJECT_COORDINATES
        if (int32_t o = object(I(0)); o >= 0) vc_->SetObjectPosition(o, F(1), F(2), F(3));
        return false;
    case 0x0177:                                                  // SET_OBJECT_HEADING
        if (int32_t o = object(I(0)); o >= 0) vc_->RotateObjectToEuler(o, 0, 0, F(1) * DEG2RAD, 0);
        return false;
    case 0x0453:                                                  // SET_OBJECT_ROTATION
        if (int32_t o = object(I(0)); o >= 0) vc_->RotateObjectToEuler(o, F(1) * DEG2RAD, F(2) * DEG2RAD, F(3) * DEG2RAD, 0);
        return false;
    case 0x03CA: return object(I(0)) >= 0 && vc_->CheckEntityExists(vcmpEntityPoolObject, object(I(0)));   // DOES_OBJECT_EXIST
    case 0x01C4: case 0x01C7: return false;                       // MARK_OBJECT_AS_NO_LONGER_NEEDED / DONT_REMOVE_OBJECT
    case 0x034D: {                                                // ROTATE_OBJECT: step toward the target heading, condition = reached it
        const int32_t obj = object(I(0));
        if (obj < 0) return false;
        float rx, ry, rz;
        if (vc_->GetObjectRotationEuler(obj, &rx, &ry, &rz) != vcmpErrorNone) return false;
        float heading = std::fmod(rz / DEG2RAD + 360.0f, 360.0f), target = F(1), rate = F(2);
        if (heading == target) return true;
        float cw = std::fmod(target - heading + 360.0f, 360.0f), ccw = std::fmod(heading - target + 360.0f, 360.0f);
        float next = cw < ccw ? (rate < cw ? heading + rate : target) : (rate < ccw ? heading - rate : target);
        // ponytail: the game's 4th param blocks the turn on a collision with the swept
        // bounding box; we keep no object collision model, so it is ignored and the
        // rotation never reports "blocked" — add a check if a mission needs it.
        vc_->RotateObjectToEuler(obj, rx, ry, next * DEG2RAD, 0);
        return next == target;
    }
    case 0x034E: {                                                // SLIDE_OBJECT: step toward the target, condition = reached it
        const int32_t obj = object(I(0));
        if (obj < 0) return true;  // no object: never hang the caller's loop
        float p[3];
        if (vc_->GetObjectPosition(obj, &p[0], &p[1], &p[2]) != vcmpErrorNone) return true;
        bool done = true;
        for (int k = 0; k < 3; k++) {                             // SP: per axis, snap once within one step
            float target = F(1 + k), step = F(4 + k), diff = target - p[k];
            if (std::fabs(diff) <= step) p[k] = target;
            else p[k] += diff > 0 ? step : -step;
            done = done && p[k] == target;
        }
        // ponytail: one step per script call, as the original (no timestep); the
        // collision-check flag (param 8) is ignored, as ROTATE_OBJECT does.
        vc_->SetObjectPosition(obj, p[0], p[1], p[2]);
        return done;
    }
    // ponytail: the game's script paths move the object along map path-node data
    // (CScriptPaths, from the paths the game loads) that the server does not have.
    // main.scm uses them only for the pier's scenery, which it starts at speed 0, so
    // the objects simply stay where CREATE_OBJECT put them. Load the path nodes and
    // move them here if a mission ever waits for one to arrive.
    case 0x049C:                                                  // INITIALISE_OBJECT_PATH
        out_i(2, next_path_++);
        return false;
    case 0x049D: case 0x049E: case 0x049F: case 0x04A1:           // START_OBJECT_ON_PATH, SET_OBJECT_PATH_SPEED/_POSITION, CLEAR_OBJECT_PATH
        return false;

    // -- pickups (types, quantities and effects: see "pickups" above) ---------
    // ponytail: SP floats the property name / price / revenue text over property
    // and revenue pickups (CPickups::GenerateNewOne's pText, m_nCostValue); VC:MP's
    // CreatePickup has no text, so only the help box on touch shows them.
    case 0x0213: case 0x032B: {                                   // CREATE_PICKUP(_WITH_AMMO)
        bool ammo = ins.opcode == 0x032B;
        size_t p = ammo ? 3 : 2;
        // CREATE_PICKUP's quantity is 0: the weapon's default ammo on pickup.
        out_i(p + 3, create_pickup(model(I(0)), I(1), ammo ? I(2) : 0, F(p), F(p + 1), F(p + 2)));
        return false;
    }
    case 0x02E1:                                                  // CREATE_MONEY_PICKUP
        out_i(4, create_pickup(MI_MONEY, PICKUP_MONEY, I(3), F(0), F(1), F(2)));
        return false;
    case 0x02EC:                                                  // CREATE_COLLECTABLE1
        create_pickup(MI_COLLECTABLE1, PICKUP_COLLECTABLE1, 0, F(0), F(1), F(2));
        return false;
    case 0x0517:                                                  // CREATE_LOCKED_PROPERTY_PICKUP
        out_i(4, create_pickup(MI_PICKUP_PROPERTY, PICKUP_PROPERTY_LOCKED, 0, F(0), F(1), F(2), A[3].text));
        return false;
    case 0x0518:                                                  // CREATE_FORSALE_PROPERTY_PICKUP: price, help text
        out_i(5, create_pickup(MI_PICKUP_PROPERTY_FORSALE, PICKUP_PROPERTY_FORSALE, I(3), F(0), F(1), F(2), A[4].text));
        return false;
    case 0x055B:                                                  // CREATE_CLOTHES_PICKUP: quantity = clothes index
        out_i(4, create_pickup(MI_PICKUP_CLOTHES, PICKUP_ON_STREET, I(3), F(0), F(1), F(2)));   // [SP]
        return false;
    case 0x04A6:                                                  // CREATE_PROTECTION_PICKUP: max revenue, rate
        out_i(5, create_pickup(MI_PICKUP_REVENUE, PICKUP_ASSET_REVENUE, I(3), F(0), F(1), F(2), "", I(4)));
        return false;
    case 0x048C:                                                  // IS_ANY_PICKUP_AT_COORDS [SP TestForPickupsInBubble, 0.5]
        for (const auto& [h, p] : pickups_)
            if ((p.x - F(0)) * (p.x - F(0)) + (p.y - F(1)) * (p.y - F(1)) + (p.z - F(2)) * (p.z - F(2)) < 0.25f)
                return true;
        return false;
    case 0x0215:                                                  // REMOVE_PICKUP
        if (pickups_.count(I(0))) remove_pickup(I(0));   // a stale handle (taken already) is a no-op
        collected_.erase(I(0));
        return false;
    case 0x0214: return collected_.erase(I(0)) > 0;   // HAS_PICKUP_BEEN_COLLECTED: true once [SP IsPickUpPickedUp]
    case 0x01F9:                                                  // START_KILL_FRENZY: the leader's game runs it (remote)
        frenzy_on_ = true, frenzy_player_ = leader(), frenzy_at_ = now_;
        log("[coop] rampage started by player %d: weapon %d, %d kills in %d s", frenzy_player_, I(1), I(3), I(2) / 1000);
        return false;
    case 0x01FA:                                                  // READ_KILL_FRENZY_STATUS, when the starter's game cannot answer
        // FAILED, not NONE: the script brings the skull back only on FAILED.
        out_i(0, frenzy_on_ ? 3 : 0);
        if (frenzy_on_) log("[coop] rampage: player %d's game cannot answer; failed", frenzy_player_);
        frenzy_on_ = false;
        return false;
    case 0x03E1: out_i(0, packages_); return false;               // GET_COLLECTABLE1S_COLLECTED

    // -- blips ----------------------------------------------------------------
    case 0x018A: case 0x0167: case 0x0189:                        // ADD_BLIP_FOR_COORD(_OLD) / CONTACT_POINT
    case 0x02A7: case 0x02A8: case 0x04CE: case 0x0570: {         // ADD_*SPRITE_BLIP_FOR_*
        Blip b{0};
        // Only BLIP_CONTACT_POINT blips get a ground marker (SP
        // CRadar::Draw3dMarkers); plain COORD blips are radar-icon only. The
        // short-range sprite variant (0x0570: save houses, shops) makes a
        // BLIP_COORD despite its name [SP SetShortRangeCoordBlip].
        b.contact = ins.opcode == 0x0189 || ins.opcode == 0x02A7;
        b.short_range = ins.opcode == 0x04CE || ins.opcode == 0x0570;
        b.x = F(0), b.y = F(1), b.z = F(2);
        size_t out = 3;
        if (ins.opcode == 0x0167) b.colour = I(3), out = 5;
        else if (ins.opcode == 0x0189) b.colour = 2;
        else if (ins.opcode != 0x018A) b.sprite = I(3), out = 4, b.scale = 1;
        int32_t h = record();
        show_blip(blips_[h] = b);
        out_i(out, h);
        return false;
    }
    case 0x0186: case 0x0187: case 0x0188: case 0x03DC: {         // ADD_BLIP_FOR_CAR/CHAR/OBJECT/PICKUP
        Blip b{ins.opcode == 0x0186 ? 1 : ins.opcode == 0x0187 ? 2 : ins.opcode == 0x0188 ? 3 : 4};
        b.target = I(0);
        b.colour = b.kind == 1 ? 2 : b.kind == 2 ? 0 : 1;
        int32_t h = record();
        show_blip(blips_[h] = b);
        out_i(1, h);
        return false;
    }
    case 0x0164: {                                                // REMOVE_BLIP
        auto it = blips_.find(I(0));
        if (it != blips_.end()) {
            if (it->second.index >= 0) vc_->DestroyCoordBlip(it->second.index);
            if (it->second.checkpoint >= 0) vc_->DeleteCheckPoint(it->second.checkpoint);
            blips_.erase(it);
        }
        return false;
    }
    case 0x0165: case 0x0168: {                                   // CHANGE_BLIP_COLOUR / SCALE
        auto it = blips_.find(I(0));
        if (it != blips_.end()) {
            (ins.opcode == 0x0165 ? it->second.colour : it->second.scale) = I(1);
            show_blip(it->second);
        }
        return false;
    }
    case 0x018B: {                                                // CHANGE_BLIP_DISPLAY: 0 neither, 1 marker, 2 icon, 3 both
        auto it = blips_.find(I(0));
        if (it != blips_.end()) it->second.display = I(1), show_blip(it->second);
        return false;
    }
    case 0x0166: return false;                                    // DIM_BLIP

    // -- spheres --------------------------------------------------------------
    case 0x03BC: {                                                // ADD_SPHERE
        int32_t h = record();
        script_spheres_[h] = {needs_checkpoint()
                                  ? vc_->CreateCheckPoint(-1, WORLD_ID, 0, F(0), F(1), F(2), 255, 0, 0, 120, F(3))
                                  : -1,
                              F(0), F(1), F(2), F(3)};
        out_i(4, h);
        return false;
    }
    case 0x03BD:                                                  // REMOVE_SPHERE
        if (auto it = script_spheres_.find(I(0)); it != script_spheres_.end()) {
            if (it->second.checkpoint >= 0) vc_->DeleteCheckPoint(it->second.checkpoint);
            script_spheres_.erase(it);
        }
        return false;

    // -- text -----------------------------------------------------------------
    case 0x00BB: case 0x00BC:                                     // PRINT / PRINT_NOW
        cutscene_said_ = vm_.now;
        message(MSG_SUBTITLE, text(A[0]));
        return false;
    case 0x00BA: message(MSG_BIG + std::clamp(I(2) - 1, 0, 6), text(A[0])); return false;   // PRINT_BIG
    case 0x01E4: case 0x01E5: message(MSG_SUBTITLE, text(A[0], I(1))); return false;  // PRINT_WITH_NUMBER(_NOW)
    case 0x01E3: message(MSG_BIG + std::clamp(I(3) - 1, 0, 6), text(A[0], I(1))); return false;   // PRINT_WITH_NUMBER_BIG
    case 0x03E5: case 0x0512: message(MSG_HELP, text(A[0])); return false;            // PRINT_HELP(_FOREVER)
    case 0x00BE: case 0x03E6: case 0x03D5: case 0x03D6: case 0x03EB: return false;    // CLEAR_* prints: they expire
    case 0x054C:                                                  // LOAD_MISSION_TEXT
        if (!gxt_.load_mission(A[0].text)) log("[coop] no GXT table '%s'", A[0].text);
        return false;

    // -- camera ---------------------------------------------------------------
    case 0x015F: cam_x_ = F(0), cam_y_ = F(1), cam_z_ = F(2); return false;   // SET_FIXED_CAMERA_POSITION
    case 0x0160:                                                  // POINT_CAMERA_AT_POINT
        for (int32_t p : players()) vc_->SetCameraPosition(p, cam_x_, cam_y_, cam_z_, F(0), F(1), F(2));
        return false;
    case 0x015A: case 0x02EB: case 0x0373: case 0x03C8:           // RESTORE_CAMERA(_JUMPCUT), behind/in front
        for (int32_t p : players()) vc_->RestoreCamera(p);
        return false;

    // -- clock, weather, effects ----------------------------------------------
    case 0x00BF: out_i(0, vc_->GetHour()), out_i(1, vc_->GetMinute()); return false;   // GET_TIME_OF_DAY
    case 0x00C0: vc_->SetHour(I(0)), vc_->SetMinute(I(1)); return false;               // SET_TIME_OF_DAY
    case 0x01B5: case 0x01B6: vc_->SetWeather(I(0)); return false;                     // FORCE_WEATHER(_NOW)
    case 0x01B7: return false;                                                         // RELEASE_WEATHER
    case 0x020C: case 0x0565: vc_->CreateExplosion(WORLD_ID, I(3), F(0), F(1), F(2), -1, 0); return false;   // ADD_EXPLOSION(_NO_SOUND)

    // -- chars (virtual until M5) ----------------------------------------------
    case 0x009A: {                                                // CREATE_CHAR
        int32_t h = record();
        chars_[h] = Char{model(I(1)), F(2), F(3), F(4)};
        out_i(5, h);
        return false;
    }
    case 0x0376: {                                                // CREATE_RANDOM_CHAR
        int32_t h = record();
        chars_[h] = Char{0, F(0), F(1), F(2)};
        out_i(3, h);
        return false;
    }
    case 0x0560: case 0x0561: {                                   // CREATE_RANDOM_CHAR_AS_DRIVER / PASSENGER
        int32_t h = record();
        Char c;
        c.car = I(0);
        chars_[h] = c;
        out_i(ins.opcode == 0x0560 ? 1 : 2, h);
        return false;
    }
    case 0x036A:                                                  // WARP_CHAR_INTO_CAR
        if (I(0) == PLAYER_CHAR) {
            if (int32_t v = vehicle(I(1)); v >= 0 && L >= 0) vc_->PutPlayerInVehicle(L, v, 0, 1, 1);
        } else if (auto it = chars_.find(I(0)); it != chars_.end()) {
            it->second.car = I(1);
        }
        return false;
    case 0x0362:                                                  // WARP_CHAR_FROM_CAR_TO_COORD
        if (I(0) == PLAYER_CHAR) {
            if (L >= 0) vc_->RemovePlayerFromVehicle(L), vc_->SetPlayerPosition(L, F(1), F(2), F(3) + PED_BASE);
        } else if (auto it = chars_.find(I(0)); it != chars_.end()) {
            it->second.x = F(1), it->second.y = F(2), it->second.z = F(3), it->second.car = 0;
        }
        return false;
    case 0x0129: case 0x01C8: {                                   // CREATE_CHAR_INSIDE_CAR / AS_PASSENGER
        int32_t h = record();
        Char c;
        c.model = model(I(2));
        c.car = I(0);
        chars_[h] = c;
        out_i(ins.opcode == 0x0129 ? 3 : 4, h);
        return false;
    }
    case 0x009B: case 0x034F:                                     // DELETE_CHAR / REMOVE_CHAR_ELEGANTLY
        chars_.erase(I(0)), client_peds_.erase(I(0)), ped_cars_.erase(I(0));
        return false;
    case 0x0118:                                                  // IS_CHAR_DEAD
        if (I(0) == PLAYER_CHAR) return L >= 0 && vc_->GetPlayerHealth(L) <= 0;
        if (auto it = client_peds_.find(I(0)); it != client_peds_.end()) return !it->second;
        return !chars_.count(I(0));   // handle unknown to client_peds_: fall back as before
    case 0x00A0: {                                                // GET_CHAR_COORDINATES
        float x, y, z;
        entity_pos(I(0), x, y, z);
        out_f(1, x), out_f(2, y), out_f(3, z);
        return false;
    }
    case 0x0172: {                                                // GET_CHAR_HEADING
        float h = 0;
        if (I(0) == PLAYER_CHAR && L >= 0) h = vc_->GetPlayerHeading(L) / DEG2RAD;
        else if (auto it = chars_.find(I(0)); it != chars_.end()) h = it->second.heading;
        out_f(1, h);
        return false;
    }
    case 0x0173:                                                  // SET_CHAR_HEADING
        if (I(0) == PLAYER_CHAR && L >= 0) vc_->SetPlayerHeading(L, F(1) * DEG2RAD);
        else if (auto it = chars_.find(I(0)); it != chars_.end()) it->second.heading = F(1);
        return false;
    case 0x00DF: case 0x0449:                                     // IS_CHAR_IN_ANY_CAR / SITTING_IN_ANY_CAR
        if (I(0) == PLAYER_CHAR) return in_car(L);
        return chars_.count(I(0)) && chars_[I(0)].car != 0;
    case 0x00DB: case 0x0448:                                     // IS_CHAR_IN_CAR / SITTING_IN_CAR
        if (I(0) == PLAYER_CHAR) return in_car(L) && vc_->GetPlayerVehicleId(L) == vehicle(I(1));
        return chars_.count(I(0)) && chars_[I(0)].car == I(1);
    case 0x044B:                                                  // IS_CHAR_ON_FOOT
        if (I(0) == PLAYER_CHAR) return L >= 0 && !in_car(L);
        return chars_.count(I(0)) && chars_[I(0)].car == 0;
    case 0x056C: {                                                // IS_CHAR_IN_ANY_POLICE_VEHICLE
        if (I(0) == PLAYER_CHAR) return in_car(L) && LAW_ENFORCEMENT_MODELS.count(vc_->GetVehicleModel(vc_->GetPlayerVehicleId(L)));
        auto it = chars_.find(I(0));
        int32_t v = it != chars_.end() && it->second.car ? vehicle(it->second.car) : -1;
        return v >= 0 && LAW_ENFORCEMENT_MODELS.count(vc_->GetVehicleModel(v));
    }
    case 0x01D4: case 0x01D5:                                     // SET_CHAR_OBJ_ENTER_CAR_AS_PASSENGER/DRIVER
        if (I(0) == PLAYER_CHAR) {
            // The player cannot be driven by an objective: seat the leader.
            if (int32_t v = vehicle(I(1)); v >= 0 && L >= 0) vc_->PutPlayerInVehicle(L, v, ins.opcode == 0x01D4 ? 1 : 0, 1, 1);
        } else if (auto it = chars_.find(I(0)); it != chars_.end()) {
            it->second.car = I(1);   // virtual: instantly in
        }
        return false;
    case 0x01C2: case 0x01C5: return false;                       // MARK_CHAR_AS_NO_LONGER_NEEDED / DONT_REMOVE_CHAR
    // Ped objectives. A virtual ped has no AI, so a move order completes at
    // once (the script waits on its result); other orders are accepted and
    // count as passed. The player's char gets the matching server action.
    case 0x01D3: case 0x03E2: case 0x046B:                        // SET_CHAR_OBJ_LEAVE_CAR / LEAVE_ANY_CAR / FLEE_CAR
        if (I(0) == PLAYER_CHAR) {
            if (L >= 0) vc_->RemovePlayerFromVehicle(L);
        } else if (auto it = chars_.find(I(0)); it != chars_.end() && it->second.car) {
            float x, y, z;
            entity_pos(it->second.car, x, y, z);
            it->second.x = x + 2.0f, it->second.y = y, it->second.z = z, it->second.car = 0;
        }
        return false;
    case 0x0211: case 0x0239: case 0x0502:                        // SET_CHAR_OBJ_GOTO/RUN/SPRINT_TO_COORD
        if (auto it = chars_.find(I(0)); it != chars_.end()) it->second.x = F(1), it->second.y = F(2), it->second.car = 0;
        return false;
    case 0x01D1: case 0x01D2: case 0x04C2: {                      // SET_CHAR_OBJ_GOTO_CHAR/PLAYER_ON_FOOT, WALK_TO_CHAR
        auto it = chars_.find(I(0));
        float x, y, z;
        if (it != chars_.end() && entity_pos(ins.opcode == 0x01D2 ? PLAYER_CHAR : I(1), x, y, z))
            it->second.x = x + 1.0f, it->second.y = y, it->second.z = z, it->second.car = 0;
        return false;
    }
    case 0x0126: case 0x04FF: return true;                        // IS_CHAR_OBJECTIVE_PASSED / IS_CHAR_OBJ_NO_OBJ
    case 0x009F: case 0x00A9: case 0x0319: case 0x009C: return false;   // CHAR/CAR_SET_IDLE, SET_CHAR_RUNNING, CHAR_WANDER_DIR

    // -- cutscenes: no animation on a stock client (M5), only its clock ---------
    // The dialogue is timed by GET_CUTSCENE_TIME; the scene "ends" once the
    // subtitles have been quiet long enough to read the last one.
    case 0x02E7:                                                  // START_CUTSCENE
        // The player stays where the script put them: GTA streams around the
        // camera (CStreaming::Update reads TheCamera, and VC:MP only repoints
        // that read at its own camera), so a scene far from the player loads.
        cutscene_start_ = cutscene_said_ = std::max<uint32_t>(vm_.now, 1);
        return false;
    case 0x02E8: out_i(0, cutscene_start_ ? int32_t(vm_.now - cutscene_start_) : 0); return false;   // GET_CUTSCENE_TIME
    case 0x02E9: return !cutscene_start_ || vm_.now - cutscene_said_ > 6000;                         // HAS_CUTSCENE_FINISHED
    case 0x056A: return false;                                    // WAS_CUTSCENE_SKIPPED
    case 0x02EA:                                                  // CLEAR_CUTSCENE
        cutscene_start_ = 0, debug_stay = false;
        return false;
    case 0x02E4: case 0x0244: case 0x02E5: case 0x02E6: case 0x04BC: case 0x0525: case 0x0522:
        if (ins.info->num_outputs) out_i(A.size() - 1, record());   // LOAD/CREATE_CUTSCENE_OBJECT etc.
        return false;

    // -- no visible effect on a stock server, succeed quietly --------------------
    // -- fades: drawn by the coop client; the server keeps the clock ------------
    case 0x0169: fade_rgb_ = uint32_t(I(0) & 0xFF) << 16 | (I(1) & 0xFF) << 8 | (I(2) & 0xFF); return false;   // SET_FADING_COLOUR
    case 0x016A: fade(uint32_t(std::max(I(0), 0)), uint16_t(I(1))); return false;   // DO_FADE
    case 0x016B: return vm_.now < fade_end_;                      // GET_FADING_STATUS

    // -- restart points: main.scm registers these at startup; a dead player's
    // next spawn uses the closest one (world.on_player_death/on_player_spawn) --
    case 0x016C: hospital_restarts_.push_back({F(0), F(1), F(2), F(3)}); return false;   // ADD_HOSPITAL_RESTART
    case 0x016D: police_restarts_.push_back({F(0), F(1), F(2), F(3)}); return false;     // ADD_POLICE_RESTART:
        // stored for parity with SP, but unused -- VC:MP has no busted/arrest event to pick them for

    // -- mission audio: played by the coop clients ---------------------------
    case 0x03CF: return audio_command(ins, I(0), &A[1], 0, 0, 0);   // LOAD_MISSION_AUDIO
    case 0x03D0: case 0x03D1: case 0x03D2: case 0x040D:             // HAS_..._LOADED, PLAY, HAS_..._FINISHED, CLEAR
        return audio_command(ins, I(0), nullptr, 0, 0, 0);
    case 0x03D7: return audio_command(ins, I(0), nullptr, F(1), F(2), F(3));   // SET_MISSION_AUDIO_POSITION
    case 0x030C: case 0x030D: case 0x042C: case 0x02ED: return false;   // stats / totals
    case 0x0247: case 0x0249: case 0x038B: case 0x04E4: case 0x03CB: return false;   // streaming, collision, LOAD_SCENE

    // REMOVE_ANIMATION stays on the server: the peds a mission released keep
    // playing its anims (LAWYER4's rioters: RIOT_CHANT, RIOT_ANGRY_B...). With the
    // block gone, every attempt made VC:MP append "anim ... not loaded" to its
    // debuglog.txt, opening the file each time: ~1500 opens per 5 s and single-digit
    // fps near the rioters until they died (measured 2026-09-28). The block stays.
    case 0x04EF: return false;
    // -- no server-side equivalent: GTA's own traffic/ped population, gangs, roads
    // and streaming a dedicated server has no substitute for. Deliberate no-ops so
    // the log stops hiding them as gaps. ----------------------------------------
    // (zones, roads, gangs, threats and densities are CLIENT_COMMANDS now, M7 S1)
    case 0x03BF: return false;                                          // SET_EVERYONE_IGNORE_PLAYER: ambient ped AI / wanted system
    case 0x04F8: case 0x018D: case 0x018E: return false;                // ADD_SET_PIECE (scripted ambient gunfight), ADD/REMOVE_CONTINUOUS_SOUND (client-local audio object)
    case 0x01F7: case 0x01ED: return false;                             // SET_POLICE_IGNORE_PLAYER, CLEAR_CHAR_THREAT_SEARCH: ambient ped/cop AI
    case 0x02AB: case 0x02AC: return false;                             // SET_CHAR/CAR_PROOFS: GTA-client-only damage flags, no damage model here
    case 0x0395: {                                                      // CLEAR_AREA x y z radius flag
        // SP ClearExcitingStuffFromArea: the vehicles that CanBeDeleted go too, so
        // players' parked cars no longer block a mission's route (2026-09-28: GENERL3's
        // Cubans stopped at the players' cars). GTA's own peds are the clients'.
        // 2D, as SP: GENERL3 passes z 100 / 500 with radius 100 / 500.
        const float x = F(0), y = F(1), z = F(2), r = F(3);
        const int n = clear_cars([&](float vx, float vy, float) { return (vx - x) * (vx - x) + (vy - y) * (vy - y) < r * r; });
        if (n) log("[coop] CLEAR_AREA (%.0f, %.0f, %.0f) r %.0f in '%s': %d vehicle(s) cleared", x, y, z, r, t.name.c_str(), n);
        return false;
    }
    case 0x042B: return false;                                          // CLEAR_AREA_OF_CHARS: peds live in the clients' games
    case 0x03F4: case 0x0481: case 0x0482: return false;                // SET_ALL_CARS_CAN_BE_DAMAGED, SET_ENTER_CAR_RANGE_MULTIPLIER, SET_THREAT_REACTION_RANGE_MULTIPLIER: GTA-client AI/damage tuning
    case 0x03B7: return false;                                          // SWITCH_WORLD_PROCESSING: CWorld::bProcessCutsceneOnly, a client-side render/physics gate
    case 0x043C: return false;                                          // SET_MUSIC_DOES_FADE: the clients' own radio/front-end audio
    case 0x04E3: return false;                                          // SET_PLAYER_MOOD: the player ped's voice lines
    case 0x0335:                                                        // SET_FREE_RESPRAYS: our charge, and the clients' "no money" check
        free_resprays_ = I(0) != 0;
        exec_all(0x0335, {I(0)});   // ponytail: a player joining during GENERL1 pays; journal it if that matters
        return false;
    case 0x0329: {                                                      // HAS_RESPRAY_HAPPENED: reported by the clients (GARAGE_EVENT)
        auto it = garages_.find(I(0));
        if (it == garages_.end() || !it->second.resprayed) return false;
        it->second.resprayed = false;
        return true;
    }
    case 0x040C: return false;                                          // IS_GERMAN_GAME: the game files are the English ones
    // On-screen counters watch a script variable in the game's own ScriptSpace:
    // send_hud mirrors the value into the same global on each client.
    case 0x0150: case 0x03C4: case 0x04F7:   // DISPLAY_ONSCREEN_COUNTER var type; _WITH_STRING var type text; NTH_: var type slot text
        if (A[0].type == scm::GLOBAL_VAR && counters_.size() < 4 &&
            std::none_of(counters_.begin(), counters_.end(), [&](const Counter& c) { return c.offset == A[0].i; }))
            counters_.push_back({A[0].i, I(1), ins.opcode == 0x0150 ? std::string() : std::string(A[ins.opcode == 0x04F7 ? 3 : 2].text),
                                 ins.opcode == 0x04F7 ? std::clamp(I(2) - 1, 0, 3) : 0});
        return false;
    case 0x0151:                                                  // CLEAR_ONSCREEN_COUNTER
        std::erase_if(counters_, [&](const Counter& c) { return c.offset == A[0].i; });
        return false;
    case 0x0318:                                                        // REGISTER_MISSION_PASSED
        last_mission_ = A[0].text;
        if (missions_passed_.insert(A[0].text).second)
            log("[coop] mission passed: %s (%zu so far)", A[0].text, missions_passed_.size());
        return false;
    // M6 saves: the file is built after this tick (main.cpp on_frame -> saves.cpp),
    // while the thread waits at the WAIT 0 after this command, as in SP (ip 0x12D60).
    case 0x03D8:                                                        // ACTIVATE_SAVE_MENU
        save_request_ = saver_ >= 0 && vc_->IsPlayerConnected(saver_) ? saver_ : L;
        saver_ = -1;
        log("[coop] ACTIVATE_SAVE_MENU in '%s': a save for player %d", t.name.c_str(), *save_request_);
        return false;
    case 0x03D9: return !save_request_;                                 // HAS_SAVE_GAME_FINISHED
    case 0x03A1:                                                        // DRAW_SPHERE: the script redraws it every frame
        draw_sphere(F(0), F(1), F(2), F(3));
        return false;
    case 0x03BA: {                                                      // CLEAR_AREA_OF_CARS
        // SP clears the box of vehicles so a mission can stage its own; a
        // vehicle with someone in it stays, and so do the mission's own cars.
        float x1 = std::min(F(0), F(3)), x2 = std::max(F(0), F(3));
        float y1 = std::min(F(1), F(4)), y2 = std::max(F(1), F(4));
        float z1 = std::min(F(2), F(5)), z2 = std::max(F(2), F(5));
        clear_cars([&](float x, float y, float z) { return x >= x1 && x <= x2 && y >= y1 && y <= y2 && z >= z1 && z <= z2; });
        return false;
    }
    // The camera is the server's (SetCameraPosition for everyone), so the
    // game's own interpolation between script camera positions never runs.
    case 0x0460: return false;                                          // SET_INTERPOLATION_PARAMETERS
    case 0x0317: return false;                                          // REGISTER_MISSION_GIVEN: a stat we keep none of
    case 0x058E: return false;                                          // SET_SHORTCUT_DROPOFF_POINT_FOR_MISSION: no shortcut taxi
    // Deliberately NOT routed to the clients: the game's
    // RemoveEverythingFromTheWorldForTheBiggestFuckoffCutsceneEver deletes every
    // car and ped, which on a client means VC:MP's own vehicles and players.
    case 0x0545: return false;                                          // REMOVE_EVERYTHING_FOR_HUGE_CUTSCENE
    // FLASH_HUD_OBJECT and SET_RADIO_CHANNEL now go to the coop clients; without
    // one there is nothing to flash or tune, so they fall through as no-ops.
    case 0x0418: case 0x0382: case 0x0392: return false;                // SET_OBJECT_DRAW_LAST/_COLLISION/_DYNAMIC: client-local rendering/physics flags
    case 0x0566: return false;                                          // SET_OBJECT_AREA_VISIBLE: client-local interior rendering, same as above
    case 0x057A: return false;                                          // SET_MAXIMUM_NUMBER_OF_CARS_IN_GARAGE: hideout car storage, none here
    // Garages: server state (see Garage), doors on the clients. Not in
    // CLIENT_COMMANDS: a client's SET_GARAGE answer would overwrite the handle.
    case 0x0219: {                                                      // SET_GARAGE x1 y1 z1 x2 y2 x3 y3 z2 type
        int32_t h = record();
        Garage& g = garages_[h] = Garage{F(0), F(1), F(2), F(3), F(4), F(5), F(6), F(7), I(8)};
        garage_start(g);
        out_i(9, h);
        return false;
    }
    case 0x03BB: case 0x03DA: case 0x0360: case 0x0361: case 0x03B0: case 0x03B1: case 0x021B: case 0x021C: case 0x02FA:
    case 0x03D4: {
        auto it = garages_.find(I(0));
        if (it == garages_.end()) return false;
        Garage& g = it->second;
        switch (ins.opcode) {
        case 0x03BB: g.rotating = true, g.dirty = true; return false;   // SET_ROTATING_GARAGE_DOOR
        case 0x03DA: g.no_camera = true, g.dirty = true; return false;  // NO_SPECIAL_CAMERA_FOR_THIS_GARAGE
        case 0x0360:                                                    // OPEN_GARAGE [SP OpenThisGarage]
            if (g.state == 0 || g.state == 2 || g.state == 5) g.state = 3, g.door_until = now_ + GARAGE_DOOR_MS, g.dirty = true;
            return false;
        case 0x0361:                                                    // CLOSE_GARAGE [SP CloseThisGarage]
            if (g.state == 1 || g.state == 3)
                g.state = 2, g.door_until = now_ + GARAGE_DOOR_MS, g.closing_with_target = false, g.dirty = true;
            return false;
        case 0x03B0: return g.state == 1 || g.state == 4;               // IS_GARAGE_OPEN
        case 0x03B1: return g.state == 0;                               // IS_GARAGE_CLOSED
        case 0x021B:                                                    // SET_TARGET_CAR_FOR_MISSION_GARAGE
            g.target = vehicle(I(1)) >= 0 ? I(1) : 0;
            if (g.target && g.state == 5) g.state = 0;
            return false;
        case 0x021C: return g.state == 5;                               // IS_CAR_IN_MISSION_GARAGE [SP HasCarBeenDroppedOffYet]
        case 0x03D4: {                                                  // HAS_IMPORT_GARAGE_SLOT_BEEN_FILLED garage slot(1..6)
            const int list = collect_list(g.type);
            return list >= 0 && I(1) >= 1 && I(1) <= 6 && (cars_collected_[list] >> (I(1) - 1) & 1);
        }
        case 0x02FA:                                                    // CHANGE_GARAGE_TYPE [SP ChangeGarageType: any type starts closed]
            g.type = I(1), g.state = 0, g.dirty = true;
            log("[coop] garage %d is now type %d", it->first, g.type);
            return false;
        }
        return false;
    }
    case 0x058D: case 0x0314: case 0x0408: return false;                // SET_SHORTCUT_PICKUP_POINT, SET_UNIQUE_JUMPS_TOTAL, SET_TOTAL_NUMBER_OF_KILL_FRENZIES: CStats bookkeeping
    case 0x024A:                                                        // GRAB_PHONE: no phone-call system
        out_i(2, -1);   // the phone handle: -1, not whatever the variable held
        return false;

    case 0x0596: case 0x0445: return false;   // IS_PLAYER_IN_SHORTCUT_TAXI, ARE_ANY_CAR_CHEATS_ACTIVATED: no server-side state to check, always false [SP]

    case 0x058C: out_f(0, 0.0f); return false;   // GET_PROGRESS_PERCENTAGE: SP reads it from CStats; we keep no stats. ponytail: always reports 0%, wire to a real tally if a completion % matters

    default: break;
    }

    // Remaining ped orders (kill, flee, guard, follow, ...): accepted, no AI.
    if (std::strncmp(ins.info->name, "SET_CHAR_OBJ_", 13) == 0) return false;

    if (reported_.insert(ins.opcode).second) {
        // A command the coop clients run (CLIENT_COMMANDS) already did its work
        // there; what happens here is only the fallback for players without the
        // client. Saying "not implemented" about those hid the real gaps.
        const bool on_clients = client_side(t, ins);   // also the ped/car commands routed by their handle
        log(on_clients ? "[coop] %04X %s: the coop clients run it; no server fallback"
                       : "[coop] not implemented yet: %04X %s",
            ins.opcode, ins.info->name);
    }
    return scm::stub_world(vm_, t, ins);
}

}  // namespace coop
