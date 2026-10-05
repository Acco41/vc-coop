// World: Garages (docs/GARAGES_RESEARCH.md).
#include "world_internal.hpp"

namespace coop {

// ---- garages (docs/GARAGES_RESEARCH.md) -------------------------------------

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
            if (g.type == 1 && v >= 0) {   // measurement: why a drop-off garage stays open (COL_4 bot runs 112/119)
                static std::map<int32_t, uint32_t> said;
                if (now_ - said[h] > 5000) {
                    said[h] = now_;
                    std::string where;
                    for (const Near& n : near)
                        where += " p" + std::to_string(n.id) + (g.inside(n.x, n.y, n.z, 2.0f) ? " within 2 u" : " out") + (n.car == v ? " (in it)" : "");
                    log("[coop] garage %d open: target car %d at %.1f %.1f %.1f, inside %d, someone in it %d, all players out %d;%s", h, v, vx,
                        vy, vz, int(target_inside), int(anyone_in_target), int(all_outside), where.c_str());
                }
            }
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

void World::on_client_hello(int32_t p) { send_garages(p, true), send_wanted(p), send_blips(p); }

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


std::optional<bool> World::call_garages(scm::Thread& t, const scm::Instruction& ins, [[maybe_unused]] int32_t L) {
    CALL_LOCALS
    switch (ins.opcode) {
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
    default: return std::nullopt;
    }
}

}  // namespace coop
