// World: Vehicle and object events, stand-ins, car checks, CLEAR_AREA car clearing, car generators.
#include "world_internal.hpp"

namespace coop {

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
        if (e[14] & 4) {   // a real story car the leader's AI drives: followed while nobody syncs it
            // (GENERL3 run 62: the follower let the first Haitian car go, it passed its waypoint
            // unseen and the second wave never came)
            const int32_t src = vc_->GetVehicleSyncSource(v);
            if (script_cars_.count(v) && (src < 0 || !vc_->IsPlayerConnected(src)) && std::isfinite(xyz[0]) &&
                std::isfinite(xyz[1]) && std::isfinite(xyz[2]))
                vc_->SetVehiclePosition(v, xyz[0], xyz[1], xyz[2], 0), follow_car(v, xyz);
            continue;
        }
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
            vc_->SetVehiclePosition(v, xyz[0], xyz[1], xyz[2], 0), follow_car(v, xyz);
        }
    }
}

void World::follow_car(int32_t v, const float* xyz) {
    auto [it, fresh] = followed_cars_.try_emplace(v, FollowedCar{xyz[0], xyz[1], xyz[2], now_, 0.0f});
    FollowedCar& f = it->second;
    if (fresh || now_ - f.at < 100) return;   // two reports at least 0.1 s apart
    const float dt = (now_ - f.at) / 1000.0f;
    f.speed = dt > 2.0f ? 0.0f : std::sqrt((xyz[0] - f.x) * (xyz[0] - f.x) + (xyz[1] - f.y) * (xyz[1] - f.y) +
                                           (xyz[2] - f.z) * (xyz[2] - f.z)) / dt;   // units per second
    f.x = xyz[0], f.y = xyz[1], f.z = xyz[2], f.at = now_;
}

void World::drop_standin(int32_t v) {
    if (!standins_.erase(v)) return;
    std::string id(2, char(0));
    id[0] = char(v), id[1] = char(v >> 8);
    send_all(coop_protocol::STANDIN_DROP, id);
}

void World::on_vehicle_respawn(int32_t v) {
    // Measurement (2026-10-02, GENERL3: Diaz's car respawned in both games and his men
    // in it were lost): any respawn of a story car that did not explode.
    if (!exploded_cars_.count(v) && script_cars_.count(v))
        log("[coop] script car %d (handle 0x%X) respawned by VC:MP; the games lose its occupants", v, vehicle_handle(v));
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


std::optional<bool> World::call_entities(scm::Thread& t, const scm::Instruction& ins, [[maybe_unused]] int32_t L) {
    CALL_LOCALS
    switch (ins.opcode) {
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
    case 0x03F3: {                                                // GET_CAR_COLOURS
        int32_t c1 = 0, c2 = 0;
        if (int32_t v = vehicle(I(0)); v >= 0) vc_->GetVehicleColour(v, &c1, &c2);
        out_i(1, c1), out_i(2, c2);
        return false;
    }
    case 0x00AA: {                                                // GET_CAR_COORDINATES
        float x, y, z;
        entity_pos(I(0), x, y, z);
        out_f(1, x), out_f(2, y), out_f(3, z);
        return false;
    }
    case 0x00AB: {                                                // SET_CAR_COORDINATES
        // z <= -100: on the ground, as CREATE_CAR (GENERL3's Cuban car every 15 s: it
        // went 100 units under the map and VC:MP respawned it at its spawn point).
        float z = F(3);
        if (z <= -100.0f && !ground_z(t, ins, F(1), F(2), z)) return false;
        if (int32_t v = vehicle(I(0)); v >= 0)   // + wheel height, like CREATE_CAR [SP]
            vc_->SetVehiclePosition(v, F(1), F(2), z + vehicle_base_[vc_->GetVehicleModel(v)], 0);
        return false;
    }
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
        float speed = std::sqrt(sx * sx + sy * sy + sz * sz) * GAME_SPEED_TO_METERS_PER_SECOND;
        if (auto f = followed_cars_.find(v); f != followed_cars_.end() && now_ - f->second.at < 1500 &&
                                             (standins_.count(v) || vc_->GetVehicleSyncSource(v) < 0))
            speed = f->second.speed;   // positions copied from the leader's game: VC:MP's speed stays 0
        out_f(1, speed);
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
    case 0x035C:                                                  // PLACE_OBJECT_RELATIVE_TO_CAR (heading only, as 0x0407)
        if (int32_t o = object(I(0)), v = vehicle(I(1)); o >= 0 && v >= 0) {
            float x, y, z, rx, ry, rz;
            vc_->GetVehiclePosition(v, &x, &y, &z), vc_->GetVehicleRotationEuler(v, &rx, &ry, &rz);
            const float c = std::cos(rz), s = std::sin(rz);
            vc_->SetObjectPosition(o, x + F(2) * c - F(3) * s, y + F(2) * s + F(3) * c, z + F(4));
        }
        return false;
    // Server objects have no physics: a dropped object stays where it was let go
    // and counts as landed at once (SERG3's bombs: drop them low over the target).
    // ponytail: no fall; a real one needs the leader's client to simulate it.
    case 0x04DA: return object(I(0)) >= 0;                        // HAS_OBJECT_COLLIDED_WITH_ANYTHING
    case 0x0381: case 0x050E: case 0x04D9: case 0x0550: return false;   // SET_OBJECT_VELOCITY, SORT_OUT_OBJECT_COLLISION_WITH_CAR,
                                                                  // SET_OBJECT_RECORDS_COLLISIONS, FREEZE_OBJECT_POSITION: no physics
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
    case 0x01C4: return false;                                    // MARK_OBJECT_AS_NO_LONGER_NEEDED
    case 0x01C7:                                                  // DONT_REMOVE_OBJECT: off the mission's cleanup list [SP]
        // INITIAL (mission 0) makes the bridge blockers and keeps them this way; INTRO's
        // cleanup deleted all 44 (2026-10-05: open bridges after /startstory, not /setup).
        if (int32_t o = object(I(0)); o >= 0) mission_objects_.erase(o);
        return false;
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
    case 0x03BA: {                                                      // CLEAR_AREA_OF_CARS
        // SP clears the box of vehicles so a mission can stage its own; a
        // vehicle with someone in it stays, and so do the mission's own cars.
        float x1 = std::min(F(0), F(3)), x2 = std::max(F(0), F(3));
        float y1 = std::min(F(1), F(4)), y2 = std::max(F(1), F(4));
        float z1 = std::min(F(2), F(5)), z2 = std::max(F(2), F(5));
        clear_cars([&](float x, float y, float z) { return x >= x1 && x <= x2 && y >= y1 && y <= y2 && z >= z1 && z <= z2; });
        return false;
    }
    default: return std::nullopt;
    }
}

}  // namespace coop
