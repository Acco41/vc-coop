// World: HUD mirror, entity positions, markers, blips and spheres.
#include "world_internal.hpp"

namespace coop {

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
    if (auto it = pickups_.find(h); it != pickups_.end()) {   // a taken one waits hidden: no blip [SP: it dies with the object]
        x = it->second.x, y = it->second.y, z = it->second.z;
        return !it->second.hidden && !it->second.parked;
    }
    if (auto it = ped_pos_.find(h); it != ped_pos_.end() && client_peds_.count(h)) {
        x = it->second[0], y = it->second[1], z = it->second[2];
        return true;
    }
    if (auto it = chars_.find(h); it != chars_.end()) {
        if (it->second.car) return entity_pos(it->second.car, x, y, z);
        x = it->second.x, y = it->second.y, z = it->second.z;
        return true;
    }
    return false;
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

// The coop clients draw the table with their own game's CRadar (BLIPS); a VC:MP
// coord blip and checkpoint stand in only while a player lacks the coop client
// (as the checkpoints already did), else both would show.
void World::show_blip(Blip& b) {
    if (b.index >= 0) vc_->DestroyCoordBlip(b.index);
    b.index = -1;
    if (b.checkpoint >= 0) vc_->DeleteCheckPoint(b.checkpoint);
    b.checkpoint = -1;
    if (b.kind != 0 && !entity_pos(b.target, b.x, b.y, b.z)) return;
    if (!needs_checkpoint() || blip_hidden(b)) return;
    const uint32_t colour = (b.dim ? BLIP_DIM_COLOURS : BLIP_COLOURS)[std::clamp(b.colour, 0, 6)];
    if ((b.display & 2) && (!b.short_range || blip_near_player(b)))
        b.index = vc_->CreateCoordBlip(-1, WORLD_ID, b.x, b.y, b.z, b.scale, colour, b.sprite);
    if (b.kind != 0) return;
    // The cylinder marker goes to coop clients in the MARKERS list (send_markers,
    // from frame()).
    if (needs_checkpoint() && (b.display & 1))
        b.checkpoint = vc_->CreateCheckPoint(-1, WORLD_ID, 0, b.x, b.y, b.z, uint8_t(colour >> 24),
                                              uint8_t(colour >> 16), uint8_t(colour >> 8), 120, BLIP_MARKER_RADIUS);
}

// Once a second: the stand-in follows its entity (recreated only after 5 u, not
// every second) and the short-range and mission rules.
void World::refresh_blip(Blip& b) {
    float x = b.x, y = b.y, z = b.z;
    const bool have = b.kind == 0 || entity_pos(b.target, x, y, z);
    const bool want = needs_checkpoint() && have && !blip_hidden(b) && (b.display & 2) && (!b.short_range || blip_near_player(b));
    if (want != (b.index >= 0) || (want && std::hypot(x - b.x, y - b.y) > 5.0f)) show_blip(b);
}

// BLIPS (RADAR_RESEARCH §4.4): the whole table, as each coop client should draw
// it. Hidden blips (a contact point on a mission, a taken pickup, an entity the
// server cannot place) are left out. Sent on a change, at most 4 times a
// second, and every 2 s in case a client missed one.
void World::send_blips(int32_t to) {
    std::string out(1, '\0');
    int n = 0;
    for (const auto& [h, b] : blips_) {
        float x = b.x, y = b.y, z = b.z;
        if (blip_hidden(b) || (b.kind != 0 && !entity_pos(b.target, x, y, z))) continue;
        uint8_t kind = b.kind == 0 ? (b.contact ? 1 : 0) : b.kind == 1 ? 2 : b.kind == 2 ? 3 : 4;
        uint8_t bits = uint8_t((b.short_range ? 1 : 0) | (b.dim ? 2 : 0));
        uint32_t target = 0;
        if (b.kind == 1) {
            target = uint32_t(VEHICLE_BASE + vehicle(b.target));   // the server id, as the clients' +0x1D2 stamp
        } else if (b.kind == 2 && b.target == PLAYER_CHAR) {
            kind = 4;   // ponytail: the player as a coord blip at his position (VC:MP's own lookup owns player peds)
        } else if (b.kind == 2) {
            target = b.key;
            if (auto s = shadow_.find(target); s == shadow_.end() || s->second != b.target)   // the variable moved on: find the ped's key
                for (const auto& [k, v] : shadow_)
                    if (v == b.target) target = k;
        }
        if (n == 255) break;
        ++n;
        put(out, uint32_t(h)), out += char(kind), out += char(bits), out += char(b.display), out += char(b.colour);
        out += char(b.scale), out += char(b.sprite), put(out, uint16_t(0)), put(out, target), put(out, x), put(out, y), put(out, z);
        put(out, uint32_t(0));
    }
    out[0] = char(n);
    if (to >= 0) return send_client(to, coop_protocol::BLIPS, out);
    if (out == blips_sent_ ? now_ - blips_sent_at_ < 2000 : now_ - blips_sent_at_ < 250) return;
    if (out.size() != 1 + size_t(n) * coop_protocol::BLIP_RECORD) {
        static bool said = false;
        if (!said) said = true, log("[coop] BLIPS: %zu bytes for %d blips, expected %d each", out.size(), n, coop_protocol::BLIP_RECORD);
    }
    blips_sent_ = out, blips_sent_at_ = now_;
    send_all(coop_protocol::BLIPS, out);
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


void World::drop_mission_blips() {
    int n = 0;
    for (auto it = blips_.begin(); it != blips_.end();) {
        if (!it->second.mission) {
            ++it;
            continue;
        }
        if (it->second.index >= 0) vc_->DestroyCoordBlip(it->second.index);
        if (it->second.checkpoint >= 0) vc_->DeleteCheckPoint(it->second.checkpoint);
        it = blips_.erase(it), ++n;
    }
    if (n) log("[coop] debug: %d blip(s) of the ended mission removed", n);
}

std::optional<bool> World::call_hud(scm::Thread& t, const scm::Instruction& ins, [[maybe_unused]] int32_t L) {
    CALL_LOCALS
    switch (ins.opcode) {
    case 0x0161: case 0x0162: {                                   // ADD_BLIP_FOR_CAR/CHAR_OLD: entity, colour, display
        // [SP SetEntityBlip: the colour argument is dropped, always yellow]
        Blip b{ins.opcode == 0x0161 ? 1 : 2};
        b.target = I(0), b.colour = 4, b.display = I(2);
        if (b.kind == 2 && (A[0].type == scm::GLOBAL_VAR || A[0].type == scm::LOCAL_VAR))
            b.key = A[0].type == scm::GLOBAL_VAR ? uint32_t(A[0].i) : 0x80000000u | t.id << 5 | uint32_t(A[0].i);
        b.mission = t.is_mission;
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
        if (ins.opcode == 0x0167) b.display = I(4), out = 5;   // [SP SetCoordBlip: the colour argument is dropped, magenta]
        else if (ins.opcode != 0x018A && ins.opcode != 0x0189) b.sprite = I(3), out = 4, b.scale = 1;   // the sprite variants
        b.mission = t.is_mission;
        int32_t h = record();
        show_blip(blips_[h] = b);
        out_i(out, h);
        return false;
    }
    case 0x0186: case 0x0187: case 0x0188: case 0x03DC: {         // ADD_BLIP_FOR_CAR/CHAR/OBJECT/PICKUP
        Blip b{ins.opcode == 0x0186 ? 1 : ins.opcode == 0x0187 ? 2 : ins.opcode == 0x0188 ? 3 : 4};
        b.target = I(0);
        b.colour = 4;   // [SP SetEntityBlip: yellow]
        if (b.kind == 2 && (A[0].type == scm::GLOBAL_VAR || A[0].type == scm::LOCAL_VAR))
            b.key = A[0].type == scm::GLOBAL_VAR ? uint32_t(A[0].i) : 0x80000000u | t.id << 5 | uint32_t(A[0].i);
        b.mission = t.is_mission;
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
    case 0x0166: {                                                // DIM_BLIP: 1 = dim
        auto it = blips_.find(I(0));
        if (it != blips_.end()) it->second.dim = I(1) == 1, show_blip(it->second);
        return false;
    }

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
        // The clients' own cameras too: POINT_CAMERA_AT_CHAR goes to them (a ped argument),
        // and without this the game's camera stayed on that ped, showing once he streamed in
        // (2026-10-04 real test, GENERL3: Diaz's camera on the way back with the briefcase).
        if (ins.opcode == 0x015A || ins.opcode == 0x02EB) exec_all(ins.opcode, {});
        return false;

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
    case 0x03A1:                                                        // DRAW_SPHERE: the script redraws it every frame
        draw_sphere(F(0), F(1), F(2), F(3));
        return false;
    default: return std::nullopt;
    }
}

}  // namespace coop
