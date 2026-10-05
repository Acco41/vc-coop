// World: Debug and test commands: /learnkeys, /keylog, /unstuck, /ped, /crowd, /clienttest, the /cleanup .. /sound family, /garages, /pickups.
#include "world_internal.hpp"

namespace coop {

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

// /bust [ID]: a street cop 8 units in front of player ID (default: the asker),
// in that player's game only, with the team at 1 star at least: SP's cop AI
// (CREATE_CHAR PEDTYPE_COP + MI_COP is a CCopPed) chases and arrests, so a
// bust can be tested without a crime spree. Needs /police on.
void World::debug_bust(int32_t asker, int32_t player) {
    using namespace coop_protocol;
    float x, y, z;
    if (!police_) {
        vc_->SendClientMessage(asker, 0xFF8080FF, "/bust needs /police on.");
        return;
    }
    if (!coop_clients || !coop_clients->count(player) || !pos_of(player, x, y, z)) {
        vc_->SendClientMessage(asker, 0xFF8080FF, "/bust: player %d is not a spawned coop client.", player);
        return;
    }
    if (team_wanted_ < 1) set_team_wanted(1, "/bust");
    constexpr uint32_t COP_KEY = 0xFFFFFF10;   // not a script variable
    constexpr int32_t PEDTYPE_COP = 6, MI_COP = 1;
    auto bits = [](float f) { int32_t v; std::memcpy(&v, &f, 4); return v; };
    const float h = vc_->GetPlayerHeading(player);
    std::string msg;
    put(msg, uint32_t(0)), put(msg, uint16_t(0x0247)), msg += char(1), msg += char(ARG_VALUE), put(msg, MI_COP);   // REQUEST_MODEL
    send_client(player, EXEC, msg);
    msg.clear();
    put(msg, uint32_t(0)), put(msg, uint16_t(0x038B)), msg += char(0);   // LOAD_ALL_MODELS_NOW
    send_client(player, EXEC, msg);
    msg.clear();
    put(msg, uint32_t(0)), put(msg, uint16_t(0x009A)), msg += char(6);   // CREATE_CHAR type model x y z -> handle
    for (int32_t v : {PEDTYPE_COP, MI_COP, bits(x - 8.0f * std::sin(h)), bits(y + 8.0f * std::cos(h)), bits(z)})
        msg += char(ARG_VALUE), put(msg, v);
    msg += char(ARG_OUT), put(msg, COP_KEY);
    send_client(player, EXEC, msg);
    log("[coop] debug: player %d sent a cop to bust player %d (team wanted %d)", asker, player, team_wanted_);
    vc_->SendClientMessage(asker, 0xFFFF00FF, "A cop is coming for player %d.", player);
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

// /warp: every place on the radar, numbered: the mission's blips (blipped pickups
// included) first, then the contact points and radar icons (what they are, and the area).
// /warp N or /warp PLACE (part of the description): the team there.
void World::debug_warp(int32_t player, const std::string& arg) {
    // CRadar's sprite ids (RADAR_SPRITE_*), as the icons show them.
    static const char* const SPRITE[] = {"", "", "", "", "Avery", "Biker", "Cortez", "Diaz", "Kent Paul", "Ken Rosenberg",
                                         "Phil", "Biker bar", "Boatyard", "Malibu", "Cuban", "Film studio", "Ammu-Nation",
                                         "Haitian", "Hardware store", "Safehouse", "Strip club", "Ice cream factory",
                                         "Kaufman Cabs", "Love Fist", "Print works", "Property for sale", "Sunshine Autos",
                                         "Pay 'N' Spray", "Clothes shop", "Tommy", "Phone"};
    static const char* const KIND[] = {"Mission marker", "Mission car", "Mission ped", "Mission object", "Mission pickup"};
    struct Place { float x, y, z; std::string name; };
    std::vector<Place> mission_places, places;
    for (const auto& [h, b] : blips_) {
        float x = b.x, y = b.y, z = b.z;
        if (b.kind != 0 && !entity_pos(b.target, x, y, z)) continue;
        const std::string where = " (" + zone_name(x, y) + ")";
        if (b.sprite > 0 && b.sprite < int32_t(std::size(SPRITE)) && *SPRITE[b.sprite])
            places.push_back({x, y, z, SPRITE[b.sprite] + std::string(b.contact ? " mission" : "") + where});
        else if (b.contact)
            places.push_back({x, y, z, "Mission start" + where});
        else if (b.kind == 4) {   // a blipped pickup (GENERL3's Ruger): which one
            auto pk = pickups_.find(b.target);
            const int32_t w = pk != pickups_.end() ? weapon_for_model(pk->second.model) : 0;
            mission_places.push_back({x, y, z, (w > 0 && w < 37 ? "Pickup, weapon " + std::to_string(w) : std::string("Pickup")) + where});
        } else if (b.mission || b.kind != 0)
            mission_places.push_back({x, y, z, KIND[std::clamp(b.kind, 0, 4)] + where});
    }
    places.insert(places.begin(), mission_places.begin(), mission_places.end());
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
        vc_->SendClientMessage(player, 0xFFFF00FF, "/warp N or /warp WORDS (e.g. /warp avery) brings the team there.");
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
        vc_->SendClientMessage(player, 0xFFFF00FF, "%u %.24s: hp %.0f ar %.0f, team %d, %s, %s, %s", p, nick,
                               vc_->GetPlayerHealth(int32_t(p)), vc_->GetPlayerArmour(int32_t(p)), vc_->GetPlayerTeam(int32_t(p)), where, car,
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

}  // namespace coop
