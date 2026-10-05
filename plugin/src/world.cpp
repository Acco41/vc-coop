#include "world_internal.hpp"

namespace coop {

namespace {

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

// ---- coop client messages (shared/coop_protocol.hpp) ----------------------
// Stock clients ignore the script data.

void World::send_client(int32_t player, uint8_t type, const std::string& payload) {
    const std::string msg = coop_protocol::frame(type, payload);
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

// Busted (2026-10-01): the client's game restarted its player at a police
// station at 100 HP with no VC:MP respawn, and the server kept the last reported
// HP. The leader's arrest fails the mission and clears the stars, as his death
// does (SP's death-arrest; ArrestPlayer's restart Resets the wanted level).
void World::on_player_busted(int32_t player) {
    vc_->SetPlayerHealth(player, 100.0f);
    log("[coop] player %d busted: health 100 on the server", player);
    if (player != leader_) return;
    const std::string failed = vm_.deatharrest();
    if (!failed.empty()) log("[coop] leader %d busted: mission '%s' failed (death-arrest)", player, failed.c_str());
    set_team_wanted(0, "the leader was busted");
    respray_wanted_ = 0, respray_at_ = 0;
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
    if (a == vehicle_alias_.end() && std::any_of(vehicle_alias_.begin(), vehicle_alias_.end(), [&](const auto& e) { return e.second == id; }))
        return -1;   // a stale handle: its id belongs to a newer car's handle (new_handle)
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
    if (a == object_alias_.end() && std::any_of(object_alias_.begin(), object_alias_.end(), [&](const auto& e) { return e.second == h - OBJECT_BASE; }))
        return -1;   // a stale handle (new_handle)
    return a != object_alias_.end() ? a->second : h - OBJECT_BASE;
}

// The handle of a new server entity: base + id, unless a loaded entity (M6)
// holds that key under another id; then a key from the alias range
// base + 0x4000.., which no server id reaches.
int32_t World::new_handle(std::map<int32_t, int32_t>& alias, int32_t base, int32_t id) {
    // A handle aliased to this id (the old one of a deleted entity) no longer names it.
    std::erase_if(alias, [&](const auto& e) { return e.second == id; });
    // A reused id gets a fresh handle: a script may still hold the plain one of the
    // entity that had the id before, and SP's handles carry a generation, so a
    // stale handle never names a new entity (2026-10-01, GENERL3: DELETE_CAR on the
    // exploded Diaz car's variable deleted the new Cholo car on its id, with its
    // driver, and the mission waited for him for ever).
    if (!alias.count(base + id) && handed_out_.insert(base + id).second) return base + id;
    int32_t h = base + 0x4000;
    while (alias.count(h) || handed_out_.count(h)) ++h;
    handed_out_.insert(h);
    alias[h] = id;
    return h;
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
    // A script that prints in a loop shows one text in SP (BARON2's heli lines, every frame); here each
    // print went to every player (3208 of one line in bot run 105). The same message again within 4 s
    // is dropped.
    static std::map<std::string, uint32_t> recent;
    const std::string key = std::to_string(type) + '|' + std::to_string(player) + '|' + s;
    if (auto it = recent.find(key); it != recent.end() && now_ - it->second < 4000) return;
    recent[key] = now_;
    if (recent.size() > 256) std::erase_if(recent, [&](const auto& e) { return now_ - e.second >= 4000; });
    vc_->SendGameMessage(player, type, "%s", s.c_str());
    if (player == -1 && type == MSG_SUBTITLE) last_subtitle_ = s;
    if (player == -1 && type == MSG_HELP) last_help_ = s;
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
    send_blips();
    // VC:MP's stand-in blips follow their entity (refresh_blip).
    if (now_ms - blips_refreshed_ >= 1000) {
        server_census();
        blips_refreshed_ = now_ms;
        // A request whose thread ended (a mission killed) is never answered for it.
        std::erase_if(pending_, [&](const auto& e) {
            return std::none_of(vm_.threads.begin(), vm_.threads.end(), [&](const auto& t) { return t->alive && t->id == e.first; });
        });
        for (auto& [h, b] : blips_) refresh_blip(b);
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
    exec_all(0x015A, {});       // RESTORE_CAMERA: a POINT_CAMERA_AT_CHAR the script never undid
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

// Once a second: VC:MP reporter changes of the story's cars; once a minute the
// line (docs/SERVER_AUTHORITY_RESEARCH.md, first steps).
void World::server_census() {
    for (int32_t v : script_cars_) {
        const int32_t src = vc_->GetVehicleSyncSource(v);
        auto [it, fresh] = car_reporter_.try_emplace(v, src);
        if (!fresh && it->second != src) ++reporter_changes_, it->second = src;
    }
    std::erase_if(car_reporter_, [&](const auto& e) { return !script_cars_.count(e.first); });
    if (now_ - census_at_ < 60000) return;
    census_at_ = now_;
    log("[coop] server census: %u client answers waited for, avg %u ms, max %u ms (%04X); %zu script cars, %d reporter changes",
        exec_waits_, exec_waits_ ? exec_wait_sum_ / exec_waits_ : 0u, exec_wait_max_, exec_wait_op_, car_reporter_.size(), reporter_changes_);
    exec_waits_ = exec_wait_sum_ = exec_wait_max_ = 0, exec_wait_op_ = 0, reporter_changes_ = 0;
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

// ---- commands -------------------------------------------------------------

// Every vehicle the story makes goes through here, so main.cpp can forget a
// server id it had as an ambient car: VC:MP reuses ids, and a stale ambient id
// let SP's removal rule delete ASSIN1's target car (2026-09-26 run).
int32_t World::create_vehicle(int32_t model, int32_t world, float x, float y, float z, float angle, int32_t c1, int32_t c2) {
    const int32_t id = vc_->CreateVehicle(model, world, x, y, z, angle, c1, c2);
    if (id >= 0 && vehicle_created) vehicle_created(id);
    forget_car(id), standins_.erase(id);   // a reused id: no marks left from its last car (a released one would be swept)
    // ... nor the car-generator marks of a cleared car that had the id (a stale one
    // would hide or bring back this car; 2026-10-02 run, GENERL3's Diaz car 89).
    cleared_cargens_.erase(id);
    for (auto& [h, g] : cargens_)
        if (g.vehicle == id && id >= 0) g.vehicle = -1;
    return id;
}

bool World::call(scm::Thread& t, const scm::Instruction& ins) {
    CALL_LOCALS
    const int32_t L = leader();   // once: a leader change logs and tells everyone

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

    // The domain handlers (world_*.cpp); their cases are disjoint, so the order
    // only saves time: the most frequent first. What none has is below.
    if (auto r = call_player(t, ins, L)) return *r;
    if (auto r = call_entities(t, ins, L)) return *r;
    if (auto r = call_chars(t, ins, L)) return *r;
    if (auto r = call_hud(t, ins, L)) return *r;
    if (auto r = call_pickups(t, ins, L)) return *r;
    if (auto r = call_garages(t, ins, L)) return *r;

    switch (ins.opcode) {
    case 0x00D8: if (t.is_mission) mission_cleanup(); return false;   // MISSION_HAS_FINISHED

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

    // -- clock, weather, effects ----------------------------------------------
    case 0x00BF: out_i(0, vc_->GetHour()), out_i(1, vc_->GetMinute()); return false;   // GET_TIME_OF_DAY
    case 0x00C0: vc_->SetHour(I(0)), vc_->SetMinute(I(1)); return false;               // SET_TIME_OF_DAY
    case 0x01B5: case 0x01B6: vc_->SetWeather(I(0)); return false;                     // FORCE_WEATHER(_NOW)
    case 0x01B7: return false;                                                         // RELEASE_WEATHER
    case 0x020C: case 0x0565: vc_->CreateExplosion(WORLD_ID, I(3), F(0), F(1), F(2), -1, 0); return false;   // ADD_EXPLOSION(_NO_SOUND)

    // -- cutscenes: no animation on a stock client (M5), only its clock ---------
    // The dialogue is timed by GET_CUTSCENE_TIME; the scene "ends" once the
    // subtitles have been quiet long enough to read the last one.
    case 0x02E7:                                                  // START_CUTSCENE
        // The player stays where the script put them: GTA streams around the
        // camera (CStreaming::Update reads TheCamera, and VC:MP only repoints
        // that read at its own camera), so a scene far from the player loads.
        cutscene_start_ = cutscene_said_ = std::max<uint32_t>(vm_.now, 1);
        cutscene_skipped_ = false;
        return false;
    // Skipped (CUTSCENE_SKIP): its clock jumps past every subtitle, as SP's skip sets it to the end.
    case 0x02E8: out_i(0, !cutscene_start_ ? 0 : cutscene_skipped_ ? 10000000 : int32_t(vm_.now - cutscene_start_)); return false;   // GET_CUTSCENE_TIME
    case 0x02E9: return !cutscene_start_ || cutscene_skipped_ || vm_.now - cutscene_said_ > 6000;    // HAS_CUTSCENE_FINISHED
    case 0x056A: return cutscene_skipped_;                        // WAS_CUTSCENE_SKIPPED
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
    case 0x042B: return false;                                          // CLEAR_AREA_OF_CHARS: peds live in the clients' games
    case 0x03F4: case 0x0481: case 0x0482: return false;                // SET_ALL_CARS_CAN_BE_DAMAGED, SET_ENTER_CAR_RANGE_MULTIPLIER, SET_THREAT_REACTION_RANGE_MULTIPLIER: GTA-client AI/damage tuning
    case 0x03B7: return false;                                          // SWITCH_WORLD_PROCESSING: CWorld::bProcessCutsceneOnly, a client-side render/physics gate
    case 0x043C: return false;                                          // SET_MUSIC_DOES_FADE: the clients' own radio/front-end audio
    case 0x04E3: return false;                                          // SET_PLAYER_MOOD: the player ped's voice lines
    case 0x040C: return false;                                          // IS_GERMAN_GAME: the game files are the English ones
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
    case 0x058D: case 0x0314: case 0x0408: return false;                // SET_SHORTCUT_PICKUP_POINT, SET_UNIQUE_JUMPS_TOTAL, SET_TOTAL_NUMBER_OF_KILL_FRENZIES: CStats bookkeeping
    case 0x024A:                                                        // GRAB_PHONE: no phone-call system
        out_i(2, -1);   // the phone handle: -1, not whatever the variable held
        return false;

    case 0x035D: return false;   // MAKE_OBJECT_TARGETTABLE: the object is a VC:MP object, no game object to lock on to (no ARG_OBJECT). ponytail: not targettable
    case 0x03C5: {   // CREATE_RANDOM_CAR_FOR_CAR_PARK x y z heading [SP: a random loaded model, up to 30 random cars]
        // ponytail: a plain car from a fixed list (VC:MP has no loaded-models list); out of sight it
        // goes, as SP's random cars (unneeded_cars_).
        static const int32_t MODELS[] = {140, 142, 151, 169, 175, 197};   // Manana, Esperanto, Washington, Stallion, Admiral, Oceanic
        // z is the ground: lift the car by its model's base, as CREATE_CAR does (they were half sunk, 2026-10-05).
        const int32_t m = MODELS[std::rand() % 6];
        const int32_t v = create_vehicle(m, WORLD_ID, F(0), F(1), F(2) + vehicle_base_[m], F(3) * DEG2RAD, -1, -1);
        if (v >= 0) unneeded_cars_.insert(v);
        return false;
    }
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
