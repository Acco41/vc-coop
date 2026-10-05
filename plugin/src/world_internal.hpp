// Private to world*.cpp: the constants, tables and small helpers the World
// files share (docs/SPLIT_RESEARCH.md). Not for other files.
#pragma once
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


inline constexpr int32_t WORLD_ID = 1;              // every player's default world
inline constexpr float DEG2RAD = 3.14159265f / 180.0f;
inline constexpr int32_t MI_COLLECTABLE1 = 410;     // "package1" [SP]

// Pickups. Models from GAME_FILES data/maps/generic.ide and default.ide.
inline constexpr int32_t MI_MONEY = 337, MI_PICKUP_INFO = 365, MI_PICKUP_HEALTH = 366, MI_PICKUP_ADRENALINE = 367,
                  MI_PICKUP_BODYARMOUR = 368, MI_PICKUP_BRIBE = 375, MI_PICKUP_BONUS = 376,
                  MI_PICKUP_KILLFRENZY = 383, MI_PICKUP_PROPERTY = 406, MI_PICKUP_PROPERTY_FORSALE = 407,
                  MI_PICKUP_REVENUE = 408, MI_PICKUP_CLOTHES = 409;
// ePickupType [SP]
inline constexpr int32_t PICKUP_IN_SHOP = 1, PICKUP_ON_STREET = 2, PICKUP_ONCE = 3, PICKUP_ONCE_TIMEOUT = 4,
                  PICKUP_ONCE_TIMEOUT_SLOW = 5, PICKUP_COLLECTABLE1 = 6, PICKUP_MONEY = 8, PICKUP_ON_STREET_SLOW = 15,
                  PICKUP_ASSET_REVENUE = 16, PICKUP_PROPERTY_LOCKED = 17, PICKUP_PROPERTY_FORSALE = 18;
inline constexpr int32_t WEAPONTYPE_HEALTH = 37, WEAPONTYPE_ARMOUR = 38;
inline constexpr int32_t MI_PICKUP_SAVEGAME = 411, MI_GRENADE = 270;
// Pickup sounds: cDMAudio::PlayFrontEndSound(sound, param) (1.0: 0x5F9960) as the
// 1.0 exe calls it, read from the pushes in GivePlayerGoodiesWithPickUpMI
// (0x43D910) and CPickup::Update (0x440DD5..0x441459). Weapon sounds take
// model - MI_GRENADE as the param, the rest 0.
inline constexpr uint32_t SOUND_PICKUP_WEAPON_BOUGHT = 0x4D, SOUND_PICKUP_WEAPON = 0x4E, SOUND_PICKUP_HEALTH = 0x4F,
                   SOUND_PICKUP_ADRENALINE = 0x52, SOUND_PICKUP_ARMOUR = 0x53, SOUND_PICKUP_BONUS = 0x54,
                   SOUND_PICKUP_MONEY = 0x55, SOUND_PICKUP_HIDDEN_PACKAGE = 0x56;
// A taken respawning pickup waits in this world: the server streams it out of
// every player's game (0x7A, the client deletes the object and its glow), since
// the stock server shows a pickup only in world 0, the player's world, its
// secondary world or 10000 + player id.
inline constexpr int32_t HIDDEN_PICKUP_WORLD = 999999;
// eWeaponType -> model: weapon.dat's model column in file order. [GAME_FILES data/weapon.dat]
inline constexpr int32_t WEAPON_MODEL[37] = {-1,  259, 260, 261, 262, 263, 264, 265, 266, 267, 268, 269, 270,
                                      270, 271, 272, 273, 274, 275, 277, 278, 279, 281, 282, 283, 284,
                                      280, 276, 285, 286, 287, 288, 289, 290, 291, 289, 292};
// [SP: AmmoForWeapon, AmmoForWeapon_OnStreet, CostOfWeapon]
inline constexpr int32_t AMMO_FOR_WEAPON[38] = {0,  1,  1,  1,   1,   1,   1,   1,   1,   1,  1,   1,    8, 8,   8,   8, 8,  68, 24,
                                         32, 28, 20, 200, 120, 120, 120, 120, 120, 40, 28, 8, 300, 200, 1000, 1, 400, 36, 0};
