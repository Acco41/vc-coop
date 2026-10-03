// Coop plugin <-> coop client messages, carried in the stock script-data
// messages (server 0x6E / client 0x3E). Shared by plugin/ and client/.
//
// Every message: "VCC1" + u8 type + payload (little endian).
#pragma once
#include <cstdint>
#include <string>

namespace coop_protocol {

inline constexpr char MAGIC[4] = {'V', 'C', 'C', '1'};
inline constexpr uint32_t VERSION = 6;

// A whole message: MAGIC + type + payload.
inline std::string frame(uint8_t type, const std::string& payload) {
    std::string msg(MAGIC, 4);
    msg += char(type);
    return msg += payload;
}

enum Type : uint8_t {
    HELLO = 1,       // server -> client, no payload: are you a coop client?
    HELLO_ACK = 2,   // client -> server, u32 VERSION
    FADE = 3,        // server -> client, u32 ms, u16 direction (0 out, 1 in), u8 r, g, b: DO_FADE
    // Mission audio. slot is 0-based (script slot - 1). gen is the slot's
    // generation, bumped by every AUDIO_LOAD/AUDIO_PLAY/AUDIO_CLEAR, so the
    // server can drop status replies that predate them.
    AUDIO_LOAD = 4,      // server -> client, u8 slot, u16 gen, char[8] name
    AUDIO_PLAY = 5,      // server -> client, u8 slot, u16 gen
    AUDIO_CLEAR = 6,     // server -> client, u8 slot, u16 gen
    AUDIO_POSITION = 7,  // server -> client, u8 slot, f32 x, y, z
    AUDIO_QUERY = 8,     // server -> client, u8 slot, u16 gen
    AUDIO_STATUS = 9,    // client -> server, u8 slot, u16 gen, u8 loaded, u8 finished
    // Run one main.scm command in the client's own script engine.
    // EXEC: u32 request (0 = no reply), u16 opcode, u8 count, then per arg u8 kind:
    //   ARG_VALUE i32 | ARG_TEXT char[8] | ARG_SHADOW u32 key, i32 fallback | ARG_OUT u32 key
    //   | ARG_PLAYER i32 leader id | ARG_VEHICLE i32 fallback, i32 model, f32 x, y, z
    // A shadow arg is a script variable last written by a client command (e.g. a
    // cutscene object or ped handle): each client substitutes its own value for `key`.
    // ARG_PLAYER is the script's player char. As argument 0 (the command's subject)
    // each client uses its own player ped; as a later argument (a ped's target:
    // follow, face, kill, enter its car) the leader's ped, so every copy of a
    // script ped acts on the same player.
    // ARG_VEHICLE is a server vehicle: each client uses its nearest vehicle of that
    // model; without one the command is skipped (and not answered).
    EXEC = 10,           // server -> client
    EXEC_RESULT = 11,    // client -> server, u32 request, u8 condition, u8 count, i32 outputs
    CUTSCENE_RESET = 12, // server -> client, no payload: debug start; clear the cutscene, its skip flag, area, splash
    MISSION_CLEANUP = 13,// server -> client, no payload: let go of the peds EXEC created
    // Ped sync. A ped is identified by the shadow key its creating command wrote
    // (the same on every client). The leader's client owns the peds.
    PED_TICK = 14,   // server -> coop client, 4 Hz, u8 is_leader, u8 leader id, u8 your id: send your ped report now
    // PED_STATE: leader -> server -> other coop clients, u8 count, per ped:
    //   u32 key, f32 x, y, z (GET_CHAR_COORDINATES), f32 heading, i32 health, u8 flags
    //   (1 = dead, 2 = in a car), u16 server vehicle id (0 = none or not a server
    //   vehicle), u8 seat (0 driver, 1 passenger), u8 target (the VC:MP id of the
    //   player it has a kill order on, 0xFF none). Script peds' AI runs on the
    //   leader only; receivers steer their copy to match, heal/kill it, seat it in
    //   the same vehicle, and let it attack their own player when it is the target.
    PED_STATE = 15,
    // PED_DAMAGE: non-leader -> server -> leader, u8 count, per ped:
    //   u32 key, i32 damage (health lost locally since the last leader state), u8 dead.
    PED_DAMAGE = 16,
    // The story's pink ground cylinders: coordinate/contact-point blips and
    // script spheres. The client redraws the whole list every frame, so the
    // list is resent whenever it changes and a couple of times a second
    // otherwise.
    MARKERS = 17,   // server -> client, u8 count, then per marker f32 x, y, z, radius
    // /clienttest: what the client's hooked game code does, which no SCM
    // command shows. Old clients ignore it (the server's step times out).
    // CLIENT_PROBE: u32 request, u8 kind, i32 a, i32 b.
    // PROBE_RESULT: u32 request, u8 kind, u8 count, i32 values (by kind, below).
    CLIENT_PROBE = 18,   // server -> client
    PROBE_RESULT = 19,   // client -> server
    // A pickup's front-end sound, to the player who took it: u32 sound, u32 param
    // for cDMAudio::PlayFrontEndSound (1.0 retail numbers). Old clients ignore it.
    PICKUP_SOUND = 20,   // server -> client
    // What a script ped drops when it dies (CPed::SetDead), leader -> server,
    // once per ped: u32 key, u8 count, per entry i32 kind (eWeaponType 1..36,
    // or -1 = money), i32 amount (the slot's total ammo, or dollars), f32 x, y, z
    // (GET_DEAD_CHAR_PICKUP_COORDS for a weapon, the money pile's spot). The
    // server applies CreateDeadPedWeaponPickups' rules and makes the pickups.
    // Old servers ignore it.
    PED_DROP = 21,
    // Ambient population, debug (/ambient, RESEARCH §9.10). 30+ is kept for
    // this work so it cannot collide with the numbers above as they grow.
    AMBIENT = 30,          // server -> client, u8 on: GTA's own ped/car generation on (1) or off (0);
                           // then optionally f32 multiplier: gta3.ini's ped/car number multiplier (PC default 0.6)
    AMBIENT_CENSUS = 31,   // client -> server, text: what the ped/vehicle pools hold; the server logs it
    // M7 S2, traffic as server vehicles. A car GTA generated (with a driver) is
    // offered to the server, which makes a real VC:MP vehicle in its place or
    // refuses (density); either way the client deletes its local car.
    // AMBIENT_CAR: u32 key (the client's local vehicle handle), i32 model,
    //   f32 x, y, z, f32 heading (degrees), i32 colour1, colour2.
    // AMBIENT_CAR_ACK: u32 key, i32 server vehicle id (-1 = refused).
    AMBIENT_CAR = 32,      // client -> server
    AMBIENT_CAR_ACK = 33,  // server -> client
    // A player asked VC:MP to enter an ambient car: the client that drives it
    // takes its AI driver out first, so VC:MP seats the player in an empty car
    // (jacking the AI driver threw the player off once). i32 vehicle id.
    AMBIENT_EJECT = 34,    // server -> client
    // M7 S3, ambient peds synced (RESEARCH §9.10 point 18). A ped GTA generated
    // is offered; the server gives it a key and an owner (first the offering
    // client, later the nearest player). The owner runs GTA's AI and reports
    // its state; every other coop client in range holds a puppet (a script
    // ped) steered to the reported position. The downlink is reliable but not
    // ordered, so every server -> client message about a key carries the
    // server's sequence number; a client drops what is older than it has seen.
    // AMBIENT_PED: u32 local handle, i32 model, f32 x, y, z (GET_CHAR_COORDINATES), f32 heading.
    // AMBIENT_PED_ACK: u32 local handle, u32 key (0 = refused: delete the local ped).
    // AMBIENT_PED_SET: u32 seq, u32 key, i32 model, u8 owner (1 = you run it), then one
    //   state entry without its key (f32 x, y, z, heading, i32 health, u8 flags).
    //   Creates the ped if unknown, else changes its owner.
    // AMBIENT_PED_STATES: client -> server (the owner): u8 count, per ped u32 key,
    //   f32 x, y, z, heading, i32 health, u8 flags (1 dead, 2 in a car, 4 gone);
    //   server -> other clients: u32 seq, then the same.
    // AMBIENT_PED_REMOVE: u32 seq, u32 key: delete your copy.
    // AMBIENT_PED_DAMAGE: non-owner -> server -> owner: u8 count, per ped u32 key,
    //   i32 damage (health the puppet lost), u8 dead.
    AMBIENT_PED = 35,          // client -> server
    AMBIENT_PED_ACK = 36,      // server -> client
    AMBIENT_PED_SET = 37,      // server -> client
    AMBIENT_PED_STATES = 38,   // both ways
    AMBIENT_PED_REMOVE = 39,   // server -> client
    AMBIENT_PED_DAMAGE = 40,   // both ways
    // Single player's random-car removal (CCarCtrl::PossiblyRemoveVehicle:
    // off screen beyond 40 u, or beyond 120 u) for traffic that became server
    // vehicles, which GTA counts as mission cars and never removes. Every second
    // each coop client lists the VC:MP vehicles its own game would remove now;
    // the server deletes an ambient car once every player within 120 u lists it.
    // AMBIENT_CAR_FAR: u8 count, per vehicle u16 server id.
    AMBIENT_CAR_FAR = 41,      // client -> server
    // Stand-in cars (RESEARCH §9.10 point 23). VC:MP sends a server vehicle to a
    // client only near its player, but a story car made far away (ASSIN1's
    // target) must exist and drive. A command that seats an AI ped in a server
    // vehicle the client does not have makes a local stand-in car there; the
    // leader's client reports it, the server hides its own vehicle (hidden
    // world), follows the reported position and wrecks it when the stand-in dies.
    // STANDIN_STATE: u8 count, per car u16 server id, f32 x, y, z, u8 flags (1 = wrecked or gone, 2 = the real car streamed in and took over,
    //   4 = not a stand-in: a real story car this client's AI drives; the server follows it while
    //   no VC:MP client syncs the car. Only the headless test bot sends 4 so far.)
    // STANDIN_DROP: u16 server id: the story deleted that car; delete the stand-in.
    STANDIN_STATE = 42,        // client -> server
    STANDIN_DROP = 43,         // server -> client
    // Onscreen clocks and counters: the server counts them in its own globals.
    // ONSCREEN: u8 frozen, u8 count, per item u8 kind (0 clock down, 1 clock up,
    // 2 counter), u16 global byte offset, i32 value, u8 counter type (bits 4-7: the
    // DISPLAY_NTH_ONSCREEN_COUNTER slot - 1), char[8] label
    // (empty: none). The client mirrors each value into the same global of its
    // own ScriptSpace and shows it with GTA's own onscreen timer/counter.
    ONSCREEN = 44,             // server -> client
    // RADIO_CLOCK: u32 ms of one server clock, at HELLO_ACK and every 10 s. Each
    // client places every radio station it is not playing at (clock + station
    // offset) % length, so a station starts at the same song and second everywhere.
    RADIO_CLOCK = 45,          // server -> client
    // Garages (docs/GARAGES_RESEARCH.md): the server owns every garage state.
    // GARAGES: u8 count, per garage i32 server handle, f32 x1 y1 z1 x2 y2 x3 y3 z3
    // (SET_GARAGE's corners), u8 client type (5 respray, 19 door only), u8 flags
    // (1 rotating door, 2 no special camera, 4 door open). The client defines a
    // garage the first time it sees it, then opens or closes its door to match.
    GARAGES = 46,              // server -> client
    // GARAGE_EVENT: i32 server handle, u8 charged (the game showed GA_2, the
    // "$100" message), i32 colour 1, i32 colour 2 (-1 unknown): this client's
    // Pay'n'Spray resprayed its player's car. The server charges, clears the
    // team's wanted level, sets the colours and answers HAS_RESPRAY_HAPPENED.
    GARAGE_EVENT = 47,         // client -> server
    // RESPRAY_STARS: u8 wanted level before a respray. Every game keeps it as
    // the flashing minimum SP's respray leaves (CWanted::Suspend) for 20 s, so
    // the whole team sees the same stars.
    RESPRAY_STARS = 48,        // server -> client
    // DRIVER_MONEY: i32 money of the player driving the car this client rides
    // in, twice a second while a passenger. The passenger's Pay'n'Spray checks
    // it instead of its own, so both games accept or refuse alike.
    DRIVER_MONEY = 49,         // server -> client
    // M6 saves (docs/SAVES_RESEARCH.md §4, S4): the save file to the saver's coop
    // client and back. The downlink is reliable but not ordered and the uplink is
    // clamped to 4095 bytes a message, so chunks carry their offset and at most
    // 4000 bytes. Old clients ignore these (the server then keeps its copy only).
    // SAVE_CHUNK: u32 save id, u32 total, u32 offset, u8 name length, name
    //   (letters, digits, - and _), bytes. With all `total` bytes the client
    //   writes coop_saves\NAME.vccs (.tmp, then rename) and answers SAVE_DONE.
    // SAVE_DONE: u32 save id, u8 ok, text (the path written, or the error).
    // LOAD_REQUEST: u32 request, text NAME (empty = the newest .vccs).
    // LOAD_CHUNK: u32 request, u32 total, u32 offset, bytes; total 0 = no such
    //   file, and the bytes are the reason.
    SAVE_CHUNK = 50,     // server -> client
    SAVE_DONE = 51,      // client -> server
    LOAD_REQUEST = 52,   // server -> client
    LOAD_CHUNK = 53,     // client -> server
    // The team's wanted level (docs/WANTED_RESEARCH.md §3); 54-59 stay the saves'.
    // WANTED_LEVEL: u8 team level, u8 the script's maximum, u8 police (1 = GTA's own
    //   wanted system runs: crimes raise it, cops chase and arrest). The client sets
    //   the maximum and the level with the game's own commands.
    // WANTED_REPORT: u8 the level the client's own game reached (a crime, SP's
    //   1-star decay); sent while the police are on and it differs from the team's.
    WANTED_LEVEL = 60,   // server -> client
    WANTED_REPORT = 61,  // client -> server
    // BUSTED: no payload. The client's own game arrested its player and has
    //   restarted him (GTA's police station, no VC:MP respawn).
    BUSTED = 62,         // client -> server
    // BLIPS: the server's blip table, drawn by each coop client with its own
    //   game's CRadar (RADAR_RESEARCH S3-S5). u8 count, then count x BLIP_RECORD:
    //   u32 id (the script's handle), u8 kind (0 coord, 1 contact point, 2 car,
    //   3 char, 4 a coord blip at x,y,z: object, pickup, the player), u8 bits
    //   (1 short range, 2 dim), u8 display (bit 0 marker, bit 1 radar icon),
    //   u8 colour, u8 scale, u8 sprite, u16 0, u32 target (car: 0x10000 + server
    //   vehicle id; char: the ped's shadow key), f32 x, y, z (fixed for coord
    //   kinds, the last known position for entities), u32 0. A blip left out is
    //   removed. Sent on a change (at most 4 Hz), every 2 s, and to a joiner.
    BLIPS = 63,          // server -> client
    // CUTSCENE_SKIP: no payload. The leader's game skipped the running cutscene
    //   (the headless test bot's fast mode). The server's cutscene ends as in SP:
    //   GET_CUTSCENE_TIME at its end, HAS_CUTSCENE_FINISHED, WAS_CUTSCENE_SKIPPED.
    CUTSCENE_SKIP = 64,  // client -> server
};

// CLIENT_PROBE kinds.
// PROBE_BLIP, a = blip handle: live (in use, generation matches), blip type,
//   entity handle, Draw3dMarkers lookup (1 = the pool's entity, 0 = null,
//   2 = another pointer, -1 = fault), pool GetAt non-null, mask of the four
//   radar lookup sites pointing at the client's stubs (1 3D car, 2 3D char,
//   4 DrawBlips car, 8 DrawBlips char).
// PROBE_DAMAGE, a = ped handle, b = damage: CPed::InflictDamage's result
//   (-1 = no ped or fault), health before and after (int, -1 = unread).
enum ProbeKind : uint8_t { PROBE_BLIP = 1, PROBE_DAMAGE = 2 };

constexpr uint32_t PED_STATE_RECORD = 29;   // bytes per PED_STATE ped
constexpr uint32_t BLIP_RECORD = 32;        // bytes per BLIPS blip

// ARG_NEAREST_PLAYER: i32 leader id, as ARG_PLAYER; the client takes the ped of
// the player nearest argument 0 (a kill order's target).
enum ExecArg : uint8_t { ARG_VALUE = 1, ARG_TEXT = 2, ARG_SHADOW = 3, ARG_OUT = 4, ARG_PLAYER = 5, ARG_VEHICLE = 6, ARG_NEAREST_PLAYER = 7 };

}  // namespace coop_protocol
