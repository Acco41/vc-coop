// World: the player opcodes (VC:MP owns the players; the leader stands for the
// single player), weapons, areas and locates.
#include "world_internal.hpp"

namespace coop {

std::optional<bool> World::call_player(scm::Thread& t, const scm::Instruction& ins, [[maybe_unused]] int32_t L) {
    CALL_LOCALS
    switch (ins.opcode) {
    // -- player ---------------------------------------------------------------
    case 0x0053: out_i(4, 0); return false;                       // CREATE_PLAYER: player 0
    case 0x01F5: out_i(1, PLAYER_CHAR); return false;             // GET_PLAYER_CHAR
    case 0x0256: return L >= 0;                                   // IS_PLAYER_PLAYING
    case 0x0117: return L >= 0 && vc_->GetPlayerHealth(L) <= 0;   // IS_PLAYER_DEAD
    // SP checks IsPedInControl()||driving (ragdoll/ladder/cutscene control state).
    // ponytail: the server can't see that, so approximate with alive+spawned.
    case 0x03EE: return L >= 0 && vc_->GetPlayerHealth(L) > 0;    // CAN_PLAYER_START_MISSION
    case 0x057B: return respray_minimum() > team_wanted_;         // WANTED_STARS_ARE_FLASHING: a respray's minimum [SP]
    // Remote-control vehicles (SERG3's RC Goblin). SP leaves the player standing
    // and moves the camera to the toy; VC:MP has no remote mode, so the leader
    // sits in it and is put back where they stood when the story removes it.
    // ponytail: the leader's ped rides along in the toy; a real remote mode would
    // need the client to drive a car it is not in.
    case 0x0241: return L >= 0 && rc_car_ >= 0 && in_car(L) && vc_->GetPlayerVehicleId(L) == rc_car_;   // IS_PLAYER_IN_REMOTE_MODE
    case 0x046E: {                                                // GIVE_REMOTE_CONTROLLED_MODEL_TO_PLAYER
        if (L < 0) return false;
        if (rc_car_ >= 0) vc_->DeleteVehicle(rc_car_), mission_cars_.erase(rc_car_), script_cars_.erase(rc_car_);
        pos_of(L, rc_back_[0], rc_back_[1], rc_back_[2]);
        const int32_t m = model(I(5));
        rc_car_ = create_vehicle(m, WORLD_ID, F(1), F(2), F(3) + vehicle_base_[m], F(4) * DEG2RAD, -1, -1);
        if (rc_car_ >= 0) {
            if (t.is_mission) mission_cars_.insert(rc_car_);
            script_cars_.insert(rc_car_);
            vc_->SetVehicleIdleRespawnTimer(rc_car_, 0x7FFFFFFF);
            vc_->PutPlayerInVehicle(L, rc_car_, 0, 1, 1);
        }
        log("[coop] RC: model %d at (%.1f, %.1f, %.1f) for player %d: vehicle %d", m, F(1), F(2), F(3), L, rc_car_);
        return false;
    }
    case 0x0484:                                                  // GET_REMOTE_CONTROLLED_CAR
        out_i(1, rc_car_ >= 0 ? vehicle_handle(rc_car_) : -1);
        return false;
    case 0x04DB:                                                  // REMOVE_RC_BUGGY
        if (rc_car_ >= 0) {
            const bool rode = L >= 0 && in_car(L) && vc_->GetPlayerVehicleId(L) == rc_car_;
            if (rode) vc_->RemovePlayerFromVehicle(L);
            drop_standin(rc_car_), vc_->DeleteVehicle(rc_car_), mission_cars_.erase(rc_car_), script_cars_.erase(rc_car_);
            if (rode) vc_->SetPlayerPosition(L, rc_back_[0], rc_back_[1], rc_back_[2]);
            rc_car_ = -1;
        }
        return false;
    case 0x048A: return false;                                    // SET_ENABLE_RC_DETONATE: no detonate key in VC:MP
    case 0x0585: return in_car(L) && button_held(L, 17);          // IS_IN_CAR_FIRE_BUTTON_PRESSED: pad button 17 (fire)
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
            // Another player already near stays where he is: on the 1.5 u ring he stood on the
            // spots the scene sends the story's peds to (2026-10-04 real test, GENERL3: Diaz and
            // his men could not reach theirs at the deal until the 20 s failsafe).
            float px, py, pz;
            if (p != L && pos_of(p, px, py, pz) && std::hypot(px - x, py - y) < 30.0f) continue;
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
                if (sx * sx + sy * sy + sz * sz > 0.0001f) {
                    // Measurement: in the box but moving (KENT1 bot runs: the bot stood on Lance's spot and the
                    // free-Lance cutscene never began). At most every 5 s per check.
                    static std::map<uint64_t, uint32_t> said;
                    uint32_t& at = said[uint64_t(ins.opcode) << 32 | ins.offset];
                    if (std::fabs(x - cx) <= rx && std::fabs(y - cy) <= ry && (!three || std::fabs(z - cz) <= rz) && now_ - at > 5000)
                        at = now_, log("[coop] locate %04X: player %d in the area but not stopped (speed %.3f %.3f %.3f)", ins.opcode, p, sx, sy, sz);
                    return false;
                }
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
        // Some scripted scenes came without bars (2026-10-05: LAWYER2 after the phone,
        // BARON2's heli, SERG1). Guess, unmeasured: VC:MP keeps "on" from an earlier
        // scene that the clients cleared themselves, and drops a set to the same value.
        // So "on" goes through "off" first, and the old state is logged.
        for (int32_t p : players()) {
            const bool was = vc_->GetPlayerOption(p, vcmpPlayerOptionWidescreen) != 0;
            if (I(0)) {
                if (was) log("[coop] SWITCH_WIDESCREEN 1 in '%s': player %d's VC:MP widescreen was already on", t.name.c_str(), p);
                vc_->SetPlayerOption(p, vcmpPlayerOptionWidescreen, 0);
            }
            vc_->SetPlayerOption(p, vcmpPlayerOptionWidescreen, uint8_t(I(0) != 0));
        }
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
    default: return std::nullopt;
    }
}

}  // namespace coop
