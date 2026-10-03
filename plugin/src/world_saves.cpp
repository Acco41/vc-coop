// World: M6 saves: the WRLD and JRNL blocks, and the journal replay.
#include "world_internal.hpp"

namespace coop {

// ---- M6 saves: WRLD and JRNL blocks (SAVES_RESEARCH §3.2, §6 S2) -------------
//
// WRLD v1: u32 next_handle_, next_path_, packages_; u16 pickup_gen_[0x800];
// str last_mission_; then counted lists (u32 n): missions passed (str),
// pickups, collected pickup handles, blips, car generators, garages, hospital
// and police restarts, script cars, objects (fields in save_state's order).
// str = u8 length + bytes. Dropped, as SP drops them: virtual chars and client
// peds, spheres, pending client commands, mission audio, cutscene and fade.
// JRNL: u32 n, then n x (u16 length + an EXEC body, journal_body_ok).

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
    // Cars parked in a hideout (SP aCarsInSafeHouses; 2026-10-01: a car left in
    // El Swanko Casa's garage was gone after a load, which deletes every car).
    // Older saves end before this list.
    std::string parked;
    n = 0;
    for (int32_t v = 0; v < 1000; ++v) {
        float x, y, z, rx, ry, rz;
        int32_t c1, c2;
        if ((script_cars_.count(v) && !unneeded_cars_.count(v)) || mission_cars_.count(v) || !vc_->CheckEntityExists(vcmpEntityPoolVehicle, v) ||
            vc_->GetVehiclePosition(v, &x, &y, &z) != vcmpErrorNone || vc_->GetVehicleRotationEuler(v, &rx, &ry, &rz) != vcmpErrorNone ||
            vc_->GetVehicleColour(v, &c1, &c2) != vcmpErrorNone)
            continue;
        bool in_hideout = false;
        for (const auto& [h, g] : garages_)
            in_hideout |= ((g.type >= 16 && g.type <= 18) || (g.type >= 24 && g.type <= 32)) && g.inside(x, y, z, 0.0f);
        if (!in_hideout) continue;
        put(parked, vc_->GetVehicleModel(v)), put(parked, x), put(parked, y), put(parked, z), put(parked, rz);
        put(parked, c1), put(parked, c2);
        ++n;
    }
    put(w, n), w += parked;
    if (n) log("[coop] save: %u cars parked in hideouts", n);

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
    if (r.ok && r.n - r.at >= 16)
        for (uint32_t& bits : collected_cars)
            if ((bits = r.get<uint32_t>()) > 0x3F) return fail("bad import list");
    std::vector<Saved> parked;   // cars in hideouts: absent from saves before 2026-10-01
    for (uint32_t i = 0, c = r.ok && r.at < r.n ? count(100) : 0; i < c; ++i) {
        Saved s{0, r.get<int32_t>(), r.get<float>(), r.get<float>(), r.get<float>(), 0, 0, r.get<float>(),
                r.get<int32_t>(), r.get<int32_t>()};
        if (r.ok && (s.model < 130 || s.model > 236 || !finite({s.x, s.y, s.z, s.rz}))) return fail("bad parked car");
        parked.push_back(s);
    }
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
    for (const Saved& s : cars) {
        handed_out_.insert(s.handle);
        if (int32_t v = vehicle(s.handle); v >= 0) script_cars_.insert(v);
    }
    recreate(
        objects, OBJECT_BASE, object_alias_, "object",
        [&](const Saved& s) {
            const int32_t id = vc_->CreateObject(s.model, WORLD_ID, s.x, s.y, s.z, 255);
            if (id >= 0) vc_->RotateObjectToEuler(id, s.rx, s.ry, s.rz, 0);
            shot_objects_.erase(id), shot_reported_.erase(id);
            return id;
        },
        [&](int32_t id) { vc_->DeleteObject(id); });
    for (const Saved& s : objects) handed_out_.insert(s.handle);   // new_handle never gives them out again
    // Car generators: the SWITCH_CAR_GENERATOR vehicle again where it was switched on.
    cargens_ = cargens;
    for (auto& [h, g] : cargens_)
        if (spawned.count(h) && g.model > 0)
            g.vehicle = create_vehicle(g.model, WORLD_ID, g.x, g.y, g.z + vehicle_base_[g.model], g.heading * DEG2RAD, g.c1, g.c2);
    for (const Saved& s : parked)
        if (create_vehicle(s.model, WORLD_ID, s.x, s.y, s.z, s.rz, s.c1, s.c2) < 0)
            log("[coop] load: could not create the parked car (model %d)", s.model);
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
        "%zu cars, %zu parked in hideouts, %zu journal entries",
        pickups_.size(), blips_.size(), cargens_.size(), spawned.size(), garages_.size(), objects.size(), cars.size(),
        parked.size(), journal_.size());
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

}  // namespace coop
