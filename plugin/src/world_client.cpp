// World: Commands run by the coop clients (EXEC routing, journal), their answers, mission audio, the ped sync relay.
#include "world_internal.hpp"

namespace coop {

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

// Peds live in the clients' games: every command with a ped handle runs there.
// Commands on the player's own char stay on the server (VC:MP owns the
// player), except checks the server cannot answer, which the leader's client
// answers for its own player.
bool World::client_side(scm::Thread& t, const scm::Instruction& ins) {
    if (ins.opcode == 0x01FA) return frenzy_on_ && coop_clients && coop_clients->count(frenzy_player_);   // READ_KILL_FRENZY_STATUS
    if (CLIENT_COMMANDS.count(ins.opcode)) return true;
    // Every blip is the server's (RADAR_RESEARCH S5): char blips too, by the ped's
    // key; each coop client draws the table itself (BLIPS).
    if (ins.opcode == 0x0187 || ins.opcode == 0x0162) return false;   // ADD_BLIP_FOR_CHAR(_OLD)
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
    if (ins.opcode == 0x041E) {   // SET_RADIO_CHANNEL: see script_radio
        // SetRadioChannelByScript (1.0 0x5FC980) turns 9 (the MP3 player) into 10, city
        // ambience: no radio. VC:MP never applies the game's script station (client log
        // 2026-10-05: "by script 1" held all run); the car's VC:MP radio decides.
        script_radio_ = vm_.get_int(t, ins.args[0]) == 9 ? 10 : vm_.get_int(t, ins.args[0]);
        script_radio_at_ = now_;
        if (const int32_t L = leader(); L >= 0 && in_car(L)) {   // already in the car: now
            const int32_t v = vc_->GetPlayerVehicleId(L);
            vc_->SetVehicleRadio(v, script_radio_);
            const uint8_t locked = vc_->GetVehicleOption(v, vcmpVehicleOptionRadioLocked);   // pushes it (main.cpp sync_vehicle_radio)
            vc_->SetVehicleOption(v, vcmpVehicleOptionRadioLocked, !locked), vc_->SetVehicleOption(v, vcmpVehicleOptionRadioLocked, locked);
        }
    }
    const auto& A = ins.args;
    const size_t outs = ins.info->num_outputs;
    const bool wants_reply = ins.info->is_condition || outs;
    auto key = [&](const scm::Arg& a) {
        return a.type == scm::GLOBAL_VAR ? uint32_t(a.i) : 0x80000000u | t.id << 5 | uint32_t(a.i);
    };

    // ATTACH_CHAR_TO_OBJECT ped object x y z ...: the object is a VC:MP object, no script object in
    // the games (there is no ARG_OBJECT), so the attach found nothing there. COL_5's Colonel stood in
    // the sea by his yacht and drowned (bot run 96, "The Colonel is dead!"). The ped goes where the
    // attach would hold it, frozen. ponytail: right for a still object (the yacht); a moving one needs
    // the attach itself (the object in the games' pools).
    if (ins.opcode == 0x04F4 && A.size() >= 5) {
        float x, y, z, rx = 0, ry = 0, rz = 0;
        if (const int32_t o = object(vm_.get_int(t, A[1])); o >= 0 && vc_->GetObjectPosition(o, &x, &y, &z) == vcmpErrorNone) {
            vc_->GetObjectRotationEuler(o, &rx, &ry, &rz);
            const float ox = vm_.get_float(t, A[2]), oy = vm_.get_float(t, A[3]), oz = vm_.get_float(t, A[4]);
            const float c = std::cos(rz), s = std::sin(rz);
            auto real = [](float v) { scm::Arg a{scm::FLOAT}; a.f = v; return a; };
            scm::Instruction m = ins;
            m.opcode = 0x00A1, m.info = scm::op_info(0x00A1);   // SET_CHAR_COORDINATES (it adds the ped's base height)
            m.args = {A[0], real(x + ox * c - oy * s), real(y + ox * s + oy * c), real(z + oz - 1.0f)};
            bool ignored;
            remote(t, m, ignored);
            scm::Arg on{scm::INT8};
            on.i = 1;
            m.opcode = 0x04D7, m.info = scm::op_info(0x04D7);   // FREEZE_CHAR_POSITION
            m.args = {A[0], on};
            remote(t, m, ignored);
            log("[coop] ATTACH_CHAR_TO_OBJECT: ped put on object %d at %.1f %.1f %.1f and frozen", o, x + ox * c - oy * s,
                y + ox * s + oy * c, z + oz);
            return true;
        }
    }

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
        // Measurement (docs/SERVER_AUTHORITY_RESEARCH.md): how long the story waits
        // for a client's answer, logged each minute by server_census.
        if (const uint32_t waited = vm_.now - p.sent; ++exec_waits_, exec_wait_sum_ += waited, waited > exec_wait_max_)
            exec_wait_max_ = waited, exec_wait_op_ = ins.opcode;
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
                put(body, VEHICLE_BASE + car);   // the server id, as the clients' +0x1D2 stamp; not the script's handle (an alias after a reused id)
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
    // And on with the scene: VC:MP writes m_WideScreenOn from that option (client
    // log), so a scene with the option off showed the HUD (INTRO's INT_A, 2026-10-05).
    if (ins.opcode == 0x02E7)   // START_CUTSCENE
        for (int32_t p : players()) vc_->SetPlayerOption(p, vcmpPlayerOptionWidescreen, 1);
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
        float xyz[3];
        std::memcpy(xyz, rec + 4, 12);
        ped_pos_[s->second] = {xyz[0], xyz[1], xyz[2]};   // where its blip goes on a client without the ped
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
    if (!(key & 0x40000000u) && player != leader()) return;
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


std::optional<bool> World::call_chars(scm::Thread& t, const scm::Instruction& ins, [[maybe_unused]] int32_t L) {
    CALL_LOCALS
    switch (ins.opcode) {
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

    default: return std::nullopt;
    }
}

}  // namespace coop
