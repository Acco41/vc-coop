// World: Script pickups.
#include "world_internal.hpp"

namespace coop {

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
    const int32_t w = weapon_for_model(p.model);
    const bool weapon = w > 0 && w < 37;
    // SP CPickup::Update: a different gun in that slot (with rounds, or any in a slot
    // that merges ammo) stays until the player presses collect (PU_CF1); a merging
    // slot takes the pickup's rounds at once. update_pickups sees the button.
    bool swap = false;
    if (weapon && p.type != PICKUP_IN_SHOP && p.type != PICKUP_MONEY) {
        const int32_t slot = WEAPON_SLOT[w], have = vc_->GetPlayerWeaponAtSlot(player, slot);
        const bool merges = slot >= 4 && slot <= 6;
        if (have > 0 && have != w && (merges || vc_->GetPlayerAmmoAtSlot(player, slot) > 0)) {
            if (merges && !p.ammo_taken) {
                vc_->GivePlayerWeapon(player, have, p.quantity ? p.quantity : AMMO_ON_STREET[w]);
                p.ammo_taken = true;
            }
            if (swap_ok_ != h) {
                if (swap_pending_[player] != h) message(MSG_HELP, text("PU_CF1"), player);
                swap_pending_[player] = h;
                return;
            }
            swap = true;
        }
    }
    swap_pending_.erase(player);
    // After its rounds went into the old gun, the new one comes with what the slot holds
    // (ponytail: 1 round; GTA's GiveWeapon keeps a merging slot's total).
    const int32_t q_swap = swap && p.ammo_taken ? 1 : 0;
    // SP CPickup::Update: no weapon pickups during a frenzy (2026-10-01: a colt
    // replaced the rampage's M4 and the rampage could not go on). Only the
    // starter runs the frenzy.
    if (weapon && frenzy_on_ && player == frenzy_player_) return;
    const int32_t q = q_swap ? q_swap : p.quantity;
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
    // A weapon pickup waiting for collect (PU_CF1): taken on the press while the
    // player still stands on it [SP: within 1.8 u squared horizontally, 2 u up].
    for (auto sp = swap_pending_.begin(); sp != swap_pending_.end();) {
        const int32_t pl = sp->first, h = sp->second;
        auto pk = pickups_.find(h);
        float x, y, z;
        const bool on = pk != pickups_.end() && !pk->second.hidden && pos_of(pl, x, y, z) &&
                        (x - pk->second.x) * (x - pk->second.x) + (y - pk->second.y) * (y - pk->second.y) < 1.8f &&
                        std::fabs(z - pk->second.z) < 2.0f;
        if (!on) {
            sp = swap_pending_.erase(sp);
            continue;
        }
        ++sp;
        if (pressed[pl]) {
            swap_ok_ = h;
            on_pickup_picked(pk->second.id, pl);   // may erase this player's entry
            swap_ok_ = 0;
            break;   // the map changed; the rest wait a frame
        }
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
            if (on_mission()) {   // SP IsPlayerOnAMission: the rampage script sets it too (2026-10-01: bought during one)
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


std::optional<bool> World::call_pickups(scm::Thread& t, const scm::Instruction& ins, [[maybe_unused]] int32_t L) {
    CALL_LOCALS
    switch (ins.opcode) {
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

    default: return std::nullopt;
    }
}

}  // namespace coop