// Weapon slot per weapon type (the game's data/weapon.dat, last column); slots 4-6 merge ammo.
inline constexpr int32_t WEAPON_SLOT[37] = {0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 3, 3,
                                            4, 4, 4, 5, 5, 5, 5, 6, 6, 8, 8, 7, 7, 7, 7, 9, 7, 9};
inline constexpr int32_t AMMO_ON_STREET[38] = {0,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1, 1, 4,   4,   4,   4, 4,   34, 12,
                                        16, 14, 10, 100, 60, 60, 60, 60, 60, 20, 14, 4, 150, 100, 500, 1, 400, 36, 0};
inline constexpr int32_t COST_OF_WEAPON[40] = {0,    10,   10,    10,    10,   10,   10,   10,    10,   10,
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

inline int32_t weapon_for_model(int32_t model) {
    if (model == MI_PICKUP_HEALTH) return WEAPONTYPE_HEALTH;
    if (model == MI_PICKUP_BODYARMOUR || model == MI_PICKUP_ADRENALINE) return WEAPONTYPE_ARMOUR;
    for (int32_t w = 1; w < 37; ++w)
        if (WEAPON_MODEL[w] == model) return w;
    return 0;
}

// CRadar::GetRadarTraceColour, bright variants. [SP]
inline constexpr uint32_t BLIP_COLOURS[] = {0x712B49FF, 0x5FA06AFF, 0x80A7F3FF, 0xE1E1E1FF,
                                     0xFFFF00FF, 0xFF00FFFF, 0x00FFFFFF};
inline constexpr uint32_t BLIP_DIM_COLOURS[] = {0x7F0000FF, 0x007F00FF, 0x00007FFF, 0x7F7F7FFF,   // the dim ones [SP]
                                         0x7F7F00FF, 0x7F007FFF, 0x007F7FFF};

// VC:MP 0x6B message types, from the client's vcmp+0xFBA20: 0 = help box
// (CHud::SetHelpMessage), 1 = subtitle, 3..9 = big message styles 0..6.
inline constexpr int MSG_HELP = 0, MSG_SUBTITLE = 1, MSG_BIG = 3;

inline bool in_box(float v, float a, float b) {
    return v >= std::min(a, b) && v <= std::max(a, b);
}

// GetSpeed()'s magnitude is a per-frame move delta; the game's COMMAND_GET_CAR_SPEED
// scales it to m/s at the 50 fps physics rate. [SP]
inline constexpr float GAME_SPEED_TO_METERS_PER_SECOND = 50.0f;

// The game's PlayerInAngledAreaCheckCommand (3D case), inlined for the one opcode
// we support: a rectangle from infPoint to supPoint, extruded by `width` along
// the perpendicular built from the angle between the two points, plus a z
// range. [SP]
inline bool in_angled_area_3d(float px, float py, float pz, float infX, float infY, float infZ, float supX, float supY,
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


// ---- commands run by the clients' own script engine ------------------------
// Every spawned player runs the command (EXEC). When the script needs its
// result (a condition or outputs), the thread waits on the command until the
// leader's client answers; without a coop client leader, or after 5 s, the
// server's own handling below runs instead.

// Cutscenes and the streaming they depend on.
inline const std::set<uint16_t> CLIENT_COMMANDS = {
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
    // Game-side state a script sets for the game's own use (2026-10-04, hit by the bot runs):
    // the stadium's scroll bar, the riot crowd (LAWYER4), the next car of a model's components.
    0x054D, 0x0552, 0x0506,                   // SET_TONIGHTS_EVENT, SET_RIOT_INTENSITY, SET_CAR_MODEL_COMPONENTS
    // The car's last weapon damage lives in the game (CVehicle::m_nLastWeaponDamage): the
    // leader's copy answers.
    0x031E, 0x0468,                           // HAS_CAR_BEEN_DAMAGED_BY_WEAPON, CLEAR_CAR_LAST_WEAPON_DAMAGE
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
    // Street phones (CPhoneInfo, client-local): GRAB_PHONE's index is shadowed like a
    // fire's, and each game rings its own phone (sound and the handset's shake).
    0x024A, 0x0405, 0x024E,                   // GRAB_PHONE, TURN_PHONE_ON, TURN_PHONE_OFF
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
inline const std::set<uint16_t> SERVER_PLAYER_CHAR_CHECKS = {
    0x0118, 0x00DF, 0x0449, 0x00DB, 0x0448, 0x044B,   // IS_CHAR_DEAD, IS_CHAR_IN_ANY_CAR/SITTING, IS_CHAR_IN_CAR/SITTING, ON_FOOT
    0x056C,   // IS_CHAR_IN_ANY_POLICE_VEHICLE (the ambient cop thread polls this on the player every frame)
};
// M6 JRNL: client-run commands whose effect outlives a mission. The server
// replays the last of each after a load. ponytail: SWAP_NEAREST_BUILDING_MODEL
// (not implemented yet) and the outfit (UNDRESS/DRESS_CHAR) belong here too (S7).
inline const std::set<uint16_t> JOURNALED = {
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
inline uint16_t journal_family(uint16_t op) { return op == 0x01E8 ? 0x01E7 : op == 0x022B ? 0x022A : op == 0x03F2 ? 0x03F1 : op; }
inline size_t journal_key_args(uint16_t op, size_t n) {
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
inline bool journal_body_ok(const std::string& b, std::string* key = nullptr) {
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

// Vehicle model classification for IS_PLAYER_IN_TAXI/ANY_BOAT/FLYING_VEHICLE
// and IS_CHAR_IN_ANY_POLICE_VEHICLE below. Ids from the game's model index
// vehicle enum (MI_LANDSTAL = 130 .. MI_VICECHEE = 236); not in models.txt
// since these vehicles are always-resident .ide models, never requested
// through main.scm's dynamic model table.
inline const std::set<int32_t> TAXI_MODELS = {150, 168, 188, 216};   // TAXI, CABBIE, ZEBRA, KAUFMAN
// Law enforcement per the game's COMMAND_IS_CHAR_IN_ANY_POLICE_VEHICLE, which
// excludes MI_PREDATOR (the police boat) even though it's law-enforcement.
inline const std::set<int32_t> LAW_ENFORCEMENT_MODELS = {156, 157, 162, 163, 220, 236};   // POLICE, ENFORCER, RHINO, BARRACKS, FBIRANCH, VICECHEE
inline const std::set<int32_t> BOAT_MODELS = {160, 176, 182, 183, 184, 202, 203, 214, 223};   // PREDATOR, SQUALO, SPEEDER, REEFER, TROPIC, COASTG, DINGHY, MARQUIS, JETMAX
inline const std::set<int32_t> FLYING_MODELS = {155, 165, 177, 180, 181, 190, 194, 199, 217, 218, 227, 231};   // HUNTER, CHOPPER, SEASPAR, AIRTRAIN, DEADDODO, SKIMMER, RCBARON, SPARROW, MAVERICK, VCNMAV, POLMAV, RCGOBLIN


// SP moves a door 0.035 (open) / 0.04 (close) per 1/50 s step over its
// height, about 4: ~2.3 s / 2 s; a rotating door (half height) 0.015 / 0.02:
// ~2.5 s / 1.9 s. ponytail: one time for all; the clients' doors run on
// their own clock and only need to be done before the script looks.
inline constexpr uint32_t GARAGE_DOOR_MS = 2500;


// The locals of World::call and its domain handlers (call_player ...): the
// script arguments as A, I(i) / F(i) to read, out_i / out_f to write, and
// record() for a new handle of our own.
#define CALL_LOCALS                                                                      \
    const auto& A = ins.args;                                                            \
    [[maybe_unused]] auto I = [&](size_t i) { return vm_.get_int(t, A[i]); };           \
    [[maybe_unused]] auto F = [&](size_t i) { return vm_.get_float(t, A[i]); };         \
    [[maybe_unused]] auto out_i = [&](size_t i, int32_t v) { vm_.set_int(t, A[i], v); }; \
    [[maybe_unused]] auto out_f = [&](size_t i, float v) { vm_.set_float(t, A[i], v); }; \
    [[maybe_unused]] auto record = [&] { return RECORD_BASE + next_handle_++; };

}  // namespace coop
