// vccoop client: a wrapper for VC:MP's game DLL.
//
// Installed in the coop version folder (%LOCALAPPDATA%\Vice City Multiplayer\0.4.7.C)
// under the name of the DLL it wraps (vcmp-steam.dll / vcmp-game.dll), with the
// original renamed to <name>.real.dll. VC:MP loads us; we load the real DLL and
// hook its message dispatch so the coop plugin can talk to us.
//
// Channel (both directions share the stock script-data messages):
//   server -> client: 0x6E, handled by the real DLL at RVA 0x140D20. We see
//     every body first; bodies starting with MAGIC are ours and never reach
//     the client's Squirrel scripts.
//   client -> server: 0x3E, built and sent the way the client's script
//     SendData does (vcmp+0x1D92B0, see send_to_server).
// Addresses are offsets into vcmp-game.dll 0.4.7.1 (vcmp+X is image
// base 0x10000000 + X); the bytes at both sites are identical in vcmp-steam.dll.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "../../shared/coop_protocol.hpp"

namespace {

constexpr uint32_t RVA_SCRIPT_DATA_HANDLER = 0x140D20;
constexpr uint8_t HANDLER_PROLOGUE[8] = {0x55, 0x8D, 0xAC, 0x24, 0xE8, 0xEE, 0xFF, 0xFF};

using coop_protocol::MAGIC;
using coop_protocol::HELLO;
using coop_protocol::HELLO_ACK;

HMODULE real = nullptr;
uintptr_t base = 0;

using Handler = int(__cdecl*)(void*, void*, const uint8_t*, uint32_t);
Handler original_handler = nullptr;

void log(const char* text) {
    OutputDebugStringA("[vccoop] ");
    OutputDebugStringA(text);
    OutputDebugStringA("\n");
    // One log per running game: the first takes vccoop_log.txt, a second game on
    // the same PC (two windows, 2026-09-28) vccoop_log_2.txt, and so on. A named
    // mutex per slot, held for the life of the process, marks a slot as taken.
    static std::string file;
    if (file.empty()) {
        char path[MAX_PATH];
        DWORD n = GetModuleFileNameA(real, path, MAX_PATH);
        const std::string dir = std::string(path, n).substr(0, std::string(path, n).find_last_of("\\/") + 1);
        for (int slot = 1; slot <= 8; ++slot) {
            const std::string name = "vccoop_log_slot_" + std::to_string(slot);
            HANDLE m = CreateMutexA(nullptr, FALSE, name.c_str());
            if (m && GetLastError() != ERROR_ALREADY_EXISTS) {
                file = dir + (slot == 1 ? "vccoop_log.txt" : "vccoop_log_" + std::to_string(slot) + ".txt");
                break;
            }
            if (m) CloseHandle(m);
        }
        if (file.empty()) file = dir + "vccoop_log.txt";
    }
    if (FILE* f = std::fopen(file.c_str(), "a")) {
        std::fprintf(f, "%s\n", text);
        std::fclose(f);
    }
}

void write_code(uintptr_t at, const uint8_t* bytes, size_t n) {
    DWORD old;
    VirtualProtect(reinterpret_cast<void*>(at), n, PAGE_EXECUTE_READWRITE, &old);
    std::memcpy(reinterpret_cast<void*>(at), bytes, n);
    VirtualProtect(reinterpret_cast<void*>(at), n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(at), n);
}

// Every stub comes from one RWX arena (a VirtualAlloc per stub reserved a 64 KB
// granule each). Zeroed; null when full.
uint8_t* alloc_code(size_t n) {
    constexpr size_t ARENA = 0x4000;
    static uint8_t* arena = nullptr;   // no magic static: the first call comes from DllMain
    static size_t used = 0;
    if (!arena) arena = static_cast<uint8_t*>(VirtualAlloc(nullptr, ARENA, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    n = (n + 15) & ~size_t(15);
    if (!arena || used + n > ARENA) return nullptr;
    used += n;
    return arena + used - n;
}

// __thiscall calls, spelled with __fastcall (ECX = this, EDX unused, callee
// cleans the stack, as thiscall does).
struct AddressOrGuid {   // RakNet::AddressOrGUID, passed by value (0x28 bytes)
    uint8_t bytes[0x28];
};
using AddressOrGuidCtor = void*(__fastcall*)(AddressOrGuid* self, void* edx, void* system_address);
using PeerSend = uint32_t(__fastcall*)(void* peer, void* edx, const char* data, int bytes, int priority,
                                       int reliability, int channel, AddressOrGuid to, int broadcast, uint32_t receipt);

// What the client's script SendData does (vcmp+0x1D92B0): a bitstream of
// u8 0x3E, u32 big-endian length, the bytes; then
// peer = [[base+0x42BD94]+4] and peer->Send(data, bytes, HIGH_PRIORITY (1),
// RELIABLE_ORDERED (3), channel 0, AddressOrGUID(UNASSIGNED_SYSTEM_ADDRESS
// at vcmp+0x417110), broadcast 1, 0) through vtable +0x50.
bool send_to_server(const uint8_t* data, uint32_t size) {
    void* holder = *reinterpret_cast<void**>(base + 0x42BD94);
    if (!holder) return false;
    void* peer = *static_cast<void**>(static_cast<void*>(static_cast<char*>(holder) + 4));
    if (!peer) return false;

    std::string msg(1, char(0x3E));
    for (int shift = 24; shift >= 0; shift -= 8) msg += char(size >> shift & 0xFF);
    msg.append(reinterpret_cast<const char*>(data), size);

    AddressOrGuid to;
    reinterpret_cast<AddressOrGuidCtor>(base + 0x6ECE0)(&to, nullptr, reinterpret_cast<void*>(base + 0x417110));
    auto send = (*static_cast<PeerSend**>(peer))[0x50 / 4];
    send(peer, nullptr, msg.data(), int(msg.size()), 1, 3, 0, to, 1, 0);
    return true;
}

void send_message(uint8_t type, const std::string& payload) {
    std::string msg(MAGIC, 4);
    msg += char(type);
    msg += payload;
    if (!send_to_server(reinterpret_cast<const uint8_t*>(msg.data()), uint32_t(msg.size())))
        log("send failed: no network peer yet");
}

// ---- GTA: Vice City 1.0 (gta-vc.exe 1.0, found in GAME_FILES/gta-vc-open.exe) ----
// The Steam exe has other addresses. The exe is recognised by the DO_FADE case
// of the script command switch. VC:MP moves TheCamera (0x7E4688 in the exe) to
// its own memory and rewrites every reference, so the live camera is read from
// that case's `mov ecx, imm32`.
constexpr uintptr_t CAMERA_FADE = 0x46FBCB;          // CCamera::Fade(float seconds, int16 direction)
constexpr uintptr_t CAMERA_SET_FADE_COLOUR = 0x46BA35;   // CCamera::SetFadeColour(u8 r, u8 g, u8 b)
constexpr uintptr_t SCRIPT_DO_FADE_CALL = 0x454120;  // mov ecx, TheCamera; ... call CCamera::Fade

std::string hex_bytes(uintptr_t address, size_t n) {
    std::string out;
    char b[4];
    for (size_t i = 0; i < n; ++i) {
        std::snprintf(b, sizeof b, "%02X ", reinterpret_cast<uint8_t*>(address)[i]);
        out += b;
    }
    return out;
}

bool is_gta_10() {
    static const bool yes = [] {
        auto site = reinterpret_cast<const uint8_t*>(SCRIPT_DO_FADE_CALL);
        int32_t rel;
        std::memcpy(&rel, site + 0x11, 4);
        bool ok = site[0] == 0xB9 && std::memcmp(site + 5, "\x50\x50\xD8\x0D\xC0\x94\x68\x00\xD9\x1C\x24\xE8", 12) == 0 &&
                  SCRIPT_DO_FADE_CALL + 0x15 + rel == CAMERA_FADE;
        char exe[MAX_PATH];
        const DWORD n = GetModuleFileNameA(nullptr, exe, MAX_PATH);
        exe[n < MAX_PATH ? n : MAX_PATH - 1] = 0;
        log((std::string("exe ") + exe + (ok ? " is GTA VC 1.0" : " is not GTA VC 1.0") +
             "; DO_FADE site " + hex_bytes(SCRIPT_DO_FADE_CALL, 0x15) + "; Fade " + hex_bytes(CAMERA_FADE, 8) +
             "; SetFadeColour " + hex_bytes(CAMERA_SET_FADE_COLOUR, 8)).c_str());
        return ok;
    }();
    return yes;
}

void fade(const uint8_t* p, uint32_t size) {   // FADE payload
    if (size < 9) return;
    if (!is_gta_10()) {
        log("fade ignored: not the GTA VC 1.0 exe");
        return;
    }
    uint32_t ms;
    uint16_t direction;
    std::memcpy(&ms, p, 4);
    std::memcpy(&direction, p + 4, 2);
    using SetColour = void(__fastcall*)(void*, void*, int, int, int);
    using Fade = void(__fastcall*)(void*, void*, float, int);
    void* camera;
    std::memcpy(&camera, reinterpret_cast<void*>(SCRIPT_DO_FADE_CALL + 1), 4);
    reinterpret_cast<SetColour>(CAMERA_SET_FADE_COLOUR)(camera, nullptr, p[6], p[7], p[8]);
    reinterpret_cast<Fade>(CAMERA_FADE)(camera, nullptr, ms / 1000.0f, direction);
}

// Widescreen. SWITCH_WIDESCREEN and the cutscene both go through CCamera:
// SetWideScreenOn (0x46B875) writes m_WideScreenOn (+0x6D) itself, but
// SetWideScreenOff (0x46B863) only asks for it (m_bWantsToSwitchWidescreenOff,
// +0x6C) and CCamera::ProcessWideScreenOn clears the flag on the next camera
// process -- which VC:MP never runs, since it drives the camera itself. So a
// cutscene left the bars and the hidden HUD behind for good (HOTEL, LAWYER1).
// The flag alone is not enough: the black bars are the reduced viewport, and
// ProcessWideScreenOn (inlined at 0x46C6BF, `cmp byte [ebx+0x6C], 0`) also
// zeroes m_fFOV_Wide_Screen (+0x138), m_ScreenReductionPercentage (+0x154, 30.0
// while on) and m_fWideScreenReductionAmount (+0x180). All five are written
// here, exactly as that code does.
constexpr uintptr_t CAMERA_WIDESCREEN_ON = 0x6D, CAMERA_WIDESCREEN_WANTS_OFF = 0x6C;
constexpr uintptr_t CAMERA_FOV_WIDE = 0x138, CAMERA_SCREEN_REDUCTION = 0x154, CAMERA_REDUCTION_AMOUNT = 0x180;

int clear_widescreen_guarded(uint8_t* camera, float& reduction) {   // no C++ objects here: __try needs a plain frame
    __try {
        const int was = camera[CAMERA_WIDESCREEN_ON];
        std::memcpy(&reduction, camera + CAMERA_SCREEN_REDUCTION, 4);
        camera[CAMERA_WIDESCREEN_ON] = 0;
        camera[CAMERA_WIDESCREEN_WANTS_OFF] = 0;
        const float zero = 0.0f;
        std::memcpy(camera + CAMERA_FOV_WIDE, &zero, 4);
        std::memcpy(camera + CAMERA_SCREEN_REDUCTION, &zero, 4);
        std::memcpy(camera + CAMERA_REDUCTION_AMOUNT, &zero, 4);
        return was;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

void clear_widescreen() {
    if (!is_gta_10()) return;
    uint8_t* camera;
    std::memcpy(&camera, reinterpret_cast<void*>(SCRIPT_DO_FADE_CALL + 1), 4);
    float reduction = -1.0f;
    const int was = clear_widescreen_guarded(camera, reduction);
    char text[80];
    std::snprintf(text, sizeof text, "widescreen cleared (was %d, screen reduction %.1f%%)", was, reduction);
    log(text);
}

// The area detour writes this from the real frame thread. `game_thread_id` is
// taken where HELLO arrives, which is the same thread only if VC:MP handles
// script data inside its frame; the "thread" numbers in the log say which.
volatile DWORD frame_thread_id = 0;

// cDMAudio (DMAudio 0xA10B8A) mission audio wrappers; all thiscall, slot 0-based.
// Found at the script cases LOAD/HAS_LOADED/PLAY/HAS_FINISHED (0x45AB00..),
// SET_MISSION_AUDIO_POSITION and CLEAR_MISSION_AUDIO (0x608B44).
constexpr uintptr_t DM_AUDIO = 0xA10B8A;
constexpr uintptr_t AUDIO_PRELOAD = 0x5F9820;        // (u8 slot, const char* name)
constexpr uintptr_t AUDIO_LOADING_STATUS = 0x5F9800; // u8 (u8 slot), 1 = loaded
constexpr uintptr_t AUDIO_PLAY = 0x5F97B0;           // (u8 slot)
constexpr uintptr_t AUDIO_IS_FINISHED = 0x5F9790;    // bool (u8 slot)
constexpr uintptr_t AUDIO_CLEAR = 0x5F9770;          // (u8 slot)
constexpr uintptr_t AUDIO_SET_LOCATION = 0x5F97D0;   // (u8 slot, float x, y, z)

void mission_audio(uint8_t type, const uint8_t* p, uint32_t size) {
    if (size < 3 || p[0] > 1) return;
    if (!is_gta_10()) {
        log("mission audio ignored: not the GTA VC 1.0 exe");
        return;
    }
    auto dm = reinterpret_cast<void*>(DM_AUDIO);
    int slot = p[0];
    using SlotFn = uint8_t(__fastcall*)(void*, void*, int);
    switch (type) {
    case coop_protocol::AUDIO_LOAD:
        if (size >= 11) {
            char name[9] = {};
            for (int i = 0; i < 8; ++i) name[i] = char(std::tolower(p[3 + i]));
            reinterpret_cast<void(__fastcall*)(void*, void*, int, const char*)>(AUDIO_PRELOAD)(dm, nullptr, slot, name);
            log((std::string("mission audio load slot ") + char('1' + slot) + " '" + name + "'").c_str());
        }
        break;
    case coop_protocol::AUDIO_PLAY: {
        int status = reinterpret_cast<SlotFn>(AUDIO_LOADING_STATUS)(dm, nullptr, slot);
        // Logged on both sides of the call: the game froze right here twice, and
        // the log has to say whether it was this call or what came after it. The
        // thread ids tell us whether script data runs on the frame thread at all.
        char text[128];
        std::snprintf(text, sizeof text, "mission audio play slot %d, loading status %d; this thread %lu, frame thread %lu",
                      slot + 1, status, GetCurrentThreadId(), frame_thread_id);
        log(text);
        reinterpret_cast<SlotFn>(AUDIO_PLAY)(dm, nullptr, slot);
        log("mission audio play returned");
        break;
    }
    case coop_protocol::AUDIO_CLEAR:
        reinterpret_cast<SlotFn>(AUDIO_CLEAR)(dm, nullptr, slot);
        break;
    case coop_protocol::AUDIO_POSITION:
        if (size >= 13) {
            float xyz[3];
            std::memcpy(xyz, p + 1, 12);
            reinterpret_cast<void(__fastcall*)(void*, void*, int, float, float, float)>(AUDIO_SET_LOCATION)(
                dm, nullptr, slot, xyz[0], xyz[1], xyz[2]);
        }
        break;
    case coop_protocol::AUDIO_QUERY: {
        std::string reply(p, p + 3);   // slot, gen
        const int loaded = reinterpret_cast<SlotFn>(AUDIO_LOADING_STATUS)(dm, nullptr, slot);
        const int finished = reinterpret_cast<SlotFn>(AUDIO_IS_FINISHED)(dm, nullptr, slot) ? 1 : 0;
        reply += char(loaded);
        reply += char(finished);
        send_message(coop_protocol::AUDIO_STATUS, reply);
        static int logged = 0;   // the scene waits on these; the first few are worth a line
        if (logged < 4) {
            ++logged;
            char text[96];
            std::snprintf(text, sizeof text, "mission audio query slot %d: loaded %d, finished %d", slot + 1, loaded, finished);
            log(text);
        }
        break;
    }
    }
}

// PICKUP_SOUND: u32 sound, u32 param -> cDMAudio::PlayFrontEndSound (thiscall,
// ret 8). DMAudio and the function come from the adrenaline case of 1.0's
// GivePlayerGoodiesWithPickUpMI: `mov ecx, imm32` at 0x43D95B, `call rel32` at
// 0x43D976 (-> 0x5F9960). Plain frame for __try.
void play_pickup_sound_guarded(uint32_t sound, uint32_t param, int& result) {
    __try {
        auto mov = reinterpret_cast<const uint8_t*>(0x43D95B), call = reinterpret_cast<const uint8_t*>(0x43D976);
        if (mov[0] != 0xB9 || call[0] != 0xE8) {
            result = -1;
            return;
        }
        uintptr_t dm, fn;
        int32_t rel;
        std::memcpy(&dm, mov + 1, 4);
        std::memcpy(&rel, call + 1, 4);
        fn = reinterpret_cast<uintptr_t>(call) + 5 + rel;
        reinterpret_cast<void(__fastcall*)(void*, void*, int, int)>(fn)(reinterpret_cast<void*>(dm), nullptr, int(sound),
                                                                       int(param));
        result = 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        result = -2;
    }
}

void pickup_sound(const uint8_t* p, uint32_t size) {
    if (size < 8 || !is_gta_10()) return;
    uint32_t sound, param;
    std::memcpy(&sound, p, 4);
    std::memcpy(&param, p + 4, 4);
    int result = 0;
    play_pickup_sound_guarded(sound, param, result);
    static int logged = 0;
    if (result != 1 || logged < 3) {
        ++logged;
        char text[96];
        std::snprintf(text, sizeof text, "pickup sound 0x%X param %u: %s", sound, param,
                      result == 1 ? "played" : result == -1 ? "unexpected bytes, not played" : "fault");
        log(text);
    }
}

// ---- EXEC: one main.scm command through the game's own command handlers ----
// VC:MP NOPs out CRunningScript::ProcessOneCommand (0x44FBE0, 256 bytes) to stop
// the SCM, but leaves the per-range handlers ProcessCommandsXToY intact. So we
// do the dispatcher's part: a zeroed CRunningScript (0x88 bytes; m_nIp +0x10,
// locals +0x30, m_bCondResult +0x79, m_bNotFlag +0x82) with m_nIp just past
// the opcode of bytes we build, then handler(command). The handlers read
// ScriptSpace[m_nIp] with a 32-bit add, so m_nIp = buffer - ScriptSpace points
// at our buffer. Outputs go to locals 0.., then into `shadow`.
constexpr uintptr_t SCRIPT_SPACE = 0x821280;   // not moved: CollectParameters is unpatched
// VC:MP also NOPs ProcessCommands0To99 (0x44B400) and the helpers after it
// (0x44BD90..0x44FFFC): commands 0-99 cannot run here.
constexpr uintptr_t COMMAND_HANDLERS[15] = {   // int8 thiscall CRunningScript::ProcessCommands<n*100>To<n*100+99>(int)
    0x44B400, 0x446390, 0x444BE0, 0x453670, 0x451F90, 0x457580, 0x456E20, 0x455030,
    0x45B220, 0x458EC0, 0x6084C0, 0x606730, 0x630650, 0x62E940, 0x637600,
};
constexpr int MI_SPECIAL01 = 109;
// CStreaming::RequestModel's `mov al, [ebp + ms_aInfoForModel+8]` (0x40E329).
// VC:MP moves the array to extend model ids. CStreamingInfo is 20 bytes:
// m_loadState +8, m_flags +9, m_position +12, m_size +16.
constexpr uintptr_t REQUEST_MODEL_LOAD_STATE_IMM = 0x40E32B;

// CGame::currArea (0x978810) is replaced by VC:MP: at load it points the game's
// references at its own int (vcmp-game.dll +0x42BC2C), which it recomputes every
// frame from the local player's position (+0x102580). The script's
// SET_AREA_VISIBLE still writes 0x978810, which nothing reads. While a script
// area is active (`area_override` >= 0), a detour at VC:MP's
// `cmp [area], esi; je` (+0x102EEE, just before `mov [area], esi`) replaces the
// computed area with it.
constexpr uintptr_t VCMP_AREA = 0x42BC2C;
constexpr uintptr_t VCMP_AREA_CMP = 0x102EEE;
int32_t area_override = -1;
float scene_at[3] = {};   // the last LOAD_SCENE point, re-used when a cutscene starts

// Sets VC:MP's area value at once, without waiting for its per-frame update.
// Own function: __try needs a frame without C++ objects.
bool write_vcmp_area(int32_t area) {
    __try {
        *reinterpret_cast<int32_t*>(base + VCMP_AREA) = area;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// CStreaming::RemoveBuildingsNotInArea(int area), cdecl. VC:MP calls it itself
// when its own area value changes; writing that value from here changes nothing
// it would notice, so the call is made here -- otherwise the city keeps its
// geometry around an interior, which single player hides.
constexpr uintptr_t REMOVE_BUILDINGS_NOT_IN_AREA = 0x40DAA0;

bool remove_buildings_not_in_area(int32_t area) {   // no C++ objects here: __try needs a plain frame
    __try {
        reinterpret_cast<void(__cdecl*)(int32_t)>(REMOVE_BUILDINGS_NOT_IN_AREA)(area);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Islands: VC keeps the big map pieces (ground, roads) of one island at a time.
// CStreaming's island switch (0x40DFB0, skipped while a cutscene is processing)
// compares the player's level (CTheZones::m_CurrLevel, `mov ebx, [..]` at
// 0x40DFC8) with CGame::currLevel (`cmp eax, [..]` at 0x40DFD8) and switches to
// the player's island when they differ. LOAD_SCENE sets currLevel to the scene's
// island, but the script teleports the player only later, so on the next frames
// the game switched back and a scene on the other island had no ground.
// `level_override` (set after EXEC LOAD_SCENE) stands in for the player's level
// until the player really is on that island, or CLEAR_CUTSCENE.
constexpr uintptr_t ISLAND_PLAYER_LEVEL_LOAD = 0x40DFC8;
constexpr uintptr_t ISLAND_CURRENT_LEVEL_CMP = 0x40DFD8;
int32_t level_override = -1;

int32_t current_level() {   // CGame::currLevel through the island switch's own address
    uintptr_t a;
    std::memcpy(&a, reinterpret_cast<void*>(ISLAND_CURRENT_LEVEL_CMP + 2), 4);
    return *reinterpret_cast<const int32_t*>(a);
}

bool install_island_hook() {
    auto site = reinterpret_cast<uint8_t*>(ISLAND_PLAYER_LEVEL_LOAD);
    auto cmp = reinterpret_cast<uint8_t*>(ISLAND_CURRENT_LEVEL_CMP);
    if (site[0] != 0x8B || site[1] != 0x1D || cmp[0] != 0x3B || cmp[1] != 0x05) return false;
    uint32_t player_level;
    std::memcpy(&player_level, site + 2, 4);
    auto stub = alloc_code(64);
    if (!stub) return false;
    const uint32_t ov = uint32_t(reinterpret_cast<uintptr_t>(&level_override));
    uint8_t* p = stub;
    auto put = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) *p++ = x; };
    auto put32 = [&](uint32_t v) { std::memcpy(p, &v, 4); p += 4; };
    put({0x8B, 0x1D}); put32(ov);                                  // mov ebx, [level_override]
    put({0x83, 0xFB, 0xFF});                                       // cmp ebx, -1
    put({0x74, 0x12});                                             // je real
    put({0x3B, 0x1D}); put32(player_level);                        // cmp ebx, [m_CurrLevel]
    put({0x75, 0x10});                                             // jne back (player not there yet: keep the override)
    put({0xC7, 0x05}); put32(ov); put32(0xFFFFFFFF);               // mov [level_override], -1 (arrived)
    put({0x8B, 0x1D}); put32(player_level);                        // real: mov ebx, [m_CurrLevel] (the replaced instruction)
    put({0xE9}); put32(uint32_t(site + 6 - (p + 4)));              // back: jmp to the instruction after it
    uint8_t jump[6] = {0xE9, 0, 0, 0, 0, 0x90};
    const int32_t rel = int32_t(stub - (site + 5));
    std::memcpy(jump + 1, &rel, 4);
    write_code(uintptr_t(site), jump, 6);
    return true;
}

// ---- watchdog: where the game thread is when frames stop ---------------------
// VC:MP's area update runs once per frame; its detour counts `frames`. A thread
// started at HELLO checks the count every second. After 3 s without a frame it
// suspends the game thread (the one handling server messages) and logs EIP and
// the stack values that point into gta-vc.exe or VC:MP's DLL, up to 3 times.
// Everything is read while suspended and logged after resuming (log() takes CRT
// locks the frozen thread may hold).
volatile LONG frames = 0;
HANDLE game_thread = nullptr;
DWORD game_thread_id = 0;

// Single-step trace of the game thread (trap flag + vectored handler): the
// EIP of each of the next TRACE_STEPS instructions.
constexpr LONG TRACE_STEPS = 20000;
uint32_t trace_eips[TRACE_STEPS];
volatile LONG trace_count = -1;   // -1 = not tracing

LONG CALLBACK trace_handler(EXCEPTION_POINTERS* e) {
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || GetCurrentThreadId() != game_thread_id || trace_count < 0)
        return EXCEPTION_CONTINUE_SEARCH;
    const LONG k = InterlockedIncrement(&trace_count) - 1;   // one atomic slot: the watchdog may stop us between reads
    if (k >= TRACE_STEPS) return EXCEPTION_CONTINUE_EXECUTION;   // stopped: swallow the last step
    trace_eips[k] = e->ContextRecord->Eip;
    if (k + 1 < TRACE_STEPS) e->ContextRecord->EFlags |= 0x100;
    return EXCEPTION_CONTINUE_EXECUTION;
}

uintptr_t vcmp_image_end() {   // end of VC:MP's DLL image
    static uintptr_t end = 0;
    if (!end) {
        __try {
            auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
            end = base + reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew)->OptionalHeader.SizeOfImage;
        } __except (EXCEPTION_EXECUTE_HANDLER) { end = base; }
    }
    return end;
}

// Stack values from `esp` that point into gta-vc.exe or VC:MP's DLL (candidate
// return addresses), appended to text at n.
int append_stack(char* text, size_t size, int n, uint32_t esp) {
    uint32_t stack[512] = {};
    SIZE_T got = 0;
    ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(uintptr_t(esp)), stack, sizeof stack, &got);
    const uintptr_t vcmp_end = vcmp_image_end();
    for (size_t i = 0; i < got / 4 && n < int(size) - 40; ++i) {
        const uint32_t v = stack[i];
        if (v >= 0x401000 && v < 0x680000) n += std::snprintf(text + n, size - n, " +%X:exe %X", unsigned(i * 4), v);
        else if (v >= base && v < vcmp_end) n += std::snprintf(text + n, size - n, " +%X:vcmp+%X", unsigned(i * 4), unsigned(v - base));
    }
    return n;
}

// Watching one byte: who writes it. Debug registers are per thread and cannot
// be set on the running thread from outside it, so the arming happens inside a
// private exception raised on that thread -- the kernel restores the whole
// CONTEXT the handler edits (the method that found VC:MP's vehicle status
// write, §9.9). The hit arrives as EXCEPTION_SINGLE_STEP with Dr6 bit 0 set.
constexpr DWORD WATCH_ARM_EXCEPTION = 0x60637A01;
volatile uintptr_t watch_address = 0;
volatile LONG watch_hits = 0;
constexpr LONG WATCH_MAX_HITS = 6;
const char* watch_name = "";
// Width of the current watch, in bytes: 1 (the widescreen byte) or 4 (a float
// health field, below). DR7's LEN0 field is 00 for 1 byte and 11 for 4 bytes;
// a 4-byte watch also needs `address` 4-byte aligned (a debug-register rule,
// not this game's).
volatile int watch_width = 1;
// Only writes that leave the watched 4 bytes zero count (and get logged): for a
// field written thousands of times per session where only the bad write matters.
volatile bool watch_zero_only = false;

void watch_byte(uintptr_t address, const char* name, int width = 1, bool zero_only = false) {   // call on the game thread
    watch_address = address;
    watch_hits = 0;
    watch_name = name;
    watch_width = width;
    watch_zero_only = zero_only;
    RaiseException(WATCH_ARM_EXCEPTION, 0, 0, nullptr);
}

LONG CALLBACK watch_handler(EXCEPTION_POINTERS* e) {
    const DWORD code = e->ExceptionRecord->ExceptionCode;
    CONTEXT* c = e->ContextRecord;
    if (code == WATCH_ARM_EXCEPTION) {
        c->Dr0 = watch_address;
        const uint32_t len_bits = (watch_width == 4 ? 3u : 0u) << 18;   // LEN0: 00 = 1 byte, 11 = 4 bytes
        c->Dr7 = 0x00010101 | len_bits;   // L0 + LE, R/W0 = write (01)
        c->Dr6 = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code != EXCEPTION_SINGLE_STEP || !(c->Dr6 & 1)) return EXCEPTION_CONTINUE_SEARCH;
    c->Dr6 = 0;
    if (watch_zero_only) {
        uint32_t now;
        std::memcpy(&now, reinterpret_cast<const void*>(watch_address), 4);
        if (now != 0) return EXCEPTION_CONTINUE_EXECUTION;
    }
    const LONG hit = ++watch_hits;
    if (hit <= WATCH_MAX_HITS) {
        const uintptr_t vcmp_end = vcmp_image_end();
        char text[1024];
        int n = std::snprintf(text, sizeof text, "watch %s hit %ld: written just before eip 0x%X", watch_name, hit, unsigned(c->Eip));
        if (c->Eip >= base && c->Eip < vcmp_end)
            n += std::snprintf(text + n, sizeof text - n, " (vcmp+%X)", unsigned(c->Eip - base));
        if (watch_zero_only) {
            n += std::snprintf(text + n, sizeof text - n, ", value 0; stack:");
        } else if (watch_width == 4) {
            float v;
            std::memcpy(&v, reinterpret_cast<const void*>(watch_address), 4);
            n += std::snprintf(text + n, sizeof text - n, ", value %g; stack:", double(v));
        } else {
            n += std::snprintf(text + n, sizeof text - n, ", value %u; stack:", *reinterpret_cast<const uint8_t*>(watch_address));
        }
        append_stack(text, sizeof text, n, c->Esp);
        log(text);
    }
    if (hit >= WATCH_MAX_HITS) c->Dr0 = 0, c->Dr7 = 0;   // one burst is enough
    return EXCEPTION_CONTINUE_EXECUTION;
}

// First-chance exceptions (VC:MP catches crashes and only reports them online):
// the first 10 are logged with registers and stack. Exceptions inside
// run_command are skipped: EXEC logs those itself ("exec ... crashed in the
// game"), and they used to use up all 10 before the crash that mattered.
int in_run_command = 0;   // game thread only
LONG CALLBACK crash_logger(EXCEPTION_POINTERS* e) {
    const DWORD code = e->ExceptionRecord->ExceptionCode;
    static LONG logged = 0;
    // 0xE0000001: our own guarded readers' "bytes differ", caught where raised.
    if (code < 0xC0000000 || code == 0xE0000001 || logged >= 10 || in_run_command || !game_thread_id ||
        GetCurrentThreadId() != game_thread_id)
        return EXCEPTION_CONTINUE_SEARCH;
    ++logged;
    const CONTEXT* c = e->ContextRecord;
    const uintptr_t vcmp_end = vcmp_image_end();
    char text[4096];
    int n = std::snprintf(text, sizeof text, "exception 0x%X at eip 0x%X%s (%s 0x%X) thread %s; eax %X ebx %X ecx %X edx %X esi %X edi %X ebp %X esp %X; stack:",
                          code, c->Eip, c->Eip >= base && c->Eip < vcmp_end ? " (vcmp)" : "",
                          e->ExceptionRecord->NumberParameters >= 2 && e->ExceptionRecord->ExceptionInformation[0] ? "writing" : "reading",
                          e->ExceptionRecord->NumberParameters >= 2 ? unsigned(e->ExceptionRecord->ExceptionInformation[1]) : 0u,
                          GetCurrentThreadId() == game_thread_id ? "game" : "other", c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi,
                          c->Ebp, c->Esp);
    append_stack(text, sizeof text, n, c->Esp);
    log(text);
    return EXCEPTION_CONTINUE_SEARCH;
}

DWORD WINAPI watchdog(void*) {
    const uintptr_t vcmp_end = vcmp_image_end();
    LONG last = frames;
    int still = 0, dumps = 0;
    for (;;) {
        Sleep(1000);
        LONG now = frames;
        still = now == last ? still + 1 : 0;
        last = now;
        if (still < 3 || dumps >= 3) {
            // Frames back after a reported freeze: it was a pause (lost focus, a
            // long load), not a hang. Worth one line, so a log does not end on a
            // freeze that fixed itself.
            if (still == 0 && dumps) log("watchdog: frames again");
            if (still == 0) dumps = 0;
            continue;
        }
        ++dumps;
        // `game_thread` is the one HELLO arrived on; the logs show it is also the
        // frame thread ("this thread N, frame thread N").
        CONTEXT ctx = {};
        ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        uint32_t stack[512] = {};
        SIZE_T got = 0;
        if (SuspendThread(game_thread) == DWORD(-1)) continue;
        const BOOL ok = GetThreadContext(game_thread, &ctx);
        if (ok) ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(uintptr_t(ctx.Esp)), stack, sizeof stack, &got);
        ResumeThread(game_thread);
        char text[8192];
        int n = std::snprintf(text, sizeof text, "watchdog: no frame for %d s; eip 0x%X%s esp 0x%X eax %X ebx %X ecx %X edx %X esi %X edi %X ebp %X; stack:",
                              still, ctx.Eip, ctx.Eip >= base && ctx.Eip < vcmp_end ? " (vcmp)" : "", ctx.Esp, ctx.Eax, ctx.Ebx,
                              ctx.Ecx, ctx.Edx, ctx.Esi, ctx.Edi, ctx.Ebp);
        for (size_t i = 0; i < got / 4 && n < int(sizeof text) - 40; ++i) {
            const uint32_t v = stack[i];
            if (v >= 0x401000 && v < 0x680000) n += std::snprintf(text + n, sizeof text - n, " +%X:exe %X", unsigned(i * 4), v);
            else if (v >= base && v < vcmp_end) n += std::snprintf(text + n, sizeof text - n, " +%X:vcmp+%X", unsigned(i * 4), unsigned(v - base));
        }
        log(text);
        // Only trace a thread that is actually running game code. Tracing one
        // parked in a Windows wait killed the game twice (Event Log: gta-vc.exe,
        // exception 0x80000004 STATUS_SINGLE_STEP in ntdll): the trap flag fires
        // where nothing handles it. A stopped frame counter can simply mean the
        // window lost focus, and a diagnostic must not be what ends the session.
        const bool in_game_code = (ctx.Eip >= 0x401000 && ctx.Eip < 0x680000) || (ctx.Eip >= base && ctx.Eip < vcmp_end);
        if (dumps != 1 || !in_game_code) continue;
        // Trace: set the trap flag, let it run, then log every control transfer
        // (next EIP not within 16 bytes after the previous one), first 400.
        static bool trace_added = false;   // one handler node for the session, not one per freeze
        if (!trace_added) trace_added = AddVectoredExceptionHandler(1, trace_handler) != nullptr;
        trace_count = 0;
        if (SuspendThread(game_thread) != DWORD(-1)) {
            CONTEXT c = {};
            c.ContextFlags = CONTEXT_CONTROL;
            if (GetThreadContext(game_thread, &c)) {
                c.EFlags |= 0x100;
                SetThreadContext(game_thread, &c);
            }
            ResumeThread(game_thread);
        }
        for (int w = 0; w < 50 && trace_count < TRACE_STEPS; ++w) Sleep(100);
        {
            const LONG steps = (std::min)(InterlockedExchange(&trace_count, TRACE_STEPS), TRACE_STEPS);   // stop
            n = std::snprintf(text, sizeof text, "watchdog trace, %ld steps, transfers from->to:", steps);
            int shown = 0;
            for (LONG k = 1; k < steps && shown < 400 && n < int(sizeof text) - 24; ++k) {
                const uint32_t a = trace_eips[k - 1], b = trace_eips[k];
                if (b > a && b <= a + 16) continue;
                n += std::snprintf(text + n, sizeof text - n, " %X>%X", a, b);
                ++shown;
            }
            log(text);
        }
        // CWorld::ms_listMovingEntityPtrs (`mov esi, [head]` at 0x4D76AF in CWorld::Process):
        // the first 40 nodes (item +0, next +8), to see whether the list cycles.
        n = std::snprintf(text, sizeof text, "watchdog moving list (item/next):");
        uint32_t head_at = 0, node = 0;
        HANDLE self = GetCurrentProcess();
        if (ReadProcessMemory(self, reinterpret_cast<void*>(0x4D76B1), &head_at, 4, nullptr) &&
            ReadProcessMemory(self, reinterpret_cast<void*>(uintptr_t(head_at)), &node, 4, nullptr)) {
            for (int k = 0; k < 40 && node && n < int(sizeof text) - 32; ++k) {
                uint32_t rec[3] = {};
                if (!ReadProcessMemory(self, reinterpret_cast<void*>(uintptr_t(node)), rec, sizeof rec, nullptr)) break;
                n += std::snprintf(text + n, sizeof text - n, " %X:%X/%X", node, rec[0], rec[2]);
                node = rec[2];
            }
        }
        log(text);
        // 40 samples 10 ms apart: eip/esp/ebx/esi, to see the loop's extent.
        // Plus the slot holding CWorld::Process's ProcessControl return address
        // (0x4D771E, found in the first dump) and the two saved registers under it
        // (CCivilianPed::ProcessControl pushes ebx = entity, esi = next node): if
        // they change, the world loop is still iterating.
        uintptr_t slot = 0;
        for (size_t i = 0; i < got / 4; ++i)
            if (stack[i] == 0x4D771E) slot = uintptr_t(ctx.Esp) + i * 4;
        n = std::snprintf(text, sizeof text, "watchdog samples (eip/esp/ebx/esi; [slot 0x%X]/[-4]/[-8]):", unsigned(slot));
        for (int s = 0; s < 40 && n < int(sizeof text) - 64; ++s) {
            Sleep(10);
            CONTEXT c = {};
            c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            uint32_t frame[3] = {};
            if (SuspendThread(game_thread) == DWORD(-1)) break;
            GetThreadContext(game_thread, &c);
            if (slot) ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(slot - 8), frame, sizeof frame, nullptr);
            ResumeThread(game_thread);
            n += std::snprintf(text + n, sizeof text - n, " %X/%X/%X/%X;%X/%X/%X", c.Eip, c.Esp, c.Ebx, c.Esi, frame[2], frame[1],
                               frame[0]);
        }
        log(text);
    }
    return 0;
}

void start_watchdog() {
    static bool started = false;
    if (started) return;
    started = true;
    game_thread_id = GetCurrentThreadId();
    game_thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, game_thread_id);
    if (game_thread) CloseHandle(CreateThread(nullptr, 0, watchdog, nullptr, 0, nullptr));
    log(game_thread ? "watchdog started" : "watchdog: cannot open the game thread");
}

// VC:MP looks up the net player in each vehicle seat (vcmp-game.dll +0x110E90,
// called for every seat, e.g. when it streams a vehicle out). A seat holding a
// ped that is not a net player's (a script ped) logs "NO NETPLAYER" / "INTERNAL
// PED MISMATCH" and crashes on purpose (+0x1F8270: jmp 0xDEADC0DE); VC:MP's
// handler then carries on with a half-done frame. The log and crash calls are
// NOPed, so the lookup returns 0 (no player), as for an empty seat; GTA's
// ~CVehicle then flags the ped for removal.
bool patch_seat_player_check() {
    struct Site { uint32_t rva; uint8_t bytes[5]; };
    const Site sites[] = {
        {0x110F19, {0xE8, 0x22, 0x73, 0x0E, 0x00}}, {0x110F21, {0xE8, 0x4A, 0x73, 0x0E, 0x00}},
        {0x110F68, {0xE8, 0xD3, 0x72, 0x0E, 0x00}}, {0x110F70, {0xE8, 0xFB, 0x72, 0x0E, 0x00}},
        // Vehicle destroy (+0x10CF00): after ejecting the net players, a seat still
        // occupied is "A player is still at slot %d of vehicle %d" + crash.
        {0x10D0F7, {0xE8, 0x44, 0xB1, 0x0E, 0x00}}, {0x10D0FF, {0xE8, 0x6C, 0xB1, 0x0E, 0x00}},
    };
    for (const Site& s : sites)
        if (std::memcmp(reinterpret_cast<void*>(base + s.rva), s.bytes, 5) != 0) return false;
    const uint8_t nops[5] = {0x90, 0x90, 0x90, 0x90, 0x90};
    for (const Site& s : sites) write_code(base + s.rva, nops, 5);
    return true;
}

// CPlayerPed::GetPlayerInfoForThisPlayerPed (0x531D40) returns null unless the
// ped is the player's; GTA calls it for any vehicle driver (e.g. 0x5C91F0).
// VC:MP jumps it to +0x117D70, which returns &Players[ped id] (id at +0x36A,
// CPlayerInfo 0x170 bytes, array imm32 at +0x117D8E) without a range check: for
// a script ped (id 0xFFFF, see mark_script_ped) that is a wild pointer and the
// game crashed. Null does not work either: VC:MP rewrote the callers' null checks
// (e.g. 0x5C91F5 `test eax,eax; je` -> `test ecx,ecx; je +9`) and they read
// CPlayerInfo +0x147 directly. The exe's jump is pointed at this stub instead:
// the same result for ids 0..100, otherwise a zeroed CPlayerInfo with +0x147 = 1,
// which takes the branch the original null took (0x5C9210, 0x5C9570, 0x5C97E0).
bool install_player_info_hook() {
    auto site = reinterpret_cast<uint8_t*>(0x531D40);
    int32_t rel;
    std::memcpy(&rel, site + 1, 4);
    const uintptr_t vcmp_stub = base + 0x117D70;
    auto imul = reinterpret_cast<const uint8_t*>(vcmp_stub + 0x17);   // imul eax, eax, 0x170; add eax, imm32
    if (site[0] != 0xE9 || uintptr_t(site + 5) + rel != vcmp_stub ||
        std::memcmp(imul, "\x69\xC0\x70\x01\x00\x00\x05", 7) != 0)
        return false;
    uint32_t players;
    std::memcpy(&players, imul + 7, 4);
    auto stub = alloc_code(64);
    if (!stub) return false;
    uint8_t* p = stub;
    auto put = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) *p++ = x; };
    auto put32 = [&](uint32_t v) { std::memcpy(p, &v, 4); p += 4; };
    static uint8_t not_a_player[0x170] = {};
    not_a_player[0x147] = 1;
    put({0x31, 0xC0});                           // xor eax, eax
    put({0x85, 0xC9});                           // test ecx, ecx
    put({0x74, 0x17});                           // jz done (null ped: null, as VC:MP)
    put({0x0F, 0xB7, 0x81}); put32(0x36A);       // movzx eax, word [ecx+0x36A]
    put({0x83, 0xF8, 0x64});                     // cmp eax, 100
    put({0x77, 0x0C});                           // ja other
    put({0x69, 0xC0}); put32(0x170);             // imul eax, eax, 0x170
    put({0x05}); put32(players);                 // add eax, Players
    put({0xC3});                                 // done: ret
    put({0xB8}); put32(uint32_t(reinterpret_cast<uintptr_t>(not_a_player)));   // other: mov eax, not_a_player
    put({0xC3});                                 // ret
    rel = int32_t(stub - (site + 5));
    write_code(uintptr_t(site + 1), reinterpret_cast<const uint8_t*>(&rel), 4);
    return true;
}

// CPed::InflictDamage (0x525B20, thiscall, ret 0x14, returns bool) is jumped by
// VC:MP to +0x117150. That stub turns a vehicle attacker into its driver, and
// then: victim == the local player -> VC:MP's own checks, then the original;
// any other victim -> `xor eax,eax; ret 0x14`, no damage at all (other players'
// health comes from the server). So script peds were immortal: the hit and the
// blood ran, the health float was never written (the write watch never hit).
// The exe's jump is pointed at this stub instead: a script ped (id > 100 at
// +0x36A, see mark_script_ped) runs the original function, replaying the
// instruction the jump replaced (`fld dword [0x694170]`, 6 bytes; the address is
// the one VC:MP's stub replays, `mov eax, imm32; fld dword [eax]` at +0x117218)
// and continuing at 0x525B26, exactly where VC:MP's stub goes back to; anyone
// else still goes through VC:MP.
bool install_damage_hook() {
    auto site = reinterpret_cast<uint8_t*>(0x525B20);
    int32_t rel;
    std::memcpy(&rel, site + 1, 4);
    const uintptr_t vcmp_stub = base + 0x117150;
    auto replay = reinterpret_cast<const uint8_t*>(base + 0x117218);
    if (site[0] != 0xE9 || uintptr_t(site + 5) + rel != vcmp_stub || replay[0] != 0xB8 || replay[5] != 0xD9 || replay[6] != 0x00)
        return false;
    uint32_t replaced_fld;
    std::memcpy(&replaced_fld, replay + 1, 4);
    auto stub = alloc_code(64);
    if (!stub) return false;
    uint8_t* p = stub;
    auto put = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) *p++ = x; };
    auto put32 = [&](uint32_t v) { std::memcpy(p, &v, 4); p += 4; };
    auto rel_to = [&](uintptr_t target) { put32(uint32_t(target - (uintptr_t(p) + 4))); };
    put({0x66, 0x81, 0xB9, 0x6A, 0x03, 0x00, 0x00, 0x64, 0x00});   // cmp word [ecx+0x36A], 100
    put({0x0F, 0x86}); rel_to(vcmp_stub);                          // jbe: a player, VC:MP decides
    put({0xD9, 0x05}); put32(replaced_fld);                        // fld dword [0x694170] (replaced)
    put({0xE9}); rel_to(0x525B26);                                 // the original, past the jump
    rel = int32_t(stub - (site + 5));
    write_code(uintptr_t(site + 1), reinterpret_cast<const uint8_t*>(&rel), 4);
    return true;
}

// VC:MP's per-vehicle update (vcmp-game.dll +0x1102A0) sets any vehicle whose
// driver is alive to STATUS_PLAYER (the vehicle then reads the local pad), else
// STATUS_ABANDONED. A script ped (id > 100 at +0x36A, see mark_script_ped) must
// keep the status GTA gave it (STATUS_PHYSICS: AI driving). The driver check at
// +0x110306 (`cmp dword [eax+0x244], 0x3C; je +0x110332`, 9 bytes) jumps to a
// stub that sends script drivers to +0x11034B, VC:MP's code after both status
// writes.
bool install_vehicle_status_hook() {
    const uintptr_t site = base + 0x110306;
    if (std::memcmp(reinterpret_cast<void*>(site), "\x83\xB8\x44\x02\x00\x00\x3C\x74\x23", 9) != 0) return false;
    auto stub = alloc_code(64);
    if (!stub) return false;
    uint8_t* p = stub;
    auto put = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) *p++ = x; };
    auto rel_to = [&](uintptr_t target) { int32_t r = int32_t(target - (uintptr_t(p) + 4)); std::memcpy(p, &r, 4); p += 4; };
    put({0x66, 0x81, 0xB8, 0x6A, 0x03, 0x00, 0x00, 0x64, 0x00});   // cmp word [eax+0x36A], 100
    put({0x0F, 0x87}); rel_to(base + 0x11034B);                    // ja: script driver, leave the status
    put({0x83, 0xB8, 0x44, 0x02, 0x00, 0x00, 0x3C});               // cmp dword [eax+0x244], 0x3C (replaced)
    put({0x0F, 0x84}); rel_to(base + 0x110332);                    // je (replaced)
    put({0xE9}); rel_to(site + 9);                                 // back
    uint8_t jump[9] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90};
    const int32_t rel = int32_t(uintptr_t(stub) - (site + 5));
    std::memcpy(jump + 1, &rel, 4);
    write_code(site, jump, 9);
    return true;
}

extern "C" void __cdecl coop_frame();   // our per-frame work (story markers), defined below
void blips_frame();                       // the server's blips (BLIPS), defined below
void set_blips(const uint8_t* p, uint32_t size);

bool install_area_hook() {
    auto site = reinterpret_cast<uint8_t*>(base + VCMP_AREA_CMP);
    uint32_t imm;
    std::memcpy(&imm, site + 2, 4);
    if (site[0] != 0x39 || site[1] != 0x35 || imm != base + VCMP_AREA) {
        log("install_area_hook: bytes at VC:MP's area compare do not match; coop_frame not wired in");
        return false;
    }
    auto stub = alloc_code(64);
    if (!stub) {
        log("install_area_hook: no code memory; coop_frame not wired in");
        return false;
    }
    uint32_t override_at = uint32_t(reinterpret_cast<uintptr_t>(&area_override));
    uint8_t* p = stub;
    auto put = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) *p++ = x; };
    auto put32 = [&](uint32_t v) { std::memcpy(p, &v, 4); p += 4; };
    put({0xFF, 0x05}); put32(uint32_t(reinterpret_cast<uintptr_t>(&frames)));   // inc dword [frames] (watchdog heartbeat)
    // push eax; mov eax, fs:[0x24] (the thread id in the TEB); mov [frame_thread_id], eax; pop eax
    put({0x50, 0x64, 0xA1, 0x24, 0x00, 0x00, 0x00, 0xA3});
    put32(uint32_t(reinterpret_cast<uintptr_t>(&frame_thread_id)));
    put({0x58});
    // Our own per-frame work, with every register and flag saved around it (the
    // compare below is the one VC:MP's `je` reads). 54 bytes of the 64 in all.
    put({0x60, 0x9C});                                    // pushad; pushfd
    put({0xE8});                                          // call coop_frame (rel32 from the byte after it)
    put32(uint32_t(reinterpret_cast<uintptr_t>(&coop_frame) - (uintptr_t(p) + 4)));
    put({0x9D, 0x61});                                    // popfd; popad
    put({0x83, 0x3D}); put32(override_at); put({0xFF});   // cmp dword [area_override], -1
    put({0x74, 0x06});                                    // je +6
    put({0x8B, 0x35}); put32(override_at);                // mov esi, [area_override]
    put({0x39, 0x35}); put32(imm);                        // cmp [area], esi (the replaced instruction)
    put({0xE9}); put32(uint32_t(site + 6 - (p + 4)));     // jmp back to the je
    uint8_t jump[6] = {0xE9, 0, 0, 0, 0, 0x90};
    const int32_t rel = int32_t(stub - (site + 5));
    std::memcpy(jump + 1, &rel, 4);
    write_code(uintptr_t(site), jump, 6);
    log("install_area_hook: coop_frame wired in");
    return true;
}

// Diagnostics logged with the cutscene time. Every read is guarded: a wrong
// address must never take down the command it is logged from.
struct CutsceneState {
    int area = 0, extra_on = 0, extra = 0, streaming_disabled = 0, memory_used = 0, memory_available = 0;
    float camera[3] = {};
    unsigned failed = 0;   // bit per part that faulted
};

int32_t read_global(uintptr_t imm_at) {   // the int a `... [imm32]` instruction uses
    uintptr_t a;
    std::memcpy(&a, reinterpret_cast<void*>(imm_at), 4);
    return *reinterpret_cast<const int32_t*>(a);
}

void read_cutscene_state(CutsceneState& s) {   // no C++ objects here: __try needs a plain frame
    // VC:MP's area (see area_override).
    __try { s.area = *reinterpret_cast<const int32_t*>(base + VCMP_AREA); } __except (EXCEPTION_EXECUTE_HANDLER) { s.failed |= 1; }
    // CTimeCycle::StartExtraColour 0x4CEA00: `mov [m_bExtraColourOn], 1`, `mov [m_ExtraColour], eax`.
    __try {
        s.extra_on = read_global(0x4CEA0B);
        s.extra = read_global(0x4CEA14);
    } __except (EXCEPTION_EXECUTE_HANDLER) { s.failed |= 2; }
    // CStreaming::Update 0x40EE80: buildings are requested around TheCamera's
    // position (`mov ebx, &TheCamera.pos` at 0x40EEC6, moved by VC:MP) unless
    // ms_disableStreaming (`cmp byte [..], 0` at 0x40EEBD) or camera z >= 55.
    __try {
        uintptr_t cam;
        std::memcpy(&cam, reinterpret_cast<void*>(0x40EEC7), 4);
        std::memcpy(s.camera, reinterpret_cast<void*>(cam), 12);
    } __except (EXCEPTION_EXECUTE_HANDLER) { s.failed |= 4; }
    __try {
        uintptr_t disable;
        std::memcpy(&disable, reinterpret_cast<void*>(0x40EEBF), 4);
        s.streaming_disabled = *reinterpret_cast<const uint8_t*>(disable);
    } __except (EXCEPTION_EXECUTE_HANDLER) { s.failed |= 8; }
    // CStreaming::MakeSpaceFor (0x40B7B0): `mov eax, [ms_memoryAvailable]` at 0x40B7E0,
    // `cmp [ms_memoryUsed], eax` at 0x40B7E7.
    __try {
        s.memory_available = read_global(0x40B7E1);
        s.memory_used = read_global(0x40B7E9);
    } __except (EXCEPTION_EXECUTE_HANDLER) { s.failed |= 32; }
}

// The two pools RemoveBuildingsNotInArea (0x40DAA0) walks -- buildings and
// dummies, an interior is made of both -- and the fields it uses, all read from
// its own instructions: the pool holders (`mov ebx, [holder]` at 0x40DAA1 and
// 0x40DB5B), the entry size (`sub dword [esp+0x10], size` at 0x40DB4D), the
// area (`mov cl, [esi+disp8]` at 0x40DAF6) and the model (`movsx eax, word
// [esi+disp8]` at 0x40DB2B). A pool: entries at [pool], the free flags at
// [pool+4], the count at [pool+8]. +0x34 is CEntity's position, as everywhere here.
struct AreaLayout { uintptr_t holders[2]; uint32_t size; uint8_t area, model; };

bool area_layout(AreaLayout& l) {
    auto b = reinterpret_cast<const uint8_t*>(0x40DAA1), d = reinterpret_cast<const uint8_t*>(0x40DB5B),
         sz = reinterpret_cast<const uint8_t*>(0x40DB4D), ar = reinterpret_cast<const uint8_t*>(0x40DAF6),
         md = reinterpret_cast<const uint8_t*>(0x40DB2B);
    if (b[0] != 0x8B || b[1] != 0x1D || d[0] != 0x8B || d[1] != 0x1D || std::memcmp(sz, "\x83\x6C\x24\x10", 4) != 0 ||
        ar[0] != 0x8A || ar[1] != 0x4E || std::memcmp(md, "\x0F\xBF\x46", 3) != 0)
        return false;
    std::memcpy(&l.holders[0], b + 2, 4), std::memcpy(&l.holders[1], d + 2, 4);
    l.size = sz[4], l.area = ar[2], l.model = md[3];
    return true;
}

// An interior appears only while CGame::currArea is its own area
// (IsAreaVisible: `area == currArea || area == 13`, the 13 being
// AREA_EVERYWHERE, straight from RemoveBuildingsNotInArea at 0x40DAF6), and
// each entry's area comes from its IPL line. In a VC:MP game part of an
// interior is in area 0 instead: near Ken's office 3 entries read area 6 and
// 11 read 0, although data/maps/lawyers/lawyers.ipl gives all 14 area 6, while
// INTRO's hotel room keeps its area 1 throughout. That split is what made every
// rule based on the live area values show one room and hide the other.
// So the areas are put back from the game's own IPLs (ipl_areas.inc, generated
// by plugin/tools/gen_areas.py) once, at HELLO, and only where an entry reads
// area 0 while its model names another. After that SET_AREA_VISIBLE behaves as
// in single player: hold VC:MP's value at the script's area (the client owns
// CGame::currArea through the area detour) and the room shows, the city does
// not.
//
// Area is a property of the INSTANCE, not the model: a model placed outdoors
// hundreds of times (area 0) can also sit once inside a room (area > 0). A
// model-keyed table cannot represent that, so ipl_areas.inc is one row per
// IPL instance (model, position, area) and a pool entry is only stamped when
// BOTH its model and its position match a row -- an outdoor copy of the same
// model then matches nothing and is left alone.
struct IplInstance { int16_t model; float x, y, z; uint8_t area; };
constexpr IplInstance IPL_AREAS[] = {
#include "ipl_areas.inc"
};

// Index built once outside any __try function (a __try frame may hold no C++
// object with a destructor, and std::multimap has one): model id -> the
// IPL_AREAS rows for that model, so fix_pool_areas only compares positions
// for entries whose model is actually in the table instead of doing a full
// pool x table scan.
using AreaIndex = std::multimap<int16_t, const IplInstance*>;

AreaIndex build_area_index() {
    AreaIndex index;
    for (const IplInstance& row : IPL_AREAS) index.emplace(row.model, &row);
    return index;
}

// 0.5 units on each axis, as a squared distance: matches the instance an
// entry's position was placed at without demanding an exact float match.
constexpr float AREA_MATCH_DIST_SQ = 0.5f * 0.5f;

constexpr int IPL_AREA_COUNT = int(sizeof IPL_AREAS / sizeof IPL_AREAS[0]);

// no C++ objects here: __try needs a plain frame. `index` is built outside it;
// `row_matched` is a plain bool array (size IPL_AREA_COUNT) also owned outside,
// set true for every table row that matched some pool entry.
int fix_pool_areas(const AreaLayout& l, int pool_no, const AreaIndex& index, bool* row_matched) {
    __try {
        const uint8_t* pool = *reinterpret_cast<const uint8_t* const*>(l.holders[pool_no]);
        if (!pool) return -1;
        uint8_t* entries = *reinterpret_cast<uint8_t* const*>(pool);
        const uint8_t* flags = *reinterpret_cast<const uint8_t* const*>(pool + 4);
        const int32_t count = *reinterpret_cast<const int32_t*>(pool + 8);
        if (!entries || !flags || count <= 0 || count > 100000) return -1;
        int fixed = 0;
        for (int32_t i = 0; i < count; ++i) {
            if (flags[i] & 0x80) continue;   // free slot
            uint8_t* e = entries + size_t(i) * l.size;
            if (e[l.area] != 0) continue;    // already in an area: leave it alone
            const int16_t model = *reinterpret_cast<const int16_t*>(e + l.model);
            const auto range = index.equal_range(model);
            if (range.first == range.second) continue;
            float x, y, z;
            std::memcpy(&x, e + 0x34, 4), std::memcpy(&y, e + 0x38, 4), std::memcpy(&z, e + 0x3C, 4);
            for (auto it = range.first; it != range.second; ++it) {
                const IplInstance* row = it->second;
                const float dx = x - row->x, dy = y - row->y, dz = z - row->z;
                if (dx * dx + dy * dy + dz * dz > AREA_MATCH_DIST_SQ) continue;
                e[l.area] = row->area;
                row_matched[row - IPL_AREAS] = true;
                ++fixed;
                break;
            }
        }
        return fixed;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

void fix_map_areas() {
    AreaLayout l;
    if (!area_layout(l)) {
        log("map areas: unexpected bytes in RemoveBuildingsNotInArea; areas left as they are");
        return;
    }
    const AreaIndex index = build_area_index();
    bool row_matched[IPL_AREA_COUNT] = {};
    const int buildings = fix_pool_areas(l, 0, index, row_matched), dummies = fix_pool_areas(l, 1, index, row_matched);
    int unmatched = 0;
    for (bool m : row_matched) unmatched += !m;
    char text[160];
    std::snprintf(text, sizeof text,
                  "map areas from the IPLs: %d buildings and %d dummies put back in their area, %d table instances matched nothing",
                  buildings, dummies, unmatched);
    log(text);
}


std::string streaming_info(int model) {
    uintptr_t state;
    std::memcpy(&state, reinterpret_cast<void*>(REQUEST_MODEL_LOAD_STATE_IMM), 4);
    auto e = reinterpret_cast<const uint8_t*>(state + 20 * model);
    uint32_t pos, size;
    std::memcpy(&pos, e + 4, 4);
    std::memcpy(&size, e + 8, 4);
    char text[96];
    std::snprintf(text, sizeof text, "model %d: load state %u, flags 0x%02X, cd pos %u size %u", model, e[0], e[1], pos, size);
    return text;
}

std::map<uint32_t, int32_t> shadow;   // server variable key -> this client's value

// ---- peds and vehicles ------------------------------------------------------
// CPools::ms_pVehiclePool (0xA0FDE4 in the exe), read from STORE_CAR_CHAR_IS_IN's
// `mov ecx, [pool]` (0x444D49) in case VC:MP moves it. CPool: entries +0,
// flags +4 (bit 0x80 = free), size +8; handle = index << 8 | flags. Entries are
// 0x5DC bytes (CPool::GetIndex 0x42C4B0 divides by it). CEntity: position
// (matrix pos) +0x34, m_modelIndex (int16) +0x5C.
constexpr uintptr_t STORE_CAR_VEHICLE_POOL = 0x444D49;
constexpr uint32_t VEHICLE_ENTRY_SIZE = 0x5DC;

// VC:MP keeps its own server vehicle id in every CVehicle it creates, mirroring
// the CPed net-player id at +0x36A above. The game's CVehicle leaves this region
// as an unused four-float gap at +0x1D0, and
// VC:MP's write to it is vcmp-game.dll+0x10CB08 `mov word ptr [esi+0x1d2], ax`,
// right next to the colour bytes at +0x1A0/+0x1A1 this file already trusts.
// 0 means "not a VC:MP vehicle". The EXEC payload's server handle is
// VEHICLE_HANDLE_BASE + this id (plugin/src/world.cpp).
constexpr uint32_t VEHICLE_SERVER_ID_OFFSET = 0x1D2;
constexpr int32_t VEHICLE_HANDLE_BASE = 0x10000;

// The vehicle whose stamped server id matches `server_handle` exactly, or
// failing that, the nearest vehicle of `model` within 20 units of x, y, z, or
// -1. The id match is tried first and doesn't care where the car actually is
// - that's the fix for a car that fell out of the world (CWorld::RemoveFallenCars)
// and no longer sits near the position the server still reports.
int32_t find_vehicle_guarded(int32_t model, float x, float y, float z, float& best, int32_t server_handle = -1) {   // plain frame for __try
    int32_t handle = -1;
    best = 20.0f * 20.0f;
    const int32_t id = server_handle - VEHICLE_HANDLE_BASE;
    const bool id_valid = uint16_t(id - 1) < 1000;   // VC:MP's own (id-1) < 1000 check
    __try {
        auto site = reinterpret_cast<const uint8_t*>(STORE_CAR_VEHICLE_POOL);
        if (site[0] != 0x8B || site[1] != 0x0D) return -2;
        uintptr_t holder;
        std::memcpy(&holder, site + 2, 4);
        auto pool = *reinterpret_cast<const uintptr_t**>(holder);
        auto entries = reinterpret_cast<const uint8_t*>(pool[0]);
        auto flags = reinterpret_cast<const uint8_t*>(pool[1]);
        const int32_t size = int32_t(pool[2]);
        if (id_valid) {
            for (int32_t i = 0; i < size; ++i) {
                if (flags[i] & 0x80) continue;
                const uint8_t* v = entries + i * VEHICLE_ENTRY_SIZE;
                const uint16_t sid = *reinterpret_cast<const uint16_t*>(v + VEHICLE_SERVER_ID_OFFSET);
                if (sid == 0 || sid != uint16_t(id)) continue;
                const float* p = reinterpret_cast<const float*>(v + 0x34);
                best = (p[0] - x) * (p[0] - x) + (p[1] - y) * (p[1] - y) + (p[2] - z) * (p[2] - z);
                return i << 8 | flags[i];
            }
        }
        for (int32_t i = 0; i < size; ++i) {
            if (flags[i] & 0x80) continue;
            const uint8_t* v = entries + i * VEHICLE_ENTRY_SIZE;
            if (*reinterpret_cast<const int16_t*>(v + 0x5C) != model) continue;
            // A server car that is not ours is another one: the id match above found none.
            if (id_valid && *reinterpret_cast<const uint16_t*>(v + VEHICLE_SERVER_ID_OFFSET) != 0) continue;
            const float* p = reinterpret_cast<const float*>(v + 0x34);
            const float d = (p[0] - x) * (p[0] - x) + (p[1] - y) * (p[1] - y) + (p[2] - z) * (p[2] - z);
            if (d < best) best = d, handle = i << 8 | flags[i];
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -3;
    }
    return handle;
}

// Diagnostics for a resolve failure: how many vehicles of `model` are in the
// pool right now, the nearest one of them (handle/position/distance), and the
// pool's live total. Lets a log line say what was actually there instead of
// just "not found".
struct VehiclePoolStats {
    int32_t total_live = 0;
    int32_t same_model = 0;
    int32_t nearest_handle = -1;
    float nearest_pos[3] = {0, 0, 0};
    float nearest_dist_sq = 0;
};

VehiclePoolStats vehicle_pool_stats_guarded(int32_t model, float x, float y, float z) {   // plain frame for __try
    VehiclePoolStats s;
    __try {
        auto site = reinterpret_cast<const uint8_t*>(STORE_CAR_VEHICLE_POOL);
        if (site[0] != 0x8B || site[1] != 0x0D) return s;
        uintptr_t holder;
        std::memcpy(&holder, site + 2, 4);
        auto pool = *reinterpret_cast<const uintptr_t**>(holder);
        auto entries = reinterpret_cast<const uint8_t*>(pool[0]);
        auto flags = reinterpret_cast<const uint8_t*>(pool[1]);
        const int32_t size = int32_t(pool[2]);
        for (int32_t i = 0; i < size; ++i) {
            if (flags[i] & 0x80) continue;
            ++s.total_live;
            const uint8_t* v = entries + i * VEHICLE_ENTRY_SIZE;
            if (*reinterpret_cast<const int16_t*>(v + 0x5C) != model) continue;
            ++s.same_model;
            const float* p = reinterpret_cast<const float*>(v + 0x34);
            const float d = (p[0] - x) * (p[0] - x) + (p[1] - y) * (p[1] - y) + (p[2] - z) * (p[2] - z);
            if (s.nearest_handle < 0 || d < s.nearest_dist_sq) {
                s.nearest_dist_sq = d;
                s.nearest_handle = i << 8 | flags[i];
                s.nearest_pos[0] = p[0], s.nearest_pos[1] = p[1], s.nearest_pos[2] = p[2];
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return s;
}

// VC:MP keeps a net player id in every ped at +0x36A (a gap GTA never uses):
// 0 = the local player, 1..100 = remote players. A ped GTA creates has 0, so
// VC:MP took script peds for the local player: a bike a ped drove took the
// player's keys, a ped's enter-car order seated the player, and vehicle seat
// checks failed. VC:MP bounds-checks the id (dec, cmp 0x63) wherever it reads it,
// so 0xFFFF reads as "no player".
// CPools::ms_pPedPool from STORE_CAR_CHAR_IS_IN's `mov ecx, [pool]` (0x444D2A);
// entry size from CPedPool::GetAt's `imul eax, eax, size` (0x451CD0).
constexpr uintptr_t STORE_CAR_PED_POOL = 0x444D2A, PED_GETAT_IMUL = 0x451CD0;

// The ped pool through those two instructions: entries, free flags (0x80 =
// free), count, entry size. False if either instruction differs. It reads the
// pool, so it runs inside the caller's __try.
struct PedPool { uintptr_t entries; const uint8_t* flags; int32_t count; uint32_t size; };

bool ped_pool(PedPool& p) {   // plain frame; a fault goes to the caller's __try
    auto site = reinterpret_cast<const uint8_t*>(STORE_CAR_PED_POOL);
    auto imul = reinterpret_cast<const uint8_t*>(PED_GETAT_IMUL);
    if (site[0] != 0x8B || site[1] != 0x0D || imul[0] != 0x69 || imul[1] != 0xC0) return false;
    uintptr_t holder;
    std::memcpy(&holder, site + 2, 4);
    std::memcpy(&p.size, imul + 2, 4);
    auto pool = *reinterpret_cast<const uintptr_t* const*>(holder);
    if (!pool) return false;
    p.entries = pool[0], p.flags = reinterpret_cast<const uint8_t*>(pool[1]), p.count = int32_t(pool[2]);
    return true;
}

// CPed pointer for `handle` (GTA's GetAt rule), 0 if the handle is stale or the
// read faulted.
uintptr_t ped_pointer_guarded(int32_t handle) {   // plain frame for __try
    __try {
        PedPool p;
        const int32_t index = handle >> 8;
        if (!ped_pool(p) || index < 0 || index >= p.count || p.flags[index] != uint8_t(handle)) return uintptr_t(0);
        return p.entries + index * p.size;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return uintptr_t(0);
    }
}

void mark_script_ped(int32_t handle) {   // plain frame for __try
    __try {
        if (const uintptr_t ped = ped_pointer_guarded(handle)) *reinterpret_cast<uint16_t*>(ped + 0x36A) = 0xFFFF;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// CPed's health (a float). Found by disassembling the game's own GET_CHAR_HEALTH
// handler (opcode 0x0226): ProcessCommands500To599 (COMMAND_HANDLERS[5],
// 0x457580) is a `sub eax,500; jmp [eax*4+0x689B1C]` dispatch (cmp .. 0x62 =
// 98, matching 500..598); index 0x226-0x1F4 = 50 lands on 0x45826F, which does
// `mov ecx,[0x97F2AC]` (ms_pPedPool) `call 0x451CB0` (CPedPool::GetAt, the same
// routine PED_GETAT_IMUL/ped_pointer_guarded above use) then
// `fld dword ptr [eax+0x354]`. Cross-checked against SET_CHAR_HEALTH (0x0223,
// index 47, handler 0x458144): identical ms_pPedPool/GetAt call, then
// `fstp dword ptr [ebx+0x354]` writing the same offset back. Both read
// directly off gta-vc.exe 1.0 (capstone disassembly), not assumed.
// But VC:MP moves the field: it writes the u16 0x524 into the displacement of
// the 97 instructions listed at vcmp+0x3BBE20 (0x45828F, this fld's own, is one
// of them), so health is at +0x524 at run time
// and +0x354 holds something else (the 2026-09-20 watch there never hit for
// that reason). The offset is read live from the fld at 0x45828D (D9 80 disp32).
uint32_t ped_health_offset() {
    auto fld = reinterpret_cast<const uint8_t*>(0x45828D);
    uint32_t disp;
    std::memcpy(&disp, fld + 2, 4);
    return fld[0] == 0xD9 && fld[1] == 0x80 && disp < 0x800 ? disp : 0;   // 0 = unknown
}

// ---- radar 3D markers null-entity guard --------------------------------------
// CRadar::Draw3dMarkers (0x4C40B0) reads entity->GetPosition()
// - CEntity's matrix translation at +0x34 - for every in-use CAR/CHAR/OBJECT
// blip, with NO null check (unlike CRadar::DrawBlips, which does check
// `if (blipEntity)`). Single player never hits this: the script always
// removes a blip before its entity goes away. Our coop setup does: mission
// cleanup frees a ped, EXEC 0x009A creates its replacement, EXEC 0x0187
// (ADD_BLIP_FOR_CHAR) blips it, and if that ped's handle goes stale before
// the blip is cleared, the very next frame's render dereferences NULL+0x34
// and crashes - exactly the logged fault (eip 0x4C40D2, exception 0xC0000005
// reading 0x34).
//
// CRadar::ms_RadarTrace base 0x7D7D38: Draw3dMarkers folds the array base
// into every field's displacement (ebp holds i*sizeof(sRadarTrace)), e.g.
// "cmp byte ptr [ebp+0x7D7D5F],0" guards the loop on m_bInUse. Cross-checked
// against a second, independent walk a few hundred bytes away in CRadar's
// blip save/load copy (0x4C15E1 "mov [ecx+0x7D7D38],edx" / 0x4C16E2 loading
// it back), which uses the identical base and identical 0x4B/0x38 bounds.
// 0x4B (75) matches the game's NUMRADARBLIPS; 0x38 (56) matches
// sizeof(sRadarTrace) computed from the game's field list.
//
// Field offsets below are confirmed directly against the disassembly (not
// just the known field order, which the retail build need not match):
//   m_eBlipType (+0x04, uint32): Draw3dMarkers' switch key (dec/cmp/jmp
//     table built at 0x4C3F3F; the table at 0x6900EC maps value-1 to
//     0->0x4C3FCC (vehicle pool code), 1->0x4C407A (ped pool code),
//     2->0x4C412C (object pool code), 3->0x4C41D5 (BLIP_COORD: no-op),
//     4->0x4C3F5C (BLIP_CONTACT_POINT) - exactly the game's BLIP_CAR..
//     BLIP_CONTACT_POINT = 1..5, confirming both the offset and the values.
//   m_nEntityHandle (+0x08, int32): read at 0x4C3FCC/0x4C407A/0x4C412C right
//     before each pool's GetAt call.
//   m_bInUse (+0x27, bool): Draw3dMarkers' loop-entry guard at 0x4C3F32.
// The second walk above writes/reads all three at the same absolute
// addresses (+0x7D7D3C, +0x7D7D40, +0x7D7D5F), confirming them a second way.
//
// CPools::ms_pObjectPool (0x94DBE0): read the same way Draw3dMarkers reads
// the already-trusted CPools::ms_pVehiclePool (0xA0FDE4, see
// STORE_CAR_VEHICLE_POOL above) and CPools::ms_pPedPool (0x97F2AC, see
// STORE_CAR_PED_POOL above) - "mov ecx,[pool]" (0x4C4132) then call GetAt
// (0x451C30). Object's GetAt is byte-for-byte the same routine as vehicle's
// (0x451C70) and ped's (0x451CB0/CD0): handle>>8 index, bounds check,
// flags-byte compare against the handle's low byte - only the entry size
// differs (0x1A0), confirming it is the same CPool template, just like the
// other two. So OBJECT is covered too, not just the CAR/CHAR that actually
// crashed in the log.
// VC:MP relocates the array (to vcmp+0x4D20B0) by rewriting every instruction
// immediate inside ms_RadarTrace[0], so the
// static 0x7D7D38 is a dead copy. The live base comes from the loop guard's own
// displacement, `cmp byte ptr [ebp+disp32], 0` (80 BD disp32 00) at 0x4C3F32,
// minus the field it addresses (m_bInUse).
constexpr uintptr_t RADAR_IN_USE_CMP = 0x4C3F32;
constexpr int32_t NUM_RADAR_BLIPS = 75;
constexpr int32_t RADAR_TRACE_SIZE = 0x38;
constexpr int32_t RADAR_TRACE_BLIP_TYPE = 0x04;
constexpr int32_t RADAR_TRACE_ENTITY_HANDLE = 0x08;
constexpr int32_t RADAR_TRACE_IN_USE = 0x27;
// m_BlipIndex (+0x24, uint16): a blip handle is index | m_BlipIndex << 16.
// CRadar::ClearBlip (0x4C3990) masks the index with 0xFFFF and compares the
// high word with `word [index*0x38 + 0x7D7D5C]`.
constexpr int32_t RADAR_TRACE_BLIP_INDEX = 0x24;
enum { BLIP_CAR = 1, BLIP_CHAR = 2, BLIP_OBJECT = 3 };
constexpr uintptr_t STORE_CAR_OBJECT_POOL = 0x4C4132;   // "mov ecx,[0x94DBE0]" - Draw3dMarkers' own BLIP_OBJECT case

// True if `handle` still resolves to a live entry in the pool whose
// "mov ecx, [pool]" site is at `site` - GTA's own CPool::GetAt rule, the
// same one find_vehicle_guarded above already applies to the vehicle pool:
// index = handle>>8, in bounds, not free (flags byte & 0x80), and
// flags[index] equal to the handle's low byte. Works for vehicle, ped and
// object pools alike (see comment above); no need to read the entry itself.
// 1 = alive, 0 = definitely dead, -1 = could not tell (the site's bytes are
// not what we expect, or the read faulted). The caller must sweep only on a
// definite 0: treating "could not tell" as dead would clear every blip on the
// radar the moment VC:MP moved one of these pools.
int pool_handle_alive_guarded(uintptr_t site, int32_t handle) {   // plain frame for __try
    __try {
        auto s = reinterpret_cast<const uint8_t*>(site);
        if (s[0] != 0x8B || s[1] != 0x0D) return -1;
        uintptr_t holder;
        std::memcpy(&holder, s + 2, 4);
        auto pool = *reinterpret_cast<const uintptr_t**>(holder);
        const int32_t index = handle >> 8;
        if (index < 0 || index >= int32_t(pool[2])) return 0;
        auto flags = reinterpret_cast<const uint8_t*>(pool[1]);
        if (flags[index] & 0x80) return 0;
        return flags[index] == uint8_t(handle) ? 1 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

// The sweep above cannot cover the crash of the 2026-09-23 run: the blip was
// added by EXEC in the same frame it crashed (no coop_frame in between), and
// Draw3dMarkers' BLIP_CHAR case has a second way to a null entity besides a
// dead handle: a ped flagged in a vehicle (+0x3AC) with m_pMyVehicle (+0x3A8)
// null (both displacements read from its `cmp byte [eax+disp], 0` at 0x4C4090
// and `mov eax, [eax+disp]` at 0x4C4099). Both paths are short `je`s to `xor
// eax,eax` at 0x4C40B0:
//   4C408E 74 20  je 4C40B0   (GetAt null: dead handle)
//   4C40A1 74 0D  je 4C40B0   (in a vehicle, no vehicle)
// Both are repointed at the 7 bytes of alignment padding at 0x4C40A9
// (`lea eax,[eax+0]`, unreachable), which get a jmp to a stub that records the
// blip (ebp = index * 0x38) and goes to 0x4C41D5, the loop's next-blip code,
// where the display check already jumps with the same stack.
volatile LONG radar_null_count = 0, radar_null_offset = 0;

bool patch_radar_char_null() {
    auto p = reinterpret_cast<uint8_t*>(0x4C408E);
    if (std::memcmp(p, "\x74\x20", 2) != 0 || std::memcmp(p + 0x13, "\x74\x0D", 2) != 0 ||
        std::memcmp(p + 0x1B, "\x8D\x84\x20\x00\x00\x00\x00", 7) != 0)
        return false;
    auto stub = alloc_code(32);
    if (!stub) return false;
    uint8_t* s = stub;
    auto put = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) *s++ = x; };
    auto put32 = [&](uint32_t v) { std::memcpy(s, &v, 4); s += 4; };
    put({0x89, 0x2D}); put32(uint32_t(uintptr_t(&radar_null_offset)));        // mov [radar_null_offset], ebp
    put({0xFF, 0x05}); put32(uint32_t(uintptr_t(&radar_null_count)));         // inc dword [radar_null_count]
    put({0xE9}); put32(uint32_t(0x4C41D5 - (uintptr_t(s) + 4)));              // jmp next blip
    uint8_t jump[5] = {0xE9};
    const int32_t rel = int32_t(stub - (p + 0x1B + 5));
    std::memcpy(jump + 1, &rel, 4);
    write_code(uintptr_t(p + 0x1B), jump, 5);                                 // the padding: jmp stub
    const uint8_t to_pad1 = 0x19, to_pad2 = 0x06;
    write_code(uintptr_t(p + 1), &to_pad1, 1);                                // je 4C40A9
    write_code(uintptr_t(p + 0x14), &to_pad2, 1);                             // je 4C40A9
    return true;
}

// VC:MP replaces the entity lookup of CAR and CHAR blips in both radar
// functions with its own, which resolve only VC:MP's handles: players as
// 10000 + id, vehicles as 20000 + id (20001..21000). Everything else is null,
// so a script ped's or car's blip drew no arrow and no radar icon (the chef in
// LAWYER2), and Draw3dMarkers then read the null entity (the crash):
//   Draw3dMarkers 4C3FD9 call CVehiclePool::GetAt -> call vcmp+0x11AF60
//                 4C4087 call CPedPool::GetAt     -> call vcmp+0x11AFA0
//   DrawBlips     4C519D (eax = handle)           -> jmp vcmp+0x1191C0 (vehicle to ebx, on at 4C51EC)
//                 4C51B1 (eax = handle)           -> jmp vcmp+0x119230
// Each site is pointed at a stub that uses the game's own pool for our
// entities and VC:MP's code for the rest: a char handle whose ped is a script
// ped (id > 100 at +0x36A), a car handle outside VC:MP's 20001..21000.
// ponytail: a pool handle can fall inside VC:MP's range (a car at pool index
// 78..82, or a VC:MP player blip whose number is also a live script ped's
// handle); that blip then resolves the wrong way. Tag handles if it shows up.
struct BlipLookupSite { uintptr_t at; uint8_t op; uint32_t vcmp_rva; };
constexpr BlipLookupSite BLIP_LOOKUP_SITES[4] = {{0x4C3FD9, 0xE8, 0x11AF60}, {0x4C4087, 0xE8, 0x11AFA0}, {0x4C519D, 0xE9, 0x1191C0}, {0x4C51B1, 0xE9, 0x119230}};
uintptr_t blip_stub_entry[4] = {};   // where each site points once hooked (/clienttest checks it)

bool install_blip_lookup_hooks() {
    const auto& sites = BLIP_LOOKUP_SITES;
    for (const BlipLookupSite& s : sites) {
        auto p = reinterpret_cast<const uint8_t*>(s.at);
        int32_t rel;
        std::memcpy(&rel, p + 1, 4);
        if (p[0] != s.op || s.at + 5 + rel != base + s.vcmp_rva) return false;
    }
    auto vpool = reinterpret_cast<const uint8_t*>(STORE_CAR_VEHICLE_POOL);
    auto ppool = reinterpret_cast<const uint8_t*>(STORE_CAR_PED_POOL);
    if (vpool[0] != 0x8B || vpool[1] != 0x0D || ppool[0] != 0x8B || ppool[1] != 0x0D) return false;
    uint32_t vehicle_pool, ped_pool;   // the holders' addresses, as the game's own instructions have them
    std::memcpy(&vehicle_pool, vpool + 2, 4);
    std::memcpy(&ped_pool, ppool + 2, 4);
    auto stub = alloc_code(256);
    if (!stub) return false;
    uint8_t* p = stub;
    auto put = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) *p++ = x; };
    auto put32 = [&](uint32_t v) { std::memcpy(p, &v, 4); p += 4; };
    auto rel_to = [&](uintptr_t target) { put32(uint32_t(target - (uintptr_t(p) + 4))); };
    auto short_to = [&](uint8_t* from_next) { from_next[-1] = uint8_t(p - from_next); };   // patch a jcc rel8 to here
    uint8_t* entry[4];

    // Draw3dMarkers CAR: [esp+4] = handle, ecx = the vehicle pool (still loaded).
    entry[0] = p;
    put({0x8B, 0x44, 0x24, 0x04});                 // mov eax, [esp+4]
    put({0x2D}); put32(20001);                     // sub eax, 20001
    put({0x3D}); put32(999);                       // cmp eax, 999
    put({0x0F, 0x86}); rel_to(base + 0x11AF60);    // jbe VC:MP's lookup
    put({0xE9}); rel_to(0x451C70);                 // CVehiclePool::GetAt (tail call)

    // Draw3dMarkers CHAR: [esp+4] = handle, ecx = the ped pool.
    entry[1] = p;
    put({0xFF, 0x74, 0x24, 0x04});                 // push dword [esp+4]
    put({0xE8}); rel_to(0x451CB0);                 // CPedPool::GetAt
    put({0x85, 0xC0});                             // test eax, eax
    put({0x74, 0x00}); uint8_t* j1 = p;            // jz vcmp
    put({0x66, 0x81, 0xB8, 0x6A, 0x03, 0x00, 0x00, 0x64, 0x00});   // cmp word [eax+0x36A], 100
    put({0x76, 0x00}); uint8_t* j2 = p;            // jbe vcmp
    put({0xC2, 0x04, 0x00});                       // ret 4: a script ped
    short_to(j1); short_to(j2);
    put({0xE9}); rel_to(base + 0x11AFA0);          // vcmp: VC:MP's lookup (tail call)

    // DrawBlips CAR: eax = handle; the vehicle goes to ebx, then 4C51EC.
    entry[2] = p;
    put({0x8D, 0x88}); put32(uint32_t(-20001));    // lea ecx, [eax-20001]
    put({0x81, 0xF9}); put32(999);                 // cmp ecx, 999
    put({0x0F, 0x86}); rel_to(base + 0x1191C0);    // jbe VC:MP's code
    put({0x8B, 0x0D}); put32(vehicle_pool);        // mov ecx, [vehicle pool] (the replaced instruction)
    put({0x50});                                   // push eax
    put({0xE8}); rel_to(0x451C70);                 // CVehiclePool::GetAt
    put({0xE9}); rel_to(0x4C51EA);                 // mov ebx, eax, on

    // DrawBlips CHAR: eax = handle; on to 4C51BD (test eax,eax ...) with the ped.
    entry[3] = p;
    put({0x50});                                   // push eax (kept for VC:MP)
    put({0x8B, 0x0D}); put32(ped_pool);            // mov ecx, [ped pool]
    put({0x50});                                   // push eax
    put({0xE8}); rel_to(0x451CB0);                 // CPedPool::GetAt
    put({0x85, 0xC0});                             // test eax, eax
    put({0x74, 0x00}); uint8_t* j3 = p;            // jz vcmp
    put({0x66, 0x81, 0xB8, 0x6A, 0x03, 0x00, 0x00, 0x64, 0x00});   // cmp word [eax+0x36A], 100
    put({0x76, 0x00}); uint8_t* j4 = p;            // jbe vcmp
    put({0x83, 0xC4, 0x04});                       // add esp, 4
    put({0xE9}); rel_to(0x4C51BD);                 // the game's own code, with the ped
    short_to(j3); short_to(j4);
    put({0x58});                                   // vcmp: pop eax (the handle)
    put({0xE9}); rel_to(base + 0x119230);          // VC:MP's code

    for (int i = 0; i < 4; ++i) {
        const int32_t rel = int32_t(uintptr_t(entry[i]) - (sites[i].at + 5));
        write_code(sites[i].at + 1, reinterpret_cast<const uint8_t*>(&rel), 4);
        blip_stub_entry[i] = uintptr_t(entry[i]);
    }
    return true;
}


// LAWYER2 crash after SET_CHAR_THREAT_SEARCH (RESEARCH §9.9, 2026-09-24):
// CPed::ScanForThreats (loop 0x50C137..0x50C42F, called from 0x50BDA0) reads
// m_nearPeds[i] for i < m_numNearPeds (+0x594) and dereferences it with no
// null check (0x50C176 `mov edi,[esi+0x3D4]`, esi = 0). VC:MP moves
// m_nearPeds from +0x56C to +0x260 (all 80 CPed sites patched, count not
// moved), and a slot below the count held NULL. Cause unknown; VC:MP never
// runs AI peds, so nobody met this before. The loop top `cmp byte
// [ebx+0x160], 1` (7 bytes) jumps to a stub that skips a NULL entry to
// 0x50C420 (next i) and records it; the array displacement is the live one
// from 0x50C144's own `mov eax,[ebx+eax*4+disp32]`. (The cause, VC:MP's half
// moved path block, is fixed below: fix_path_block_disps. The per-frame report
// is gone; the stub still counts.)
volatile LONG threat_null_count = 0, threat_null_ped = 0, threat_null_index = 0;

bool patch_threat_scan_null() {
    auto site = reinterpret_cast<uint8_t*>(0x50C137);
    auto load = reinterpret_cast<const uint8_t*>(0x50C144);   // 8B 84 83 disp32
    if (std::memcmp(site, "\x80\xBB\x60\x01\x00\x00\x01", 7) != 0 || std::memcmp(load, "\x8B\x84\x83", 3) != 0) return false;
    uint32_t near_peds;
    std::memcpy(&near_peds, load + 3, 4);
    auto stub = alloc_code(64);
    if (!stub) return false;
    uint8_t* p = stub;
    auto put = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) *p++ = x; };
    auto put32 = [&](uint32_t v) { std::memcpy(p, &v, 4); p += 4; };
    auto rel_to = [&](uintptr_t target) { put32(uint32_t(target - (uintptr_t(p) + 4))); };
    put({0x8B, 0x44, 0x24, 0x04});                                  // mov eax, [esp+4] (i)
    put({0x8B, 0x84, 0x83}); put32(near_peds);                      // mov eax, [ebx+eax*4+m_nearPeds]
    put({0x85, 0xC0});                                              // test eax, eax
    put({0x75, 0x00}); uint8_t* j = p;                              // jnz ok
    put({0x89, 0x1D}); put32(uint32_t(uintptr_t(&threat_null_ped)));   // mov [threat_null_ped], ebx
    put({0x8B, 0x44, 0x24, 0x04});                                  // mov eax, [esp+4]
    put({0xA3}); put32(uint32_t(uintptr_t(&threat_null_index)));    // mov [threat_null_index], eax
    put({0xFF, 0x05}); put32(uint32_t(uintptr_t(&threat_null_count)));  // inc dword [threat_null_count]
    put({0xE9}); rel_to(0x50C420);                                  // next i
    j[-1] = uint8_t(p - j);
    put({0x80, 0xBB, 0x60, 0x01, 0x00, 0x00, 0x01});                // ok: cmp byte [ebx+0x160], 1 (replaced)
    put({0xE9}); rel_to(0x50C13E);                                  // back, to its jne
    DWORD old;
    VirtualProtect(site, 7, PAGE_EXECUTE_READWRITE, &old);
    site[0] = 0xE9;
    int32_t rel = int32_t(stub - (site + 5));
    std::memcpy(site + 1, &rel, 4);
    site[5] = site[6] = 0x90;
    VirtualProtect(site, 7, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 7);
    return true;
}

// 2026-10-01 (police heli at 4 stars, BJSmith connected but not spawned): the
// leader's game crashed at vcmp+0xE5340 `mov dl,[eax+0x75]`, eax 0. There VC:MP
// looks up a ped's player record by its +0x36A id (1..100) and takes it only
// if the record's byte +0x30 is 0; else eax = 0 and the read faults. An id
// over 100 gives ecx = 0 and faults one line earlier. A SWAT ped from the heli
// carried a stale id (the allocation stamp was only on with /ambient on) that
// named the unspawned player. The 17 bytes from vcmp+0xE5338 go to a stub
// that answers dl = 0 (the branch VC:MP's own `xor dl,dl` gives) for a missing
// record; eax is rewritten at vcmp+0xE5353, so it is not kept.
bool patch_player_record_null() {
    auto site = reinterpret_cast<uint8_t*>(base + 0xE5338);
    static const uint8_t disk[] = {0x33, 0xC0, 0x38, 0x41, 0x30, 0x0F, 0x44, 0xC1, 0x8A, 0x50, 0x75,
                                   0xC0, 0xEA, 0x02, 0x80, 0xE2, 0x01, 0xEB, 0x02, 0x32, 0xD2};
    if (std::memcmp(site, disk, sizeof disk) != 0) return false;
    auto stub = alloc_code(32);
    if (!stub) return false;
    static const uint8_t code[] = {0x85, 0xC9, 0x74, 0x11,               // test ecx,ecx; jz none
                                   0x80, 0x79, 0x30, 0x00, 0x75, 0x0B,   // cmp byte [ecx+0x30],0; jne none
                                   0x8A, 0x51, 0x75,                     // mov dl,[ecx+0x75]
                                   0xC0, 0xEA, 0x02, 0x80, 0xE2, 0x01,   // shr dl,2; and dl,1
                                   0xEB, 0x02,                           // jmp back
                                   0x32, 0xD2};                          // none: xor dl,dl
    std::memcpy(stub, code, sizeof code);
    uint8_t* j = stub + sizeof code;   // back: jmp vcmp+0xE534D
    j[0] = 0xE9;
    int32_t rel = int32_t(uintptr_t(site + 0x15) - uintptr_t(j + 5));
    std::memcpy(j + 1, &rel, 4);
    uint8_t jump[17];
    std::memset(jump, 0x90, sizeof jump);
    jump[0] = 0xE9;
    rel = int32_t(uintptr_t(stub) - uintptr_t(site + 5));
    std::memcpy(jump + 1, &rel, 4);
    write_code(uintptr_t(site), jump, sizeof jump);
    return true;
}

// Burning cars that never blow up (2026-10-01: cop cars burned for ever).
// CAutomobile::ProcessControl calls BlowUpCar (vtable call at 0x598C6D) once a
// burning car's fire timer passes 5000 ms; VC:MP jumps over that call at
// 0x598C62 to report the explosion to its server instead (vcmp+0x118B10), so a
// car the server does not know (server id 0 at +0x1D2: cop cars, roadblocks)
// burns on. The jump goes to a stub: server id 0 runs the game's own call,
// any other id takes VC:MP's jump. The culprit field and the vtable slot are
// read from live instructions (0x59C376 `mov ecx,[ebx+disp]`, 0x598C6D
// `call [ebx+disp]`), as VC:MP may move them.
bool patch_local_car_blowup() {
    auto site = reinterpret_cast<uint8_t*>(0x598C62);
    auto call = reinterpret_cast<const uint8_t*>(0x598C6D);
    auto load = reinterpret_cast<const uint8_t*>(0x59C376);
    if (site[0] != 0xE9 || call[0] != 0xFF || call[1] != 0x93 || load[0] != 0x8B || load[1] != 0x8B) return false;
    int32_t rel;
    std::memcpy(&rel, site + 1, 4);
    const uintptr_t vcmp_jump = uintptr_t(site + 5) + rel;
    if (vcmp_jump < base || vcmp_jump >= vcmp_image_end()) return false;
    uint32_t slot, culprit;
    std::memcpy(&slot, call + 2, 4);
    std::memcpy(&culprit, load + 2, 4);
    auto stub = alloc_code(64);
    if (!stub) return false;
    uint8_t* p = stub;
    auto put = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) *p++ = x; };
    auto put32 = [&](uint32_t v) { std::memcpy(p, &v, 4); p += 4; };
    auto rel_to = [&](uintptr_t target) { put32(uint32_t(target - (uintptr_t(p) + 4))); };
    put({0x66, 0x83, 0xBD}); put32(VEHICLE_SERVER_ID_OFFSET); put({0x00});   // cmp word [ebp+server id], 0
    put({0x0F, 0x85}); rel_to(vcmp_jump);                                    // jne VC:MP's report
    put({0x8B, 0xCD});                                                       // mov ecx, ebp
    put({0x8B, 0x85}); put32(culprit);                                       // mov eax, [ebp+m_pSetOnFireEntity]
    put({0x8B, 0x19});                                                       // mov ebx, [ecx]
    put({0x50});                                                             // push eax
    put({0xFF, 0x93}); put32(slot);                                          // call [ebx+BlowUpCar]
    put({0xE9}); rel_to(0x598C7F);                                           // as the game's jmp after it
    uint8_t jump[5] = {0xE9};
    rel = int32_t(uintptr_t(stub) - uintptr_t(site + 5));
    std::memcpy(jump + 1, &rel, 4);
    write_code(uintptr_t(site), jump, sizeof jump);
    return true;
}

// The first ambient run (2026-09-24) crashed twice more on a NULL near ped, in
// two other loops over m_nearPeds (i < m_numNearPeds, no null check):
// 0x4EC940 `mov ecx,[ebx+edi*4+m_nearPeds]` (crash at 0x4EC947) and 0x4F4120
// `mov eax,[ebp+ebx*4+m_nearPeds]` (NULL passed to 0x51C870, crash 0x51C885).
// Same guard shape as the threat scan: the 7-byte load (live displacement kept)
// moves to a stub that skips a NULL entry to the loop's `inc` and counts it.

struct NearGuard { uintptr_t site; uint8_t modrm; uintptr_t next; const char* name; };
const NearGuard NEAR_GUARDS[] = {{0x4EC940, 0x8C, 0x4ECB12, "0x4EC940 (ecx)"}, {0x4F4120, 0x84, 0x4F42B1, "0x4F4120 (eax)"}};
volatile LONG near_null_count = 0;

bool patch_near_guard(const NearGuard& g) {
    auto site = reinterpret_cast<uint8_t*>(g.site);
    if (site[0] != 0x8B || site[1] != g.modrm) return false;
    const uint8_t reg = (g.modrm >> 3) & 7;   // 1 = ecx, 0 = eax
    auto stub = alloc_code(64);
    if (!stub) return false;
    uint8_t* p = stub;
    std::memcpy(p, site, 7), p += 7;                                     // the load itself
    *p++ = 0x85, *p++ = uint8_t(0xC0 | reg << 3 | reg);                 // test reg, reg
    *p++ = 0x75, *p++ = 12;                                             // jnz ok
    *p++ = 0xF0, *p++ = 0xFF, *p++ = 0x05;                              // lock inc [near_null_count]
    const uint32_t a = uint32_t(uintptr_t(&near_null_count));
    std::memcpy(p, &a, 4), p += 4;
    *p++ = 0xE9;                                                        // jmp next i
    int32_t rel = int32_t(g.next - uintptr_t(p + 4));
    std::memcpy(p, &rel, 4), p += 4;
    *p++ = 0xE9;                                                        // ok: back after the load
    rel = int32_t(g.site + 7 - uintptr_t(p + 4));
    std::memcpy(p, &rel, 4);
    uint8_t jump[7] = {0xE9, 0, 0, 0, 0, 0x90, 0x90};
    rel = int32_t(uintptr_t(stub) - (g.site + 5));
    std::memcpy(jump + 1, &rel, 4);
    write_code(g.site, jump, sizeof jump);
    return true;
}

// Crash when a script ped fired (`/ped 61 kill 33`, a minigun, 2026-09-24:
// eip vcmp+0xE533A, reading 0x30): VC:MP's weapon-fire replacement
// (vcmp+0xE5080) looks up the shooter's player record by +0x36A -- 0 = local,
// 1..100 = the remote table, anything else NULL -- and reads the record with
// no check, twice: vcmp+0xE532A (`cmp byte [ecx+0x30]`, then `[rec+0x75]`) and
// vcmp+0xE53A6 (`cmp byte [eax+0x30],0`, then at +0xE5566 `cmp byte
// [eax+0xCF],0`, where 0 means "do not fire"). Each 14-byte lookup tail (dec,
// cmp 0x63, ja, load, jmp, xor) moves to a stub that falls back to a dummy
// record for a missing one: +0x30 = 0 and +0xCF = 1 lead to the plain fire
// path (vcmp+0xE5573), +0x75 = 0 clears the flag the first site reads.
alignas(16) uint8_t dummy_player_record[0x200] = {};

bool patch_fire_lookup(uintptr_t site, bool into_ecx, uintptr_t back) {
    // dec eax; cmp eax,0x63; ja +6; mov r,[ecx+eax*4+4]; jmp +2; xor r,r
    const uint8_t ecx_form[14] = {0x48, 0x83, 0xF8, 0x63, 0x77, 0x06, 0x8B, 0x4C, 0x81, 0x04, 0xEB, 0x02, 0x33, 0xC9};
    const uint8_t eax_form[14] = {0x48, 0x83, 0xF8, 0x63, 0x77, 0x06, 0x8B, 0x44, 0x81, 0x04, 0xEB, 0x02, 0x33, 0xC0};
    if (std::memcmp(reinterpret_cast<const void*>(site), into_ecx ? ecx_form : eax_form, 14) != 0) return false;
    auto stub = alloc_code(64);
    if (!stub) return false;
    uint8_t* p = stub;
    const uint8_t reg = into_ecx ? 1 : 0;
    *p++ = 0x48;                                             // dec eax
    *p++ = 0x83, *p++ = 0xF8, *p++ = 0x63;                   // cmp eax, 0x63
    *p++ = 0x77, *p++ = 8;                                   // ja dummy
    *p++ = 0x8B, *p++ = uint8_t(0x44 | reg << 3), *p++ = 0x81, *p++ = 0x04;   // mov r, [ecx+eax*4+4]
    *p++ = 0x85, *p++ = uint8_t(0xC0 | reg << 3 | reg);     // test r, r
    *p++ = 0x75, *p++ = 5;                                   // jnz back
    *p++ = uint8_t(0xB8 + reg);                              // dummy: mov r, dummy_player_record
    const uint32_t rec = uint32_t(uintptr_t(dummy_player_record));
    std::memcpy(p, &rec, 4), p += 4;
    *p++ = 0xE9;                                             // back: jmp to the record's use
    const int32_t rel = int32_t(back - uintptr_t(p + 4));
    std::memcpy(p, &rel, 4);
    uint8_t jump[14];
    std::memset(jump, 0x90, sizeof jump);
    jump[0] = 0xE9;
    const int32_t to_stub = int32_t(uintptr_t(stub) - (site + 5));
    std::memcpy(jump + 1, &to_stub, 4);
    write_code(site, jump, sizeof jump);
    return true;
}

// Jacking an ambient car's driver door played the "locked" animation (run of
// 2026-09-24; the passenger door worked). VC:MP replaces CVehicle::
// CanPedOpenLocks (exe 0x5B8460 -> vcmp+0x117B60): for the local player it
// answers "locked" until the server allowed the enter (net vehicle +0xE5, set
// by the "[VEHICLE] Allowed enter" handler at vcmp+0x138B7C). The request
// (0x48, vcmp+0x147F80) is sent only from its CPed::SetEnterCar_AllClear hook
// (exe 0x517DE0 -> vcmp+0x117F90), which GTA calls for a free seat; a jack goes
// through CPed::SetCarJack_AllClear (exe 0x518690, same thiscall(car,
// doorNode, doorFlag) shape), so nothing was asked and the door stayed locked.
// This stub sends the local player's jack of a server vehicle whose driver is
// one of our peds (+0x36A 0xFFFF) into SetEnterCar_AllClear instead: VC:MP asks
// the server, the plugin's AMBIENT_EJECT takes our AI driver out, and the
// allowed enter finds the seat free. Every other jack runs the original.
bool patch_ambient_jack() {
    const uintptr_t jack = 0x518690, enter = 0x517DE0;
    const uint8_t prologue[7] = {0x53, 0x55, 0x89, 0xCD, 0x83, 0xEC, 0x10};   // push ebx; push ebp; mov ebp,ecx; sub esp,0x10
    auto driver_load = reinterpret_cast<const uint8_t*>(0x60744A);           // GET_DRIVER_OF_CAR: mov eax,[eax+pDriver]
    if (std::memcmp(reinterpret_cast<const void*>(jack), prologue, 7) != 0 || driver_load[0] != 0x8B || driver_load[1] != 0x80) return false;
    uint32_t driver_off;
    std::memcpy(&driver_off, driver_load + 2, 4);
    auto stub = alloc_code(96);
    if (!stub) return false;
    uint8_t* p = stub;
    auto put = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) *p++ = x; };
    auto put32 = [&](uint32_t v) { std::memcpy(p, &v, 4); p += 4; };
    auto jcc = [&](uint8_t op) { put({0x0F, op}); uint8_t* at = p; put32(0); return at; };   // near jcc, patched later
    put({0x66, 0x83, 0xB9, 0x6A, 0x03, 0x00, 0x00, 0x00});   // cmp word [ecx+0x36A], 0   (the local player)
    uint8_t* j1 = jcc(0x85);                                   // jne original
    put({0x8B, 0x44, 0x24, 0x04});                             // mov eax, [esp+4]          (the car)
    put({0x66, 0x83, 0xB8, 0xD2, 0x01, 0x00, 0x00, 0x00});   // cmp word [eax+0x1D2], 0   (a server vehicle)
    uint8_t* j2 = jcc(0x84);                                   // je original
    put({0x8B, 0x80}); put32(driver_off);                      // mov eax, [eax+pDriver]
    put({0x85, 0xC0});                                         // test eax, eax
    uint8_t* j3 = jcc(0x84);                                   // je original
    put({0x66, 0x81, 0xB8, 0x6A, 0x03, 0x00, 0x00, 0xFF, 0xFF});   // cmp word [eax+0x36A], 0xFFFF (our ped)
    uint8_t* j4 = jcc(0x85);                                   // jne original
    put({0xE9}); put32(uint32_t(enter - uintptr_t(p + 4)));    // jmp SetEnterCar_AllClear (VC:MP's hook)
    uint8_t* original = p;
    std::memcpy(p, prologue, 7), p += 7;                       // original: the moved prologue
    put({0xE9}); put32(uint32_t(jack + 7 - uintptr_t(p + 4)));
    for (uint8_t* j : {j1, j2, j3, j4}) {
        const int32_t rel = int32_t(original - (j + 4));
        std::memcpy(j, &rel, 4);
    }
    uint8_t jump[7] = {0xE9, 0, 0, 0, 0, 0x90, 0x90};
    const int32_t rel = int32_t(uintptr_t(stub) - (jack + 5));
    std::memcpy(jump + 1, &rel, 4);
    write_code(jack, jump, sizeof jump);
    return true;
}

// Riders of our bikes never fell off when rammed (2026-09-26). VC:MP jumps
// CBike::KnockOffRider (exe 0x613920; args weapon, u8 direction, ped, getBackOn;
// `ret 0x10`) to vcmp+0x118220, which in a net game returns at once for any
// ped but the local player's. This stub sends
// our peds (+0x36A 0xFFFF: script and ambient) to the original code instead;
// everyone else still goes through VC:MP's.
bool patch_bike_knockoff() {
    const uintptr_t at = 0x613920;
    const uint8_t prologue[10] = {0x53, 0x56, 0x57, 0x55, 0x81, 0xEC, 0xD0, 0x00, 0x00, 0x00};   // push ebx,esi,edi,ebp; sub esp,0xD0
    auto p0 = reinterpret_cast<const uint8_t*>(at);
    int32_t rel;
    std::memcpy(&rel, p0 + 1, 4);
    const uintptr_t vcmp = at + 5 + rel;
    if (p0[0] != 0xE9 || vcmp != base + 0x118220 || std::memcmp(p0 + 5, prologue + 5, 5) != 0) return false;
    auto stub = alloc_code(64);
    if (!stub) return false;
    uint8_t* p = stub;
    auto put = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) *p++ = x; };
    auto put32 = [&](uint32_t v) { std::memcpy(p, &v, 4); p += 4; };
    put({0x8B, 0x44, 0x24, 0x0C});                                   // mov eax, [esp+0xC]   (the ped)
    put({0x85, 0xC0});                                               // test eax, eax
    put({0x74, 0x1A});                                               // je vcmp (stub +34)
    put({0x66, 0x81, 0xB8, 0x6A, 0x03, 0x00, 0x00, 0xFF, 0xFF});    // cmp word [eax+0x36A], 0xFFFF
    put({0x75, 0x0F});                                               // jne vcmp
    std::memcpy(p, prologue, 10), p += 10;                           // the original prologue...
    put({0xE9}); put32(uint32_t(at + 10 - uintptr_t(p + 4)));        // ...and on into the game's code
    put({0xE9}); put32(uint32_t(vcmp - uintptr_t(p + 4)));           // vcmp: VC:MP's hook
    uint8_t jump[5] = {0xE9};
    const int32_t to_stub = int32_t(uintptr_t(stub) - (at + 5));
    std::memcpy(jump + 1, &to_stub, 4);
    write_code(at, jump, 5);
    return true;
}

bool patch_fire_shooter_lookups() {
    dummy_player_record[0xCF] = 1;
    const bool a = patch_fire_lookup(base + 0xE532A, true, base + 0xE5338);
    const bool b = patch_fire_lookup(base + 0xE53A6, false, base + 0xE53B4);
    return a && b;
}

// ROOT CAUSE of the NULL near peds (confirmed by a layout log on 2026-09-24:
// "path clear stores at +0x56C +0x588 +0x268 +0x26C +0x270 +0x274 +0x278
// +0x27C", and the NULLs found were always slots 2..7): VC:MP swaps CPed's
// path block (8 node pointers at +0x260, words at +0x280/+0x282, +0x284) with
// m_nearPeds (+0x56C), but its lists move only +0x260/+0x264/+0x280/+0x282/
// +0x284 accesses. The inlined "clear follow path" sequences (8 zero stores,
// in ~60 CPed functions), the unrolled path shift at 0x4F9CDD and the CPed
// constructor still address +0x268..+0x27C -- now m_nearPeds[2..7] -- so a ped
// that clears its path zeroes part of its near list without lowering the
// count. Finishing the move: each displacement below (the address of the
// disp32 field; generated with capstone from every instruction in
// 0x4EF000..0x50E300 with disp 0x268..0x27C that no VC:MP list covers) goes
// from 0x26x to 0x26x + 0x30C, i.e. into the moved path block 0x574..0x588.
// Each field is checked first; one that does not read 0x268..0x27C is left.
const uint32_t PATH_BLOCK_DISPS[] = {
    0x4EF630, 0x4EF63A, 0x4EF644, 0x4EF64E, 0x4EF658, 0x4EF662, 0x4EF73B, 0x4EF745,
    0x4EF74F, 0x4EF759, 0x4EF763, 0x4EF76D, 0x4EF913, 0x4EF91D, 0x4EF927, 0x4EF931,
    0x4EF93B, 0x4EF945, 0x4F0502, 0x4F050C, 0x4F0516, 0x4F0520, 0x4F052A, 0x4F0534,
    0x4F158B, 0x4F1595, 0x4F159F, 0x4F15A9, 0x4F15B3, 0x4F15BD, 0x4F16CF, 0x4F16D9,
    0x4F16E3, 0x4F16ED, 0x4F16F7, 0x4F1701, 0x4F1746, 0x4F1750, 0x4F175A, 0x4F1764,
    0x4F176E, 0x4F1778, 0x4F50B2, 0x4F50BC, 0x4F50C6, 0x4F50D0, 0x4F50DA, 0x4F50E4,
    0x4F53BD, 0x4F53C7, 0x4F53D1, 0x4F53DB, 0x4F53E5, 0x4F53EF, 0x4F562F, 0x4F5639,
    0x4F5643, 0x4F564D, 0x4F5657, 0x4F5661, 0x4F594B, 0x4F5955, 0x4F595F, 0x4F5969,
    0x4F5973, 0x4F597D, 0x4F59FB, 0x4F5A05, 0x4F5A0F, 0x4F5A19, 0x4F5A23, 0x4F5A2D,
    0x4F5BA4, 0x4F5BAE, 0x4F5BB8, 0x4F5BC2, 0x4F5BCC, 0x4F5BD6, 0x4F5E79, 0x4F5E83,
    0x4F5E8D, 0x4F5E97, 0x4F5EA1, 0x4F5EAB, 0x4F62F0, 0x4F62FA, 0x4F6304, 0x4F630E,
    0x4F6318, 0x4F6322, 0x4F6489, 0x4F6493, 0x4F649D, 0x4F64A7, 0x4F64B1, 0x4F64BB,
    0x4F6770, 0x4F677A, 0x4F6784, 0x4F678E, 0x4F6798, 0x4F67A2, 0x4F692D, 0x4F6937,
    0x4F6941, 0x4F694B, 0x4F6955, 0x4F695F, 0x4F6EE2, 0x4F6EEC, 0x4F6EF6, 0x4F6F00,
    0x4F6F0A, 0x4F6F14, 0x4F7066, 0x4F7070, 0x4F707A, 0x4F7084, 0x4F708E, 0x4F7098,
    0x4F764F, 0x4F7659, 0x4F7663, 0x4F766D, 0x4F7677, 0x4F7681, 0x4F7711, 0x4F771B,
    0x4F7725, 0x4F772F, 0x4F7739, 0x4F7743, 0x4F77A1, 0x4F77AB, 0x4F77B5, 0x4F77BF,
    0x4F77C9, 0x4F77D3, 0x4F788F, 0x4F7899, 0x4F78A3, 0x4F78AD, 0x4F78B7, 0x4F78C1,
    0x4F7936, 0x4F7940, 0x4F794A, 0x4F7954, 0x4F795E, 0x4F7968, 0x4F952C, 0x4F9536,
    0x4F9540, 0x4F954A, 0x4F9554, 0x4F955E, 0x4F96AF, 0x4F96B9, 0x4F96C3, 0x4F96CD,
    0x4F96D7, 0x4F96E1, 0x4F9A0D, 0x4F9A17, 0x4F9A21, 0x4F9A2B, 0x4F9A35, 0x4F9A3F,
    0x4F9B4A, 0x4F9B54, 0x4F9B5E, 0x4F9B68, 0x4F9B72, 0x4F9B7C, 0x4F9C6A, 0x4F9C74,
    0x4F9C7E, 0x4F9C88, 0x4F9C92, 0x4F9C9C, 0x4F9CEB, 0x4F9CF7, 0x4F9CFD, 0x4F9D03,
    0x4F9D09, 0x4F9D0F, 0x4F9D15, 0x4F9D1B, 0x4F9D21, 0x4F9D27, 0x4F9D2D, 0x4FA6E0,
    0x4FA6EA, 0x4FA6F4, 0x4FA6FE, 0x4FA708, 0x4FA712, 0x4FAA3D, 0x4FAA47, 0x4FAA51,
    0x4FAA5B, 0x4FAA65, 0x4FAA6F, 0x4FADB4, 0x4FADBE, 0x4FADC8, 0x4FADD2, 0x4FADDC,
    0x4FADE6, 0x4FAF7F, 0x4FAF89, 0x4FAF93, 0x4FAF9D, 0x4FAFA7, 0x4FAFB1, 0x4FB0AE,
    0x4FB0B8, 0x4FB0C2, 0x4FB0CC, 0x4FB0D6, 0x4FB0E0, 0x4FB94E, 0x4FB958, 0x4FB962,
    0x4FB96C, 0x4FB976, 0x4FB980, 0x4FBBCE, 0x4FBBD8, 0x4FBBE2, 0x4FBBEC, 0x4FBBF6,
    0x4FBC00, 0x4FBE9C, 0x4FBEA6, 0x4FBEB0, 0x4FBEBA, 0x4FBEC4, 0x4FBECE, 0x4FC4A0,
    0x4FC4AA, 0x4FC4B4, 0x4FC4BE, 0x4FC4C8, 0x4FC4D2, 0x4FC6B1, 0x4FC6BB, 0x4FC6C5,
    0x4FC6CF, 0x4FC6D9, 0x4FC6E3, 0x4FC8E2, 0x4FC8EC, 0x4FC8F6, 0x4FC900, 0x4FC90A,
    0x4FC914, 0x4FCC11, 0x4FCC1B, 0x4FCC25, 0x4FCC2F, 0x4FCC39, 0x4FCC43, 0x4FCE7A,
    0x4FCE84, 0x4FCE8E, 0x4FCE98, 0x4FCEA2, 0x4FCEAC, 0x4FD0FE, 0x4FD108, 0x4FD112,
    0x4FD11C, 0x4FD126, 0x4FD130, 0x4FDB9E, 0x4FDBA8, 0x4FDBB2, 0x4FDBBC, 0x4FDBC6,
    0x4FDBD0, 0x4FE020, 0x4FE02A, 0x4FE034, 0x4FE03E, 0x4FE048, 0x4FE052, 0x500254,
    0x50025E, 0x500268, 0x500272, 0x50027C, 0x500286, 0x500582, 0x50058C, 0x500596,
    0x5005A0, 0x5005AA, 0x5005B4, 0x5006FD, 0x500707, 0x500711, 0x50071B, 0x500725,
    0x50072F, 0x500E7B, 0x500E85, 0x500E8F, 0x500E99, 0x500EA3, 0x500EAD, 0x501224,
    0x50122E, 0x501238, 0x501242, 0x50124C, 0x501256, 0x50983C, 0x509846, 0x509850,
    0x50985A, 0x509864, 0x50986E, 0x509E61, 0x509E6B, 0x509E75, 0x509E7F, 0x509E89,
    0x509E93, 0x50C68A, 0x50C694, 0x50C69E, 0x50C6A8, 0x50C6B2, 0x50C6BC, 0x50C7A3,
    0x50C7AD, 0x50C7B7, 0x50C7C1, 0x50C7CB, 0x50C7D5, 0x50C858, 0x50C862, 0x50C86C,
    0x50C876, 0x50C880, 0x50C88A, 0x50C97B, 0x50C985, 0x50C98F, 0x50C999, 0x50C9A3,
    0x50C9AD, 0x50CA68, 0x50CA72, 0x50CA7C, 0x50CA86, 0x50CA90, 0x50CA9A, 0x50CBB6,
    0x50CBC0, 0x50CBCA, 0x50CBD4, 0x50CBDE, 0x50CBE8, 0x50E1BE, 0x50E1CC, 0x50E1DA,
    0x50E1E8, 0x50E1F6, 0x50E204,
};

void fix_path_block_disps() {
    // Only when VC:MP's swap is in place: m_nearPeds read at +0x260 (0x50C144).
    if (*reinterpret_cast<const uint32_t*>(0x50C147) != 0x260) {
        log("path block fix: m_nearPeds is not at +0x260; nothing done");
        return;
    }
    int moved = 0, skipped = 0;
    // One protect and one flush over the whole range, not ~400 of each.
    const auto [lo, hi] = std::minmax_element(std::begin(PATH_BLOCK_DISPS), std::end(PATH_BLOCK_DISPS));
    const auto range = reinterpret_cast<void*>(uintptr_t(*lo));
    const size_t length = *hi + 4 - *lo;
    DWORD old;
    VirtualProtect(range, length, PAGE_EXECUTE_READWRITE, &old);
    for (uint32_t at : PATH_BLOCK_DISPS) {
        auto disp = reinterpret_cast<uint32_t*>(uintptr_t(at));
        if (*disp < 0x268 || *disp > 0x27C || (*disp & 3)) {
            ++skipped;
            continue;
        }
        *disp += 0x30C;
        ++moved;
    }
    VirtualProtect(range, length, old, &old);
    FlushInstructionCache(GetCurrentProcess(), range, length);
    char text[128];
    std::snprintf(text, sizeof text, "path block fix: %d CPed path accesses moved off m_nearPeds[2..7], %d left (unexpected bytes)", moved, skipped);
    log(text);
}


// Logs a blip the patch above skipped: index, type, handle, whether the handle
// is alive, and for a live ped its in-vehicle flag and vehicle pointer (which
// null path it took).
void report_radar_null() {   // plain frame for __try
    static LONG seen = 0;
    const LONG n = radar_null_count;
    if (n == seen) return;
    const LONG was = seen;
    seen = n;
    static int logged = 0;
    if (logged >= 10) return;
    ++logged;
    const int32_t offset = radar_null_offset;
    int32_t type = -1, handle = -1, alive = -1, in_vehicle = -1;
    uint32_t vehicle = 0;
    __try {
        auto cmp = reinterpret_cast<const uint8_t*>(RADAR_IN_USE_CMP);
        uint32_t disp;
        std::memcpy(&disp, cmp + 2, 4);
        auto trace = reinterpret_cast<const uint8_t*>(uintptr_t(disp - RADAR_TRACE_IN_USE)) + offset;
        std::memcpy(&type, trace + RADAR_TRACE_BLIP_TYPE, 4);
        std::memcpy(&handle, trace + RADAR_TRACE_ENTITY_HANDLE, 4);
        alive = pool_handle_alive_guarded(STORE_CAR_PED_POOL, handle);
        auto flag_cmp = reinterpret_cast<const uint8_t*>(0x4C4090), vehicle_load = reinterpret_cast<const uint8_t*>(0x4C4099);
        const bool known = flag_cmp[0] == 0x80 && flag_cmp[1] == 0xB8 && flag_cmp[6] == 0 && vehicle_load[0] == 0x8B && vehicle_load[1] == 0x80;
        if (alive == 1 && known) {
            const uintptr_t ped = ped_pointer_guarded(handle);
            uint32_t flag_off, vehicle_off;
            std::memcpy(&flag_off, flag_cmp + 2, 4), std::memcpy(&vehicle_off, vehicle_load + 2, 4);
            if (ped) {
                in_vehicle = *reinterpret_cast<const uint8_t*>(ped + flag_off);
                vehicle = *reinterpret_cast<const uint32_t*>(ped + vehicle_off);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    char text[160];
    std::snprintf(text, sizeof text,
                  "radar: skipped null-entity char blip %d (type %d, handle 0x%X, alive %d, in vehicle %d, vehicle 0x%X), %ld new skips",
                  int(offset / RADAR_TRACE_SIZE), int(type), unsigned(handle), int(alive), int(in_vehicle), unsigned(vehicle),
                  long(n - was));
    log(text);
}

// Peds EXEC created (CREATE_CHAR and friends), let go of at MISSION_CLEANUP.
// `key` is the shadow key the creating command wrote the handle to: the ped's
// id on every client (ped sync).
struct CreatedPed {
    uint32_t key;
    int32_t handle;
    int32_t last_health;   // -1 = unknown
    bool reported_dead;
    int32_t weapons[10][2] = {};   // leader: GET_CHAR_WEAPON_IN_SLOT 1..10 (type, ammo), read once a second
    int32_t money = 0;             // SET_CHAR_MONEY (CPed::bMoneyHasBeenGivenByScript)
    bool drop_done = false;        // death seen: PED_DROP sent (leader) or not ours to send
    DWORD seated_at = 0;           // follower: last seat change (follow_seat)
    uint16_t last_vehicle = 0;     // server vehicle it was last seen in (0 = on foot); the leader's, for a stream-out
    float last_xyz[3] = {};        // follower: where our copy was last seen alive
    bool gone_logged = false;      // follower: our copy is gone; leader: it went with a streamed-out car
    DWORD recreate_at = 0;         // follower: last attempt to make a lost copy again
    // Leader: its kill order (SET_CHAR_OBJ_KILL_CHAR_*, 0 = none) and the VC:MP
    // id of the player it goes after (-1 none); retargeted to the nearest player.
    uint16_t kill_op = 0;
    int32_t target_id = -1;
    // Follower: steering our copy to the leader's reports (as an ambient puppet).
    float rep_xyz[3] = {}, vel[2] = {}, speed = 0;
    DWORD rep_at = 0;
    bool going = false, attacking = false;   // a goto objective is set; attacking our player (the leader's says so)
    float goto_xyz[3] = {};
    bool leader_in_car = false;    // follower: the leader's copy is in a car (last PED_STATE)
    bool boarding = false;         // follower: an enter-as-passenger order is out (follow_seat)
    bool dead_unreported = false;  // follower: our copy died where its death was not reported
};
std::vector<CreatedPed> created_peds;
// Follower: to make a copy again when the game lost it (2026-09-28, THE PARTY:
// VC:MP streamed the leader's car out with our Mercedes in it). Per ped key, the
// EXEC that created it and the latest EXEC of each command the story sent it
// since (replies zeroed); run again, they create and set it up the same way.
std::map<uint32_t, std::vector<uint8_t>> ped_creation;
std::map<uint32_t, std::map<uint16_t, std::vector<uint8_t>>> ped_setup;
// Not setup: removal, position, seat and health come from the sync instead.
const std::set<uint16_t> NOT_SETUP = {0x009B, 0x01C2, 0x0362, 0x036A, 0x0431, 0x00A1, 0x0223, 0x0173, 0x0321};
// SET_CHAR_OBJ_* (every objective opcode in reference/vc.json): the ped's current order.
const std::set<uint16_t> OBJECTIVES = {0x011C, 0x0192, 0x0193, 0x0194, 0x01C9, 0x01CA, 0x01CB, 0x01CC, 0x01CE, 0x01CF,
                                       0x01D0, 0x01D1, 0x01D2, 0x01D3, 0x01D4, 0x01D5, 0x01D8, 0x01D9, 0x01E1, 0x0211,
                                       0x0239, 0x0365, 0x0377, 0x03E2, 0x046B, 0x04C2, 0x04C6, 0x0502, 0x0580};
bool creates_ped(uint16_t opcode) {
    return opcode == 0x009A || opcode == 0x0129 || opcode == 0x01C8 || opcode == 0x0376 || opcode == 0x0560 ||
           opcode == 0x0561;
}

// `code` starts with the u16 opcode. False if the game faulted.
bool run_command(uint8_t* script, const uint8_t* code) {   // no C++ objects here: __try needs a plain frame
    uint16_t command = uint16_t(code[0] | code[1] << 8) & 0x7FFF;
    if (command < 100 || command >= 1500) return false;
    uint32_t ip = uint32_t(uintptr_t(code) + 2 - SCRIPT_SPACE);
    std::memcpy(script + 0x10, &ip, 4);
    ++in_run_command;
    __try {
        reinterpret_cast<int8_t(__fastcall*)(uint8_t*, void*, int)>(COMMAND_HANDLERS[command / 100])(script, nullptr, command);
        --in_run_command;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        --in_run_command;
        return false;
    }
}

// ---- story markers (MARKERS) -------------------------------------------------
// The pink ground cylinders of the story: coordinate blips and script spheres.
// The game draws script spheres from CTheScripts' own per-frame code, which
// VC:MP NOPed along with the script engine, so we draw them ourselves. The
// command handlers are intact, and DRAW_SPHERE's (SP's
// COMMAND_DRAW_SPHERE) places exactly the marker CTheScripts::DrawScriptSpheres
// does: the same C3dMarkers::PlaceMarkerSet(MARKERTYPE_CYLINDER, .., SPHERE_MARKER_*).
// A placed marker lives one frame, so coop_frame() re-issues the whole list.
// 10, not 16: the engine's 3D marker table (C3dMarkers) has exactly 32 slots,
// and PlaceMarkerSet/DRAW_SPHERE draws 3 concentric rings per marker (3
// slots each) -- floor(32/3) = 10. Must match the server's send_markers cap.
constexpr int MAX_MARKERS = 10;
float markers[MAX_MARKERS][4];   // x, y, z, radius
LONG marker_count = 0;   // written by the message handler, read by coop_frame: the same thread
// The marker budget and cutscene rules (RADAR_RESEARCH S6): the 32 slots are
// shared with the arrows over our entity blips (blips_frame counts them), and
// SP draws no 3D markers while a cutscene runs (CHud::Draw).
LONG blip_arrows = 0;
bool cutscene_on = false;   // START_CUTSCENE .. CLEAR_CUTSCENE
int32_t script_radar = 1;   // the script's last DISPLAY_RADAR, restored after a cutscene

void set_markers(const uint8_t* p, uint32_t size) {
    if (size < 1) return;
    LONG n = p[0] < MAX_MARKERS ? p[0] : MAX_MARKERS;
    if (size < 1 + uint32_t(n) * 16) return;
    std::memcpy(markers, p + 1, size_t(n) * 16);
    marker_count = n;

    static LONG last_logged_n = -1;
    if (n != last_logged_n) {
        last_logged_n = n;
        char text[128];
        if (n > 0)
            std::snprintf(text, sizeof text, "set_markers: count %ld, first at %.1f %.1f %.1f r%.1f", long(n),
                          double(markers[0][0]), double(markers[0][1]), double(markers[0][2]), double(markers[0][3]));
        else
            std::snprintf(text, sizeof text, "set_markers: count 0");
        log(text);
    }
}

// ---- Ambient population, debug toggle /ambient (RESEARCH §9.10) ------------
// VC:MP stops GTA's own population by writing a `ret` (0xC3) over the first
// byte of CPopulation::AddToPopulation (0x53BA80, disk 0x53) and of
// CCarCtrl::GenerateRandomCars (0x4292A0, disk 0x80), both in vcmp+0x1155F0.
// AMBIENT 1 puts the disk bytes back, AMBIENT 0
// writes the ret again. Nothing is synced yet: each coop client grows its own
// population around its own player.
// Two hooks, installed at startup (2026-10-01; before, at the first AMBIENT 1)
// and left in, make what GTA
// creates safe for VC:MP. Pool slots are reused and never cleared, so a new
// entity carries whatever the last one left at VC:MP's id fields:
// - CPed::operator new (0x50DA60: mov ecx,[pool]; call CPool::New; ret):
//   every new ped that is not a CPlayerPed (size 0x6D8) gets 0xFFFF at +0x36A,
//   as mark_script_ped does; otherwise it reads as the local player (0) or as a
//   stale remote player. VC:MP writes a player's id after creating it,
//   so players are unaffected.
// - CVehicle::operator new (0x5BAB20, same shape): +0x1D2 = 0. A stale server
//   id would make VC:MP send driver sync for another server car when the player
//   sits in this one. VC:MP writes its own vehicles' id after creation.
// The first S0 run (2026-09-24) restored both first bytes and nothing was ever
// allocated, so each generator is now entered through a counting stub: AMBIENT 1
// writes `jmp stub` over the prologue (the stub counts, runs the moved prologue,
// jumps back), AMBIENT 0 writes the ret over its first byte again. The
// prologues are whole position-independent instructions (disk bytes, checked).
struct AmbientSite {
    uintptr_t at;
    uint8_t prologue[10];
    size_t len;
    const char* name;
    volatile LONG calls;
    uint8_t* stub;
};
AmbientSite AMBIENT_SITES[] = {
    {0x53BA80, {0x53, 0x56, 0x57, 0x55, 0x81, 0xEC, 0xB0, 0x01, 0x00, 0x00}, 10, "CPopulation::AddToPopulation"},   // push x4; sub esp,0x1B0
    {0x4292A0, {0x80, 0x3D, 0xB2, 0x0A, 0xA1, 0x00, 0x00}, 7, "CCarCtrl::GenerateRandomCars"},                     // cmp byte [cutscene running],0
};
volatile LONG ambient_peds_marked = 0, ambient_vehicles_cleared = 0;
bool ambient_on = false;

// Stub = head (counting code) + the moved prologue + jmp back to at+len.
uint8_t* make_entry_stub(const uint8_t* head, size_t head_len, uintptr_t at, const uint8_t* prologue, size_t len) {
    auto stub = alloc_code(head_len + len + 16);
    if (!stub) return nullptr;
    std::memcpy(stub, head, head_len);
    std::memcpy(stub + head_len, prologue, len);
    uint8_t* j = stub + head_len + len;
    j[0] = 0xE9;
    const int32_t rel = int32_t(at + len - uintptr_t(j + 5));
    std::memcpy(j + 1, &rel, 4);
    return stub;
}

// `jmp stub` padded with NOPs to the prologue's length.
void write_entry_jump(uintptr_t at, const uint8_t* stub, size_t len) {
    uint8_t code[16];
    std::memset(code, 0x90, sizeof code);
    code[0] = 0xE9;
    const int32_t rel = int32_t(uintptr_t(stub) - (at + 5));
    std::memcpy(code + 1, &rel, 4);
    write_code(at, code, len);
}


// Points the `call CPool::New` at fn+6 of an operator new at a stub built from
// `tail` (the code after `call New`, ending in ret). Checks the shape first.
bool install_new_hook(uintptr_t fn, uintptr_t pool_new, const uint8_t* tail, size_t n) {
    auto f = reinterpret_cast<uint8_t*>(fn);
    int32_t rel;
    std::memcpy(&rel, f + 7, 4);
    if (f[0] != 0x8B || f[1] != 0x0D || f[6] != 0xE8 || f[11] != 0xC3 || fn + 11 + rel != pool_new) return false;
    auto stub = alloc_code(64);
    if (!stub) return false;
    stub[0] = 0xE8;   // call CPool::New (ecx is still the pool)
    rel = int32_t(pool_new - uintptr_t(stub + 5));
    std::memcpy(stub + 1, &rel, 4);
    std::memcpy(stub + 5, tail, n);
    rel = int32_t(uintptr_t(stub) - uintptr_t(f + 11));
    write_code(uintptr_t(f + 7), reinterpret_cast<const uint8_t*>(&rel), 4);
    return true;
}

uintptr_t site_target(uintptr_t at);

void install_ambient_hooks() {
    static bool done = false;
    if (done) return;
    done = true;
    auto put32 = [](uint8_t* p, const volatile LONG* v) { uint32_t a = uint32_t(uintptr_t(v)); std::memcpy(p, &a, 4); };
    // sizeof(CPlayerPed): the `push size; call CPed::operator new` at 0x5383E7.
    auto player_new = reinterpret_cast<const uint8_t*>(0x5383E7);
    if (player_new[0] != 0x68 || player_new[5] != 0xE8 || site_target(0x5383EC) != 0x50DA60) {
        log(("ambient: unexpected bytes at the CPlayerPed allocation, hooks not installed: " + hex_bytes(0x5383E7, 10)).c_str());
        return;
    }
    // [esp] = back into operator new, [esp+4] = its caller, [esp+8] = the size.
    uint8_t ped[] = {0x85, 0xC0, 0x74, 0x1A,                                     // test eax,eax; jz done
                     0x81, 0x7C, 0x24, 0x08, 0xD8, 0x06, 0x00, 0x00, 0x74, 0x10,   // cmp dword [esp+8],0x6D8; je done
                     0x66, 0xC7, 0x80, 0x6A, 0x03, 0x00, 0x00, 0xFF, 0xFF,         // mov word [eax+0x36A],0xFFFF
                     0xF0, 0xFF, 0x05, 0, 0, 0, 0,                                 // lock inc [ambient_peds_marked]
                     0xC3};                                                        // done: ret
    put32(ped + 26, &ambient_peds_marked);
    std::memcpy(ped + 8, player_new + 1, 4);
    uint8_t veh[] = {0x85, 0xC0, 0x74, 0x10,                                     // test eax,eax; jz done
                     0x66, 0xC7, 0x80, 0xD2, 0x01, 0x00, 0x00, 0x00, 0x00,         // mov word [eax+0x1D2],0
                     0xF0, 0xFF, 0x05, 0, 0, 0, 0,                                 // lock inc [ambient_vehicles_cleared]
                     0xC3};
    put32(veh + 16, &ambient_vehicles_cleared);
    log(install_new_hook(0x50DA60, 0x50F000, ped, sizeof ped) ? "ambient: ped creation hook installed (non-player peds get id 0xFFFF)"
                                                              : ("ambient: unexpected bytes at CPed::operator new, not hooked: " + hex_bytes(0x50DA60, 12)).c_str());
    log(install_new_hook(0x5BAB20, 0x5BB490, veh, sizeof veh) ? "ambient: vehicle creation hook installed (+0x1D2 cleared)"
                                                              : ("ambient: unexpected bytes at CVehicle::operator new, not hooked: " + hex_bytes(0x5BAB20, 12)).c_str());
}

struct AmbientCensus {
    int peds = 0, local = 0, remote = 0, marked = 0, other = 0;   // by the VC:MP id at +0x36A
    int vehicles = 0, vcmp = 0, zero = 0, stale = 0;              // by the server id at +0x1D2
    bool ok = false;
};

void ambient_census_guarded(AmbientCensus& c) {   // plain frame for __try
    __try {
        auto vsite = reinterpret_cast<const uint8_t*>(STORE_CAR_VEHICLE_POOL);
        PedPool pp;
        if (vsite[0] != 0x8B || vsite[1] != 0x0D || !ped_pool(pp)) return;
        for (int32_t i = 0; i < pp.count; ++i) {
            if (pp.flags[i] & 0x80) continue;
            ++c.peds;
            const uint16_t id = *reinterpret_cast<const uint16_t*>(pp.entries + i * pp.size + 0x36A);
            if (id == 0) ++c.local;
            else if (id <= 100) ++c.remote;
            else if (id == 0xFFFF) ++c.marked;
            else ++c.other;
        }
        uintptr_t holder;
        std::memcpy(&holder, vsite + 2, 4);
        auto pool = *reinterpret_cast<const uintptr_t**>(holder);
        for (int32_t i = 0; i < int32_t(pool[2]); ++i) {
            if (reinterpret_cast<const uint8_t*>(pool[1])[i] & 0x80) continue;
            ++c.vehicles;
            const uint16_t id = *reinterpret_cast<const uint16_t*>(pool[0] + i * VEHICLE_ENTRY_SIZE + VEHICLE_SERVER_ID_OFFSET);
            if (id == 0) ++c.zero;
            else if (id <= 1000) ++c.vcmp;
            else ++c.stale;
        }
        c.ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// The inputs of AddToPopulation's ped cap and GenerateOneRandomCar's car cap
// (and CPlayerInfo's size, `imul ebx, ebx, size` at 0x53BAD9),
// each read through the live instruction that uses it (VC:MP relocates
// CWorld::Players and may move others). 1.0 addresses [disasm 2026-09-24]:
// peds max = (zone +0 + zone +0x2C words) * PlayerInfo[focus]+0x12C (road
// density) * [0x694DC0] (ped density mult) * [0x6DBA00] (ini ped mult),
// capped at [0x694DC8] (max peds, outdoors), compared with [0xA1069C] (total
// peds); cars: [0xA1029C] (random cars) against PlayerInfo+0x128 (traffic
// mult, word) * [0x686FC8] (car density mult), and the total against [0x686FCC].
struct AmbientGates {
    int focus = -1, area = -1, max_peds = -1, total_peds = -1, random_cars = -1, max_cars = -1, traffic = -1;
    float road = -1, ped_mult = -1, ped_ini = -1, car_mult = -1;
    int zone_car = -1, zone_ped = -1;
    bool ok = false;
};

void ambient_gates_guarded(AmbientGates& g) {   // plain frame for __try
    __try {
        auto code = [](uintptr_t at, uint8_t b0, uint8_t b1) {
            auto p = reinterpret_cast<const uint8_t*>(at);
            if (p[0] != b0 || p[1] != b1) RaiseException(0xE0000001, 0, 0, nullptr);
            uint32_t v;
            std::memcpy(&v, p + 2, 4);
            return v;
        };
        const uint32_t focus_at = code(0x53BAC1 + 1, 0xB6, 0x1D);   // movzx ebx, byte [PlayerInFocus]
        const uint32_t players = code(0x53BAE0, 0x81, 0xC3);        // add ebx, CWorld::Players
        const uint32_t info_size = code(0x53BAD9, 0x69, 0xDB);      // imul ebx, ebx, sizeof(CPlayerInfo)
        const uint32_t road_off = code(0x53BEB5, 0xD8, 0x8B);       // fmul [ebx + road density]
        const uint32_t traffic_off = code(0x53BBF0, 0x8B, 0x83);    // mov ax, [ebx + traffic mult] (66 prefix at -1)
        g.focus = *reinterpret_cast<const uint8_t*>(focus_at);
        const uintptr_t info = players + uint32_t(g.focus) * info_size;
        g.road = *reinterpret_cast<const float*>(info + road_off);
        g.traffic = *reinterpret_cast<const uint16_t*>(info + traffic_off);
        g.area = *reinterpret_cast<const int32_t*>(code(0x53BB37, 0x83, 0x3D));
        g.ped_mult = *reinterpret_cast<const float*>(code(0x53BEBB, 0xD8, 0x0D));
        g.ped_ini = *reinterpret_cast<const float*>(code(0x53BE76, 0xD9, 0x05));
        g.max_peds = *reinterpret_cast<const int32_t*>(code(0x53BE66, 0x8B, 0x35));
        g.total_peds = *reinterpret_cast<const int32_t*>(code(0x53BF1E, 0x39, 0x05));
        g.car_mult = *reinterpret_cast<const float*>(code(0x53BC09, 0xD8, 0x0D));
        g.random_cars = *reinterpret_cast<const int32_t*>(code(0x53BC0F, 0xDB, 0x05));
        g.max_cars = *reinterpret_cast<const int32_t*>(code(0x53BC41, 0x3B, 0x05));
        g.ok = true;
        // CTheZones::GetZoneInfoForTimeOfDay(&pos, &info) at FindPlayerCentreOfWorld(focus),
        // exactly as AddToPopulation calls them (0x53BAE6, 0x53BB19).
        auto centre = reinterpret_cast<const float* (__cdecl*)(int)>(0x4BC0A0);
        auto zone_info = reinterpret_cast<void(__cdecl*)(const float*, uint8_t*)>(0x4DC500);
        float pos[3];
        std::memcpy(pos, centre(g.focus), sizeof pos);
        uint8_t zone[0x200] = {};
        zone_info(pos, zone);
        g.zone_car = *reinterpret_cast<const int16_t*>(zone);
        g.zone_ped = *reinterpret_cast<const int16_t*>(zone + 0x2C);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void amb_peds_counts(int& owned, int& puppets, int& waiting);

void ambient_census() {
    AmbientGates g;
    ambient_gates_guarded(g);
    {
        char text[400];
        std::snprintf(text, sizeof text,
                      "ambient gates%s: calls AddToPopulation %ld, GenerateRandomCars %ld; "
                      "focus %d, area %d, zone car/ped density %d/%d, road density %.2f, ped mult %.2f, ini ped mult %.2f, "
                      "peds %d of max %d; cars: random %d, traffic mult %d, car mult %.2f, max in use %d",
                      g.ok ? "" : " (partly unreadable)", long(AMBIENT_SITES[0].calls), long(AMBIENT_SITES[1].calls), g.focus, g.area,
                      g.zone_car, g.zone_ped, g.road,
                      g.ped_mult, g.ped_ini, g.total_peds, g.max_peds, g.random_cars, g.traffic, g.car_mult, g.max_cars);
        log(text);
        send_message(coop_protocol::AMBIENT_CENSUS, text);
    }
    AmbientCensus c;
    ambient_census_guarded(c);
    char text[256];
    if (!c.ok)
        std::snprintf(text, sizeof text, "ambient census: pools unreadable");
    else
        std::snprintf(text, sizeof text,
                      "ambient census (%s): peds %d (local player id 0: %d, remote players: %d, marked 0xFFFF: %d, other ids: %d); "
                      "vehicles %d (VC:MP ids: %d, id 0: %d, out of range: %d); since the hooks: %ld peds marked, %ld vehicles cleared",
                      ambient_on ? "on" : "off", c.peds, c.local, c.remote, c.marked, c.other, c.vehicles, c.vcmp, c.zero, c.stale,
                      long(ambient_peds_marked), long(ambient_vehicles_cleared));
    log(text);
    send_message(coop_protocol::AMBIENT_CENSUS, text);
    int owned, puppets, waiting;
    amb_peds_counts(owned, puppets, waiting);
    std::snprintf(text, sizeof text, "ambient synced peds: %d ours, %d puppets, %d waiting for a model or dead", owned, puppets, waiting);
    log(text);
    send_message(coop_protocol::AMBIENT_CENSUS, text);
}

// VC:MP zeroes PedDensityMultiplier and CarDensityMultiplier once at game setup
// (vcmp+0xF9EC0, through pointers to 0x694DC0/0x686FC8),
// which caps both generators at 0. Found by the "ambient gates" line of the
// second S0 run: ~30 calls/s each, both multipliers 0.00. Each is written
// through the live instruction that reads it; returns false if unreadable.
bool set_density_guarded(float value) {   // plain frame for __try
    __try {
        auto p = reinterpret_cast<const uint8_t*>(0x53BEBB);   // fmul [PedDensityMultiplier]
        auto q = reinterpret_cast<const uint8_t*>(0x53BC09);   // fmul [CarDensityMultiplier]
        if (p[0] != 0xD8 || p[1] != 0x0D || q[0] != 0xD8 || q[1] != 0x0D) return false;
        float* ped;
        float* car;
        std::memcpy(&ped, p + 2, 4);
        std::memcpy(&car, q + 2, 4);
        *ped = value;
        *car = value;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Ambient peds were invisible, only shadows (first ambient run, 2026-09-24):
// CPopulation creates them at clump alpha 0 and CPed::ProcessControl fades
// them in by 16 per frame through `call CVisibilityPlugins::SetClumpAlpha` at
// 0x5057EF -- which VC:MP NOPs (it writes 0x90909090 there;
// its players' alpha is its own). The call comes back, to a stub that
// forwards only for peds marked 0xFFFF at +0x36A (ebx = the ped there), so
// VC:MP's players keep theirs. Script peds are created at 255: no change.
void install_ped_fade_in() {
    static bool done = false;
    if (done) return;
    done = true;
    const uintptr_t at = 0x5057EF, set_alpha = 0x581500;
    const uint8_t nops[5] = {0x90, 0x90, 0x90, 0x90, 0x90};
    auto sa = reinterpret_cast<const uint8_t*>(set_alpha);
    if (std::memcmp(reinterpret_cast<const void*>(at), nops, 5) != 0 || sa[0] != 0x8B || sa[1] != 0x4C) {
        log(("ambient: ped fade-in site reads " + hex_bytes(at, 5) + ", not VC:MP's NOPs; left alone").c_str());
        return;
    }
    auto stub = alloc_code(32);
    if (!stub) return;
    uint8_t* p = stub;
    const uint8_t cmp[] = {0x66, 0x81, 0xBB, 0x6A, 0x03, 0x00, 0x00, 0xFF, 0xFF};   // cmp word [ebx+0x36A], 0xFFFF
    std::memcpy(p, cmp, sizeof cmp), p += sizeof cmp;
    *p++ = 0x75, *p++ = 5;                                                          // jne skip
    *p++ = 0xE9;                                                                    // jmp SetClumpAlpha (returns to the caller)
    int32_t rel = int32_t(set_alpha - uintptr_t(p + 4));
    std::memcpy(p, &rel, 4), p += 4;
    *p = 0xC3;                                                                      // skip: ret (cdecl, caller pops)
    uint8_t call[5] = {0xE8};
    rel = int32_t(uintptr_t(stub) - (at + 5));
    std::memcpy(call + 1, &rel, 4);
    write_code(at, call, 5);
    log("ambient: ped fade-in restored for marked peds (0x5057EF)");
}


// gta3.ini's number multipliers (CIniFile::LoadIniFile; PC default 0.6
// without the file): MaxNumberOfPedsInUse = 25 * m (40 * m indoors),
// MaxNumberOfCarsInUse = 12 * m, and GenerateOneRandomCar's random-car cap
// multiplies by CarNumberMultiplier. Each is written through the live
// instruction that reads it [disasm 1.0]: 0x53BE76 fld [PedNumberMultiplier],
// 0x53BE66/0x53BE70 mov esi,[MaxNumberOfPedsInUse/Interior], 0x426EB4 fmul
// [CarNumberMultiplier], 0x426EF7 cmp eax,[MaxNumberOfCarsInUse]. m <= 0 puts
// back the values read the first time. False if an instruction differs.
bool set_population_caps_guarded(float m) {   // plain frame for __try
    static bool saved = false;
    static float ped0, car0;
    static int32_t peds0, peds_in0, cars0;
    __try {
        auto at = [](uintptr_t a, uint8_t b0, uint8_t b1) -> void* {
            auto p = reinterpret_cast<const uint8_t*>(a);
            if (p[0] != b0 || p[1] != b1) RaiseException(0xE0000001, 0, 0, nullptr);
            void* v;
            std::memcpy(&v, p + 2, 4);
            return v;
        };
        auto ped_mult = static_cast<float*>(at(0x53BE76, 0xD9, 0x05));
        auto max_peds = static_cast<int32_t*>(at(0x53BE66, 0x8B, 0x35));
        auto max_peds_in = static_cast<int32_t*>(at(0x53BE70, 0x8B, 0x35));
        auto car_mult = static_cast<float*>(at(0x426EB4, 0xD8, 0x0D));
        auto max_cars = static_cast<int32_t*>(at(0x426EF7, 0x3B, 0x05));
        if (!saved) saved = true, ped0 = *ped_mult, car0 = *car_mult, peds0 = *max_peds, peds_in0 = *max_peds_in, cars0 = *max_cars;
        if (m <= 0) {
            *ped_mult = ped0, *car_mult = car0, *max_peds = peds0, *max_peds_in = peds_in0, *max_cars = cars0;
        } else {
            *ped_mult = m, *car_mult = m;
            *max_peds = int32_t(25.0f * m), *max_peds_in = int32_t(40.0f * m), *max_cars = int32_t(12.0f * m);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

extern bool coop_leader;
void set_generation(bool on);
bool want_generation();

void ambient_set(bool on, float mult = 0) {   // game thread (script data and frames share it)
    if (on) install_ambient_hooks(), install_ped_fade_in();
    {
        char text[128];
        std::snprintf(text, sizeof text, set_population_caps_guarded(on ? mult : 0)
                          ? "ambient: number multiplier %.2f (%d peds, %d cars)" : "ambient: population caps unknown (instruction bytes differ); left alone",
                      on && mult > 0 ? mult : 0.6f, int(25 * (on && mult > 0 ? mult : 0.6f)), int(12 * (on && mult > 0 ? mult : 0.6f)));
        log(text);
    }
    log(set_density_guarded(on ? 1.0f : 0.0f) ? (on ? "ambient: ped and car density multipliers set to 1.0"
                                                    : "ambient: ped and car density multipliers set to 0 again")
                                              : "ambient: density multipliers unknown (instruction bytes differ or unreadable); left alone");
    ambient_on = on;
    set_generation(want_generation());
    ambient_census();
}

// GTA's own generation (the two AMBIENT_SITES) runs in the leader's game
// (2026-09-29, design rule): the others see his traffic and peds through the
// server. A follower's generators run too while the police are on and the team
// is wanted: SP makes pursuit cars and foot cops only there, and only for its
// own player. Everything else a follower generates is deleted on sight
// (ambient_traffic_frame, ambient_peds_frame), so only the pursuit stays local.
// ambient_frame follows a change of leader or of the stars.
bool generating = false;

void set_generation(bool on) {
    generating = on;
    for (AmbientSite& s : AMBIENT_SITES) {
        auto p = reinterpret_cast<uint8_t*>(s.at);
        char text[192];
        // Known states: VC:MP's (C3 + disk bytes 1..), ours on (E9 to the stub), ours off (C3 + our jump's bytes 1..4).
        const bool vcmp_off = p[0] == 0xC3 && std::memcmp(p + 1, s.prologue + 1, s.len - 1) == 0;
        const bool disk = std::memcmp(p, s.prologue, s.len) == 0;
        uint8_t jump[5] = {0xE9};
        if (s.stub) {
            const int32_t rel = int32_t(uintptr_t(s.stub) - (s.at + 5));
            std::memcpy(jump + 1, &rel, 4);
        }
        const bool ours_on = s.stub && std::memcmp(p, jump, 5) == 0;
        const bool ours_off = s.stub && p[0] == 0xC3 && std::memcmp(p + 1, jump + 1, 4) == 0;
        if (!vcmp_off && !disk && !ours_on && !ours_off) {
            std::snprintf(text, sizeof text, "ambient: %s at 0x%X reads %s, unknown; left alone", s.name, unsigned(s.at),
                          hex_bytes(s.at, s.len).c_str());
        } else if (on ? ours_on : (vcmp_off || ours_off)) {
            std::snprintf(text, sizeof text, "ambient: %s already %s", s.name, on ? "on" : "off");
        } else if (on) {
            if (!s.stub) {
                uint8_t head[] = {0xF0, 0xFF, 0x05, 0, 0, 0, 0};   // lock inc [s.calls]
                const uint32_t a = uint32_t(uintptr_t(&s.calls));
                std::memcpy(head + 3, &a, 4);
                s.stub = make_entry_stub(head, sizeof head, s.at, s.prologue, s.len);
            }
            if (s.stub) write_entry_jump(s.at, s.stub, s.len);
            std::snprintf(text, sizeof text, "ambient: %s %s", s.name, s.stub ? "on, through a counting stub" : "not hooked: no memory");
        } else {
            const uint8_t ret = 0xC3;
            write_code(s.at, &ret, 1);
            std::snprintf(text, sizeof text, "ambient: %s stopped again (first byte 0xC3)", s.name);
        }
        log(text);
    }
}

// ---- M7 S2: traffic as server vehicles (protocol AMBIENT_CAR/_ACK) ----------
// A car GTA generated (+0x1D2 = 0, set by the vehicle hook) with a driver is
// offered to the server; on the ack the local car goes (DELETE_CAR; the game's
// ~CVehicle flags its driver for removal) and, if the server made a vehicle,
// that vehicle gets a random driver with CAR_WANDER_RANDOMLY once it streams
// in (+0x1D2 = its id). VC:MP's own enter/jack and unoccupied-car sync then
// apply. Everything goes through the game's command handlers: no CVehicle
// field offsets of ours. ponytail: only this client's game drives the car;
// other players see it moved by VC:MP's 0x34 sync but without a driver (puppet
// drivers are the next step).
struct ScmCode {
    uint8_t b[64] = {};
    size_t n = 2;
    explicit ScmCode(uint16_t op) { std::memcpy(b, &op, 2); }
    ScmCode& i(int32_t v) { b[n++] = 0x01, std::memcpy(b + n, &v, 4), n += 4; return *this; }
    ScmCode& f(float v) { b[n++] = 0x06, std::memcpy(b + n, &v, 4), n += 4; return *this; }
    ScmCode& out(uint16_t local) { b[n++] = 0x03, std::memcpy(b + n, &local, 2), n += 2; return *this; }
    ScmCode& g(uint16_t offset) { b[n++] = 0x02, std::memcpy(b + n, &offset, 2), n += 2; return *this; }   // global variable
    ScmCode& t(const char* label) { std::memcpy(b + n, label, 8), n += 8; return *this; }                // text label, 8 raw bytes
};

// Runs one command; outputs land in locals 0.. (script + 0x30), a condition's
// result in *cond. False if it faulted.
bool scm_run(const ScmCode& c, int32_t* outs = nullptr, int count = 0, bool* cond = nullptr) {
    uint8_t script[0x88] = {};
    if (!run_command(script, c.b)) return false;
    if (outs) std::memcpy(outs, script + 0x30, size_t(count) * 4);
    if (cond) *cond = script[0x79] != 0;
    return true;
}

int32_t player_char();
bool is_standin(int32_t car);
void release_standins();
void standins_frame();
bool coop_leader = false;   // from PED_TICK
int coop_leader_id = -1;    // the leader's VC:MP player id, from PED_TICK
int coop_my_id = -1;        // our own VC:MP player id, from PED_TICK
int32_t team_wanted = 0, team_max_wanted = 6;   // WANTED_LEVEL: the team's level and the script's maximum
bool police_on = false;                          // WANTED_LEVEL: GTA's own wanted system runs

bool want_generation() { return ambient_on && (coop_leader || (police_on && team_wanted > 0)); }
bool wanted_known = false, wanted_dirty = false; // a WANTED_LEVEL came / is still to be applied
int32_t player_ped_guarded(uint16_t id);

struct OfferedCar { DWORD sent; float speed; };
std::map<int32_t, OfferedCar> offered_cars;   // local handle -> when offered
struct AwaitedCar { int32_t id; float speed; DWORD until; };
std::vector<AwaitedCar> awaited_cars;         // server vehicles to seat a driver in
// The AI driver seated in each server vehicle. Jacking one under VC:MP left the
// old driver glued to the car (knocked-off animation, moving with it, run of
// 2026-09-24): once the player drives the car and the old driver is still
// around, WARP_CHAR_FROM_CAR_TO_COORD detaches him (SP: clears bInVehicle,
// m_pMyVehicle, sets PED_IDLE; removes the driver only if still pDriver).
std::map<int, int32_t> ambient_drivers;       // server vehicle id -> driver ped handle

// Script handles of the vehicle pool's live slots, with their +0x1D2 id.
uintptr_t vehicle_ptrs[128];   // the pool entries matching the handles of the last scan

void vehicle_handles_guarded(int32_t* handles, uint16_t* ids, int& count, int max) {   // plain frame for __try
    count = 0;
    __try {
        auto site = reinterpret_cast<const uint8_t*>(STORE_CAR_VEHICLE_POOL);
        if (site[0] != 0x8B || site[1] != 0x0D) return;
        uintptr_t holder;
        std::memcpy(&holder, site + 2, 4);
        auto pool = *reinterpret_cast<const uintptr_t**>(holder);
        auto flags = reinterpret_cast<const uint8_t*>(pool[1]);
        for (int32_t i = 0; i < int32_t(pool[2]) && count < max; ++i) {
            if (flags[i] & 0x80) continue;
            handles[count] = i << 8 | flags[i];
            vehicle_ptrs[count] = pool[0] + i * VEHICLE_ENTRY_SIZE;
            ids[count] = *reinterpret_cast<const uint16_t*>(pool[0] + i * VEHICLE_ENTRY_SIZE + VEHICLE_SERVER_ID_OFFSET);
            ++count;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        count = 0;
    }
}

// CEntity's position (matrix translation, +0x34; VC:MP does not move it).
// TheCamera.GenerationDistMultiplier, through GenerateOneRandomCar's own
// `fmul [imm32]` at 0x4270C7 (110 * it: REQUEST_ONSCREEN_DISTANCE). SP spawns
// traffic on screen at 100..120 times it and removes it beyond 120 times it
// (as in SP); with a fixed 120 our rule removed new cars at once
// (2026-09-25 run: "1 removed, 0 left"). 1 if unreadable.
float generation_dist_multiplier_guarded() {   // plain frame for __try
    __try {
        auto p = reinterpret_cast<const uint8_t*>(0x4270C7);
        if (p[0] != 0xD8 || p[1] != 0x0D) return 1.0f;
        const float* m;
        std::memcpy(&m, p + 2, 4);
        return *m > 0.1f && *m < 10.0f ? *m : 1.0f;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 1.0f;
    }
}

bool read_position_guarded(uintptr_t entity, float* xyz) {   // plain frame for __try
    __try {
        std::memcpy(xyz, reinterpret_cast<const void*>(entity + 0x34), 12);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void ambient_traffic_frame() {
    static DWORD next = 0;
    if (GetTickCount() < next) return;
    next = GetTickCount() + 250;
    int32_t handles[128];
    uint16_t ids[128];
    int count;
    vehicle_handles_guarded(handles, ids, count, 128);
    // Seat drivers in server cars that have streamed in.
    for (auto it = awaited_cars.begin(); it != awaited_cars.end();) {
        int k = 0;
        while (k < count && ids[k] != it->id) ++k;
        if (k == count) {
            if (GetTickCount() > it->until) {
                log(("ambient car: server vehicle " + std::to_string(it->id) + " never streamed in; no driver").c_str());
                it = awaited_cars.erase(it);
            } else {
                ++it;
            }
            continue;
        }
        const int32_t h = handles[k];
        int32_t ped = -1;
        const float cruise = std::clamp(it->speed, 10.0f, 25.0f);
        const bool ok = scm_run(ScmCode(0x0560).i(h).out(0), &ped, 1) &&        // CREATE_RANDOM_CHAR_AS_DRIVER
                        scm_run(ScmCode(0x020A).i(h).i(1)) &&                     // LOCK_CAR_DOORS unlocked (doors read as locked in the first S2 run)
                        scm_run(ScmCode(0x00A8).i(h)) &&                          // CAR_WANDER_RANDOMLY
                        scm_run(ScmCode(0x00AD).i(h).f(cruise)) &&                // SET_CAR_CRUISE_SPEED
                        scm_run(ScmCode(0x04BA).i(h).f(it->speed)) &&             // SET_CAR_FORWARD_SPEED
                        scm_run(ScmCode(0x01C2).i(ped));                          // MARK_CHAR_AS_NO_LONGER_NEEDED
        if (ok) ambient_drivers[it->id] = ped;
        static int logged = 0;
        if (logged < 100 && ++logged) {
            char text[160];
            std::snprintf(text, sizeof text, "ambient car: server vehicle %d (handle 0x%X) %s, driver 0x%X, cruise %.0f", it->id,
                          unsigned(h), ok ? "driving" : "FAULTED seating a driver", unsigned(ped), cruise);
            log(text);
        }
        it = awaited_cars.erase(it);
    }
    int32_t player = player_char();
    // Every second, the VC:MP vehicles single player would remove now (see
    // CCarCtrl::PossiblyRemoveVehicle): off screen beyond 40 u, or beyond 120 u,
    // 2D from this player. Server vehicles count as mission cars in GTA, which
    // never removes them itself; the server deletes an ambient one when every
    // nearby player lists it (AMBIENT_CAR_FAR).
    static DWORD next_far = 0;
    int32_t me[3];
    if (GetTickCount() >= next_far && player != -1 && scm_run(ScmCode(0x00A0).i(player).out(0).out(1).out(2), me, 3)) {
        next_far = GetTickCount() + 1000;
        float mp[3];
        std::memcpy(mp, me, 12);
        std::string far_ids(1, '\0');
        int n = 0;
        const float onscreen_range = 120.0f * generation_dist_multiplier_guarded();
        static bool logged_range = false;
        if (!logged_range) {
            logged_range = true;
            char text[96];
            std::snprintf(text, sizeof text, "ambient cars: removed like SP beyond 40 u off screen, %.0f u on screen", onscreen_range);
            log(text);
        }
        for (int k = 0; k < count && n < 255; ++k) {
            if (ids[k] == 0 || ids[k] > 1000) continue;
            float vp[3];
            if (!read_position_guarded(vehicle_ptrs[k], vp)) continue;
            const float d = std::hypot(vp[0] - mp[0], vp[1] - mp[1]);
            bool on_screen = true;
            if (d <= 40.0f || (d <= onscreen_range && (!scm_run(ScmCode(0x02CA).i(handles[k]), nullptr, 0, &on_screen) || on_screen))) continue;   // IS_CAR_ON_SCREEN
            far_ids.append(reinterpret_cast<const char*>(&ids[k]), 2);
            ++n;
        }
        far_ids[0] = char(n);
        send_message(coop_protocol::AMBIENT_CAR_FAR, far_ids);
    }
    // Detach the old driver of the ambient car the player now drives.
    for (auto it = ambient_drivers.begin(); it != ambient_drivers.end();) {
        int k = 0;
        while (k < count && ids[k] != it->first) ++k;
        bool alive = false;
        if (!scm_run(ScmCode(0x056D).i(it->second), nullptr, 0, &alive) || !alive) {   // DOES_CHAR_EXIST
            it = ambient_drivers.erase(it);
            continue;
        }
        int32_t driver = -1, pos[3] = {};
        if (k == count || !scm_run(ScmCode(0x046C).i(handles[k]).out(0), &driver, 1) || driver != player || player == -1) {
            ++it;
            continue;
        }
        scm_run(ScmCode(0x00AA).i(handles[k]).out(0).out(1).out(2), pos, 3);
        float p[3];
        std::memcpy(p, pos, sizeof p);
        const bool ok = scm_run(ScmCode(0x0362).i(it->second).f(p[0] + 2.5f).f(p[1]).f(-100.0f));   // WARP_CHAR_FROM_CAR_TO_COORD, ground z
        char text[128];
        std::snprintf(text, sizeof text, "ambient car: player drives server vehicle %d; old driver 0x%X %s", it->first,
                      unsigned(it->second), ok ? "detached" : "detach FAULTED");
        log(text);
        it = ambient_drivers.erase(it);
    }
    // Offer new GTA cars with a driver (not the player's), one per tick; only the
    // leader's game offers. A follower generates only for a pursuit (set_generation)
    // and deletes its other new cars at once.
    // Police, ambulances and fire trucks are not offered (docs/TRAFFIC_RESEARCH.md
    // §4.5): as server cars they lost their chase, crew and siren. They stay SP's,
    // local to each game: each game's pursuit chases its own player. Patrols (a
    // police car below 2 stars: SP makes pursuit cars from 2) are deleted once off
    // screen (2026-09-29, design rule: patrolling cop cars come back later).
    static const std::set<int32_t> LOCAL_ONLY = {137, 146, 156, 157, 160, 162, 163, 220, 236};   // FIRETRUK, AMBULAN, POLICE, ENFORCER, PREDATOR, RHINO, BARRACKS, FBIRANCH, VICECHEE
    for (auto it = offered_cars.begin(); it != offered_cars.end();)   // no ack in 5 s: may be offered again
        it = GetTickCount() - it->second.sent > 5000 ? offered_cars.erase(it) : std::next(it);
    int32_t my_bits[3] = {};
    const bool located = coop_leader && player != -1 && scm_run(ScmCode(0x00A0).i(player).out(0).out(1).out(2), my_bits, 3);   // GET_CHAR_COORDINATES
    float my_pos[3];
    std::memcpy(my_pos, my_bits, 12);
    for (int k = 0; k < count; ++k) {
        if (ids[k] != 0 || offered_cars.count(handles[k]) || is_standin(handles[k])) continue;
        const int32_t h = handles[k];
        int32_t driver = -1, model = 0, c[2] = {}, speed_bits = 0, heading_bits = 0, pos[3] = {};
        if (!scm_run(ScmCode(0x046C).i(h).out(0), &driver, 1) || driver == -1 || driver == player) continue;   // GET_DRIVER_OF_CAR
        if (!scm_run(ScmCode(0x0441).i(h).out(0), &model, 1)) continue;                             // GET_CAR_MODEL
        if (LOCAL_ONLY.count(model)) {
            bool on_screen = true;   // a pursuit car in view when the stars drop drives off, as in SP
            if (model != 137 && model != 146 && team_wanted < 2 && scm_run(ScmCode(0x02CA).i(h), nullptr, 0, &on_screen) && !on_screen &&   // IS_CAR_ON_SCREEN
                scm_run(ScmCode(0x00A6).i(h))) {   // DELETE_CAR: a patrol
                static int logged = 0;
                if (logged < 20 && ++logged) log(("ambient car: police patrol (model " + std::to_string(model) + ") removed").c_str());
            }
            continue;
        }
        if (!coop_leader) {
            // ponytail: GTA refills its car budget each frame, so a follower churns
            // through create/delete while wanted; cap generation instead if it costs frames.
            if (generating && scm_run(ScmCode(0x00A6).i(h))) {   // DELETE_CAR: the leader's traffic is the server's
                static int logged = 0;
                if (logged < 10 && ++logged) log(("ambient car: follower's own traffic (model " + std::to_string(model) + ") deleted").c_str());
            }
            continue;
        }
        if (!scm_run(ScmCode(0x00AA).i(h).out(0).out(1).out(2), pos, 3) ||                          // GET_CAR_COORDINATES
            !scm_run(ScmCode(0x0174).i(h).out(0), &heading_bits, 1) ||                              // GET_CAR_HEADING
            !scm_run(ScmCode(0x03F3).i(h).out(0).out(1), c, 2) ||                                   // GET_CAR_COLOURS
            !scm_run(ScmCode(0x02E3).i(h).out(0), &speed_bits, 1))                                  // GET_CAR_SPEED
            continue;
        float at[3];
        std::memcpy(at, pos, 12);
        if (located && std::hypot(at[0] - my_pos[0], at[1] - my_pos[1]) < 15.0f) continue;   // the player may be getting in
        float speed;
        std::memcpy(&speed, &speed_bits, 4);
        std::string msg(32, '\0');
        const uint32_t key = uint32_t(h);
        std::memcpy(msg.data(), &key, 4), std::memcpy(msg.data() + 4, &model, 4);
        std::memcpy(msg.data() + 8, pos, 12), std::memcpy(msg.data() + 20, &heading_bits, 4);
        std::memcpy(msg.data() + 24, c, 8);
        send_message(coop_protocol::AMBIENT_CAR, msg);
        offered_cars[h] = {GetTickCount(), speed};
        break;
    }
}

// Takes the AI driver out of server vehicle `id` (AMBIENT_EJECT, or the player
// drives it). True if a driver was known.
int32_t vehicle_by_server_id_guarded(int32_t server_handle);

bool net_id_guarded(uintptr_t ped, uint16_t& id) {   // plain frame for __try
    __try {
        id = *reinterpret_cast<const uint16_t*>(ped + 0x36A);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// A jack of a server vehicle that one of our script peds drives (2026-09-28,
// MALL SHOOTOUT: the fleeing target's bike). VC:MP seats the jacker but leaves
// the ped in the seat on every client; he vanished for the jacker and stayed
// on the bike, out of reach, for the other player. Every client puts him out
// beside the car, where his AI carries on.
bool eject_script_driver(int id) {
    const int32_t car = vehicle_by_server_id_guarded(VEHICLE_HANDLE_BASE + id);
    int32_t driver = -1;
    uint16_t net = 0;
    const uintptr_t ped = car >= 0 && scm_run(ScmCode(0x046C).i(car).out(0), &driver, 1) && driver != -1 ? ped_pointer_guarded(driver) : 0;   // GET_DRIVER_OF_CAR
    if (!ped || !net_id_guarded(ped, net) || net != 0xFFFF) {   // no car here, nobody driving, or a player: VC:MP's own jack
        static int logged = 0;   // measurement: MALL SHOOTOUT's jack logged nothing (2026-09-28)
        if (logged < 20 && ++logged) {
            char text[128];
            std::snprintf(text, sizeof text, "jack: server vehicle %d: %s", id,
                          car < 0 ? "not here" : driver == -1 ? "no driver" : !ped ? "driver unreadable" : "driven by a player");
            log(text);
        }
        return false;
    }
    int32_t pos[3] = {};
    scm_run(ScmCode(0x00AA).i(car).out(0).out(1).out(2), pos, 3);   // GET_CAR_COORDINATES
    float p[3];
    std::memcpy(p, pos, sizeof p);
    const bool ok = scm_run(ScmCode(0x0362).i(driver).f(p[0] + 2.0f).f(p[1]).f(-100.0f));   // WARP_CHAR_FROM_CAR_TO_COORD
    char text[112];
    std::snprintf(text, sizeof text, "jack: script ped 0x%X put out of server vehicle %d %s", unsigned(driver), id, ok ? "" : "FAULTED");
    log(text);
    return true;
}

bool eject_ambient_driver(int id, const char* why) {
    auto it = ambient_drivers.find(id);
    if (it == ambient_drivers.end()) return eject_script_driver(id);
    int32_t handles[128];
    uint16_t ids[128];
    int count;
    vehicle_handles_guarded(handles, ids, count, 128);
    int k = 0;
    while (k < count && ids[k] != id) ++k;
    int32_t pos[3] = {};
    bool alive = false;
    bool ok = false;
    if (k < count && scm_run(ScmCode(0x056D).i(it->second), nullptr, 0, &alive) && alive) {   // DOES_CHAR_EXIST
        scm_run(ScmCode(0x00AA).i(handles[k]).out(0).out(1).out(2), pos, 3);
        float p[3];
        std::memcpy(p, pos, sizeof p);
        ok = scm_run(ScmCode(0x0362).i(it->second).f(p[0] + 2.5f).f(p[1]).f(-100.0f));   // WARP_CHAR_FROM_CAR_TO_COORD
    }
    char text[128];
    std::snprintf(text, sizeof text, "ambient car: %s server vehicle %d; old driver 0x%X %s", why, id, unsigned(it->second),
                  ok ? "detached" : alive ? "detach FAULTED" : "gone");
    log(text);
    ambient_drivers.erase(it);
    return true;
}

void on_ambient_car_ack(const uint8_t* p, size_t n) {
    if (n < 8) return;
    int32_t h, id;
    std::memcpy(&h, p, 4), std::memcpy(&id, p + 4, 4);
    auto it = offered_cars.find(h);
    const float speed = it != offered_cars.end() ? it->second.speed : 12.0f;
    if (it != offered_cars.end()) offered_cars.erase(it);
    const int32_t player = player_char();
    // The local car goes either way -- unless the player got into it meanwhile, in
    // any seat (DELETE_CAR would take a passenger player with it).
    bool inside = false;
    const bool player_in = player != -1 && scm_run(ScmCode(0x00DB).i(player).i(h), nullptr, 0, &inside) && inside;   // IS_CHAR_IN_CAR
    const bool deleted = !player_in && scm_run(ScmCode(0x00A6).i(h));   // DELETE_CAR
    if (id >= 0 && deleted) awaited_cars.push_back({id, speed, GetTickCount() + 5000});
    static int logged = 0;
    if (logged < 100 && ++logged) {
        char text[128];
        std::snprintf(text, sizeof text, "ambient car: local 0x%X -> %s%d, local car %s", unsigned(h), id >= 0 ? "server vehicle " : "refused ",
                      id, player_in ? "kept (player inside)" : deleted ? "deleted" : "delete FAULTED");
        log(text);
    }
}

void ambient_peds_frame();

// The census says the frame rate and how much of it our ambient code takes
// (2026-09-26: FPS fell after LAWYER4 released its rioters; the profiler and the
// open counter that named VC:MP's file opens as the cause are gone).
LARGE_INTEGER ambient_cost = {}, perf_freq = {};
LONG frames_counted = 0;

void ambient_frame() {   // every frame; the census every 5 s
    ++frames_counted;
    if (ambient_on && generating != want_generation()) set_generation(want_generation());
    if (ambient_on) {
        LARGE_INTEGER a, b;
        QueryPerformanceCounter(&a);
        ambient_traffic_frame(), ambient_peds_frame();
        QueryPerformanceCounter(&b);
        ambient_cost.QuadPart += b.QuadPart - a.QuadPart;
    }
    static DWORD next = 0, last = 0;
    if (GetTickCount() < next) return;
    const DWORD now = GetTickCount();
    next = now + 5000;
    if (ambient_on) ambient_census();
    if (!perf_freq.QuadPart) QueryPerformanceFrequency(&perf_freq);
    // With ambient off, only a slow period is logged: the Riot lag came without
    // ambient too (2026-09-28).
    if (last && now > last && (ambient_on || frames_counted * 1000.0 / (now - last) < 20.0)) {
        char text[128];
        std::snprintf(text, sizeof text, "ambient frame cost: %.1f fps, our ambient code %.2f ms per frame",
                      frames_counted * 1000.0 / (now - last), frames_counted ? ambient_cost.QuadPart * 1000.0 / perf_freq.QuadPart / frames_counted : 0.0);
        log(text);
        send_message(coop_protocol::AMBIENT_CENSUS, text);
    }
    last = now, frames_counted = 0, ambient_cost.QuadPart = 0;
}

// ---- radio songs (RADIO_CLOCK) ---------------------------------------------------
// cMusicManager::GetTrackStartPos (0x5FA3F0) starts a station at its stored
// position plus the time since it was stored (capped at 270 s), modulo its
// length. Every 2 s each station we are not playing is stored at (server clock +
// station offset) % length, so it starts at the same song and second on every
// client (2026-09-28, user: "the same song for everyone"). A playing station runs
// on in real time. Every address and displacement is read from the instructions:
// the music manager (0x5F968C mov ecx, imm), the timer (0x5FA405 mov ebx, [imm]),
// the entry fields (0x5FA43C length, 0x5FA42C position, 0x5FA415 stamp; 12 bytes
// per station) and the playing track (0x5FA765 cmp [ebx+disp], 0x4C9).
uint32_t radio_clock = 0;   // server ms at radio_clock_tick
DWORD radio_clock_tick = 0;

int radio_align_guarded(uint32_t shared_ms) {   // plain frame for __try; stations placed, -1 if the code differs
    __try {
        auto inst = reinterpret_cast<const uint8_t*>(0x5F968C), timer = reinterpret_cast<const uint8_t*>(0x5FA405),
             len = reinterpret_cast<const uint8_t*>(0x5FA43C), pos = reinterpret_cast<const uint8_t*>(0x5FA42C),
             stamp = reinterpret_cast<const uint8_t*>(0x5FA415), playing = reinterpret_cast<const uint8_t*>(0x5FA765);
        if (inst[0] != 0xB9 || timer[0] != 0x8B || timer[1] != 0x1D || len[0] != 0x8B || len[1] != 0x5C || len[2] != 0x11 ||
            pos[0] != 0x8B || pos[1] != 0x44 || pos[2] != 0x11 || stamp[0] != 0x8B || stamp[1] != 0x44 || stamp[2] != 0x11 ||
            playing[0] != 0x81 || playing[1] != 0xBB)
            return -1;
        uint32_t mm, now_at, playing_off;
        std::memcpy(&mm, inst + 1, 4), std::memcpy(&now_at, timer + 2, 4), std::memcpy(&playing_off, playing + 2, 4);
        auto m = reinterpret_cast<uint8_t*>(uintptr_t(mm));
        if (!m[0]) return 0;   // not initialised
        const uint32_t now = *reinterpret_cast<const uint32_t*>(uintptr_t(now_at));
        const uint32_t current = *reinterpret_cast<const uint32_t*>(m + playing_off);
        int placed = 0;
        for (uint32_t t = 0; t < 10; ++t) {   // GetTrackStartPos serves tracks 0..9
            if (t == current) continue;
            const uint32_t length = *reinterpret_cast<const uint32_t*>(m + t * 12 + len[3]);
            if (!length) continue;
            *reinterpret_cast<uint32_t*>(m + t * 12 + pos[3]) = uint32_t((uint64_t(shared_ms) + t * 1234567ull) % length);
            *reinterpret_cast<uint32_t*>(m + t * 12 + stamp[3]) = now;
            ++placed;
        }
        return placed;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

void radio_frame() {
    static DWORD next = 0;
    if (!radio_clock_tick || GetTickCount() < next) return;
    next = GetTickCount() + 2000;
    const int placed = radio_align_guarded(radio_clock + (GetTickCount() - radio_clock_tick));
    static int logged = 0;
    if (logged < 3 && ++logged) {
        char text[96];
        std::snprintf(text, sizeof text, "radio: %d stations placed on the server clock%s", placed, placed < 0 ? " (unexpected code, off)" : "");
        log(text);
    }
    if (placed < 0) radio_clock_tick = 0;
}

// ---- garages (GARAGES) ---------------------------------------------------------
// The server owns the garage states (docs/GARAGES_RESEARCH.md); this game only
// defines each garage once (SET_GARAGE: type 5 runs its own Pay'n'Spray, 19
// only moves the door) and opens or closes the door when told. 1.0's
// CGarages::AddOne writes slot NumGarages without a bound: never past 32.
struct GarageRec { int32_t handle; float c[8]; uint8_t type, flags; };
struct LocalGarage { float c[8]; int32_t local; uint8_t type; bool rotating, no_camera, open; int32_t handle; };
std::vector<GarageRec> garage_queue;   // from the message handler, applied in coop_frame
std::vector<LocalGarage> local_garages;

// CGarages::NumGarages as AddOne reads it: `mov edx, [imm]` at 0x4341ED.
int num_garages_guarded() {   // plain frame for __try; -1 if the code differs
    __try {
        auto a = reinterpret_cast<const uint8_t*>(0x4341ED);
        if (a[0] != 0x8B || a[1] != 0x15) return -1;
        uint32_t at;
        std::memcpy(&at, a + 2, 4);
        return *reinterpret_cast<const int32_t*>(uintptr_t(at));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

void on_garages(const uint8_t* p, uint32_t n) {
    if (n < 1 || n != 1 + p[0] * 38u) {   // i32 handle, 8 f32, u8 type, u8 flags
        static bool said = false;
        if (!said && (said = true)) log("garages: a GARAGES message of unexpected size, ignored");
        return;
    }
    for (int i = 0; i < p[0]; ++i) {
        const uint8_t* s = p + 1 + i * 38;
        GarageRec r;
        std::memcpy(&r.handle, s, 4), std::memcpy(r.c, s + 4, 32);
        r.type = s[36], r.flags = s[37];
        garage_queue.push_back(r);
    }
}

int ped_command(uint16_t opcode, int32_t handle, const int32_t* args, int nargs, int32_t* out, int outs);

// Whether the last garage message is GA_2, the respray's "$100" one, as the
// charge branch writes it: 0x4315BF `mov edi, MessageIDString`, 0x4315C4
// `mov esi, "GA_2"`, right after the money is taken (0x4315AE).
int respray_charged_guarded() {   // plain frame for __try; -1 if the code differs
    __try {
        auto a = reinterpret_cast<const uint8_t*>(0x4315BF);
        if (a[0] != 0xBF || a[5] != 0xBE) return -1;
        uint32_t message, ga2;
        std::memcpy(&message, a + 1, 4), std::memcpy(&ga2, a + 6, 4);
        return std::strncmp(reinterpret_cast<const char*>(uintptr_t(message)), reinterpret_cast<const char*>(uintptr_t(ga2)), 8) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

// A passenger's Pay'n'Spray asks for the driver's money (DRIVER_MONEY): the
// respray's "enough money?" check, 0x430D0B `cmp dword ptr [eax*8 + money], 100`
// (eax = PlayerInFocus * 0x2E, 0 here; VC:MP relocates the displacement to its
// own money word), reads `driver_money` while we ride. Its displacement is put
// back as found when we do not. 2026-09-29: with the driver refused for want of
// money, the passenger's game resprayed.
int32_t driver_money = 0;
DWORD driver_money_at = 0;

bool respray_money_patch_guarded(bool on) {   // plain frame for __try; false if the code differs
    static uint32_t found = 0;   // the displacement before we changed it
    static bool patched = false;
    __try {
        auto a = reinterpret_cast<uint8_t*>(0x430D0B);
        if (a[0] != 0x83 || a[1] != 0x3C || a[2] != 0xC5 || a[7] != 0x64) return false;
        if (on == patched) return true;
        uint32_t disp = on ? uint32_t(reinterpret_cast<uintptr_t>(&driver_money)) : found;
        if (on) std::memcpy(&found, a + 3, 4);
        write_code(uintptr_t(a + 3), reinterpret_cast<const uint8_t*>(&disp), 4);
        patched = on;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The respray's CWanted::Suspend (inlined at 0x43110B) keeps the old level as a
// minimum that flashes on the HUD; CWanted::Update drops it 20 s after
// m_nLastTimeSuspended, which under VC:MP never happened (2026-09-29, measured:
// the stars flashed on). The displacements are the Suspend's own: 0x431110
// `mov eax,[eax+m_pWanted]`, 0x431151 `mov [ecx+m_nMinChaos],eax`, 0x43116D
// `mov [esi+m_nMinWantedLevel],eax`, 0x431170 `mov edi,[CTimer time]` and
// 0x431181 `mov [eax+m_nLastTimeSuspended],edi`.
// `level` > 0 sets the flashing minimum (RESPRAY_STARS, the whole team) and the
// suspend time, as the Suspend does, so Update keeps it for 20 s on every game;
// 0 drops it.
bool set_suspended_wanted_guarded(uintptr_t ped, int32_t level) {   // plain frame for __try
    __try {
        auto w = reinterpret_cast<const uint8_t*>(0x431110), c = reinterpret_cast<const uint8_t*>(0x431151),
             m = reinterpret_cast<const uint8_t*>(0x43116D), t = reinterpret_cast<const uint8_t*>(0x431170),
             s = reinterpret_cast<const uint8_t*>(0x431181);
        if (w[0] != 0x8B || w[1] != 0x80 || c[0] != 0x89 || c[1] != 0x41 || m[0] != 0x89 || m[1] != 0x46 || t[0] != 0x8B ||
            t[1] != 0x3D || s[0] != 0x89 || s[1] != 0x78)
            return false;
        uint32_t wanted_off, timer;
        std::memcpy(&wanted_off, w + 2, 4), std::memcpy(&timer, t + 2, 4);
        const uintptr_t wanted = *reinterpret_cast<const uint32_t*>(ped + wanted_off);
        if (!wanted) return false;
        if (!level) *reinterpret_cast<int32_t*>(wanted + c[2]) = 0;
        else *reinterpret_cast<uint32_t*>(wanted + s[2]) = *reinterpret_cast<const uint32_t*>(uintptr_t(timer));
        *reinterpret_cast<int32_t*>(wanted + m[2]) = level;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Our Pay'n'Spray resprayed our car (HAS_RESPRAY_HAPPENED reads and clears the
// flag): the server charges, clears the team's stars and recolours the car
// for everyone; here the money and stars come back from VC:MP (2026-09-29:
// the stars only flashed, and only for the one who resprayed).
// A passenger's game runs the respray as well (it closes the door there too),
// deciding on the driver's money; only the driver's report counts on the server.
int32_t respray_stars = -1;    // RESPRAY_STARS from the server, applied in poll_resprays
DWORD unsuspend_at = 0;

void poll_resprays() {
    static DWORD next = 0;
    if (GetTickCount() < next) return;
    next = GetTickCount() + 250;
    const int32_t me = player_char();
    if (respray_stars > 0) {
        const bool ok = set_suspended_wanted_guarded(ped_pointer_guarded(me), respray_stars);
        char text[80];
        std::snprintf(text, sizeof text, "garages: team respray, %d stars flash for 20 s%s", respray_stars, ok ? "" : " (failed)");
        log(text);
        respray_stars = -1, unsuspend_at = GetTickCount() + 20000;
    }
    int32_t car = -1, driver = -1;
    if (ped_command(0x03C0, me, nullptr, 0, &car, 1) < 0) car = -1;   // STORE_CAR_CHAR_IS_IN_NO_SAVE
    if (car > 0) scm_run(ScmCode(0x046C).i(car).out(0), &driver, 1);   // GET_DRIVER_OF_CAR
    const bool passenger = car > 0 && driver != me && GetTickCount() - driver_money_at < 2000;
    static int said = 0;
    if (!respray_money_patch_guarded(passenger) && said < 1 && ++said) log("garages: unexpected code at 0x430D0B, passengers check their own money");
    if (unsuspend_at && GetTickCount() >= unsuspend_at) {
        unsuspend_at = 0;
        const bool ok = set_suspended_wanted_guarded(ped_pointer_guarded(me), 0);
        log(ok ? "garages: the respray's flashing stars cleared (20 s)" : "garages: the respray's flashing stars could not be cleared");
    }
    for (const LocalGarage& g : local_garages) {
        bool done = false;
        if (g.type != 5 || !scm_run(ScmCode(0x0329).i(g.local), nullptr, 0, &done) || !done) continue;
        unsuspend_at = GetTickCount() + 20000;
        // STORE_CAR_CHAR_IS_IN_NO_SAVE (00D9 would make the car a mission car), then
        // GET_CAR_COLOURS. 2026-09-29's run got no colours through 00D9.
        int32_t colours[2] = {-1, -1};
        const int got = car;
        const bool read = car > 0 && scm_run(ScmCode(0x03F3).i(car).out(0).out(1), colours, 2);
        const int charged = respray_charged_guarded();
        std::string msg(reinterpret_cast<const char*>(&g.handle), 4);
        msg += char(charged == 1);
        msg.append(reinterpret_cast<const char*>(colours), 8);
        send_message(coop_protocol::GARAGE_EVENT, msg);
        char text[160];
        std::snprintf(text, sizeof text, "garages: respray in local %d (server %d), charged %d, colours %d %d (player 0x%X, car 0x%X, %d, read %d)",
                      g.local, g.handle, charged, colours[0], colours[1], unsigned(me), unsigned(car), got, int(read));
        log(text);
    }
}

void garages_frame() {
    poll_resprays();
    if (garage_queue.empty()) return;
    int count = num_garages_guarded();
    static int logged = 0;
    auto say = [&](const char* text) { if (logged < 60 && ++logged) log(text); };
    if (count < 0) {
        say("garages: unexpected code at 0x4341ED, garages off");
        garage_queue.clear();
        return;
    }
    if (count < int(local_garages.size())) {   // the game reset its garages (CGarages::Init)
        say("garages: the game cleared its garages; defining them again");
        local_garages.clear();
    }
    for (const GarageRec& r : garage_queue) {
        auto g = std::find_if(local_garages.begin(), local_garages.end(),
                              [&](const LocalGarage& l) { return std::memcmp(l.c, r.c, sizeof l.c) == 0; });
        char text[128];
        if (g == local_garages.end()) {
            if (count >= 32) {
                say("garages: 32 already, one not defined");
                continue;
            }
            ScmCode c(0x0219);
            for (float f : r.c) c.f(f);
            c.i(r.type).out(0);
            int32_t local = -1;
            if (!scm_run(c, &local, 1) || local < 0 || local >= 32) {
                std::snprintf(text, sizeof text, "garages: SET_GARAGE for server garage %d failed", r.handle);
                say(text);
                continue;
            }
            ++count;
            local_garages.push_back({{}, local, r.type, false, false, false, r.handle});
            g = local_garages.end() - 1;
            std::memcpy(g->c, r.c, sizeof g->c);
            std::snprintf(text, sizeof text, "garages: server garage %d is local %d, type %d, at %.0f %.0f", r.handle, local, r.type, r.c[0], r.c[1]);
            say(text);
        }
        g->handle = r.handle;   // a restarted story gives the same garage a new handle
        if ((r.flags & 1) && !g->rotating) g->rotating = scm_run(ScmCode(0x03BB).i(g->local));   // SET_ROTATING_GARAGE_DOOR
        if ((r.flags & 2) && !g->no_camera) g->no_camera = scm_run(ScmCode(0x03DA).i(g->local));  // NO_SPECIAL_CAMERA_FOR_THIS_GARAGE
        const bool open = r.flags & 4;
        if (g->type != 5 && open != g->open) {   // a Pay'n'Spray runs its own door
            scm_run(ScmCode(open ? 0x0360 : 0x0361).i(g->local));   // OPEN_GARAGE / CLOSE_GARAGE
            g->open = open;
            std::snprintf(text, sizeof text, "garages: local %d door %s", g->local, open ? "opens" : "closes");
            say(text);
        }
    }
    garage_queue.clear();
}

// Cars our peds drive made no engine sound (2026-09-28). The engine sounds of a
// car the local player does not drive (0x5F20B0; also 0x5EFA00) return at once
// unless bEngineOn is set: `mov al,[reg+0x1F9]; shr al,4; and al,1` at 0x5F2121
// (esi) and 0x5EFA26 (ecx). VC:MP's cars have it clear and VC:MP clears it again
// every frame (setting it per frame was undone each time, measured), while an AI
// driver drives without. Both reads now go through a stub that also reports the
// engine on when the driver (GET_DRIVER_OF_CAR's displacement, 0x60744A) is one
// of our peds (+0x36A 0xFFFF). The flag byte and bit come from the instructions.
bool patch_engine_read(uintptr_t site, uint8_t reg, uint32_t driver_off) {
    auto s = reinterpret_cast<const uint8_t*>(site);
    if (s[0] != 0x8A || s[1] != uint8_t(0x80 | reg) || s[6] != 0xC0 || s[7] != 0xE8 || s[9] != 0x24 || s[10] != 0x01) return false;
    uint32_t flags_off;
    std::memcpy(&flags_off, s + 2, 4);
    const uint8_t bit = uint8_t(1u << s[8]);
    auto stub = alloc_code(64);
    if (!stub) return false;
    uint8_t* p = stub;
    *p++ = 0x8A, *p++ = uint8_t(0x80 | reg), std::memcpy(p, &flags_off, 4), p += 4;    // mov al,[reg+flags]
    *p++ = 0x52;                                                                      // push edx
    *p++ = 0x8B, *p++ = uint8_t(0x90 | reg), std::memcpy(p, &driver_off, 4), p += 4;  // mov edx,[reg+driver]
    *p++ = 0x85, *p++ = 0xD2;                                                         // test edx,edx
    *p++ = 0x74, *p++ = 0x0D;                                                         // jz pop
    const uint8_t cmp[] = {0x66, 0x81, 0xBA, 0x6A, 0x03, 0x00, 0x00, 0xFF, 0xFF};    // cmp word [edx+0x36A],0xFFFF
    std::memcpy(p, cmp, sizeof cmp), p += sizeof cmp;
    *p++ = 0x75, *p++ = 0x02;                                                         // jne pop
    *p++ = 0x0C, *p++ = bit;                                                          // or al,bit
    *p++ = 0x5A;                                                                      // pop: pop edx
    *p++ = 0xE9;                                                                      // jmp back after the 6-byte mov
    const int32_t back = int32_t(site + 6 - uintptr_t(p + 4));
    std::memcpy(p, &back, 4);
    uint8_t jump[6] = {0xE9, 0, 0, 0, 0, 0x90};
    const int32_t to = int32_t(uintptr_t(stub) - (site + 5));
    std::memcpy(jump + 1, &to, 4);
    write_code(site, jump, sizeof jump);
    return true;
}

void install_engine_sound_patch() {
    auto driver_at = reinterpret_cast<const uint8_t*>(0x60744A);   // GET_DRIVER_OF_CAR: mov eax,[eax+pDriver]
    if (driver_at[0] != 0x8B || driver_at[1] != 0x80) {
        log("engines: unexpected bytes at GET_DRIVER_OF_CAR; engine sound left alone");
        return;
    }
    uint32_t driver_off;
    std::memcpy(&driver_off, driver_at + 2, 4);
    const bool a = patch_engine_read(0x5F2121, 6, driver_off), b = patch_engine_read(0x5EFA26, 1, driver_off);   // esi, ecx
    log(("engines: sound for cars our peds drive " + std::string(a && b ? "on (both reads)" : a || b ? "on (one read only)" : "NOT patched (unexpected bytes)")).c_str());
}

// ---- dangling vehicle anims (docs/CRASHES_RESEARCH.md §2) ----------------------
// The 0x655835 (2026-09-29) and 0x582728 (2026-09-26) crashes: one model's
// material array had slot 7 (+0x1C) = -1000.0, a CAnimBlendAssociation's
// blendDelta. The only stored association pointer in a ped is m_pVehicleAnim;
// the game and VC:MP write `m_pVehicleAnim->blendDelta = -1000` in ten places,
// while associations die (respawn, skin change, blend-out) without that
// pointer being cleared. The association's destructor (scalar path, 0x401B31
// `mov dword [esi], vtable`) now clears every ped's m_pVehicleAnim that
// points to the dying one; the ten writers all check for NULL. The field's
// displacement is WARP_CHAR_FROM_CAR_TO_COORD's (0x45D90A `mov eax,[esi+disp]`,
// then `test eax,eax; je; mov dword [eax+0x1C], -1000.0`).
uint32_t vehicle_anim_off = 0;
volatile LONG vehicle_anims_cleared = 0;
LONG vehicle_anims_logged = 0;
struct AnimClear { int32_t handle; uint16_t net_id; };
AnimClear anim_clears[8];   // the first few, for the log

extern "C" void __cdecl clear_vehicle_anim_refs(uintptr_t assoc) {   // plain frame for __try; esi = the dying association
    __try {
        PedPool pp;
        if (!vehicle_anim_off || !ped_pool(pp)) return;
        auto flags = pp.flags;
        for (int32_t i = 0; i < pp.count; ++i) {
            if (flags[i] & 0x80) continue;
            const uintptr_t ped = pp.entries + i * pp.size;
            auto anim = reinterpret_cast<uint32_t*>(ped + vehicle_anim_off);
            if (*anim != uint32_t(assoc)) continue;
            *anim = 0;
            const LONG n = InterlockedIncrement(&vehicle_anims_cleared);
            if (n <= 8) anim_clears[n - 1] = {i << 8 | flags[i], *reinterpret_cast<const uint16_t*>(ped + 0x36A)};
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void install_vehicle_anim_guard() {
    auto disp = reinterpret_cast<const uint8_t*>(0x45D90A);
    if (disp[0] != 0x8B || disp[1] != 0x86 || disp[6] != 0x85 || disp[7] != 0xC0 || disp[10] != 0xC7 || disp[11] != 0x40 || disp[12] != 0x1C) {
        log("anim guard: unexpected bytes at 0x45D90A; dangling vehicle anims not cleared");
        return;
    }
    std::memcpy(&vehicle_anim_off, disp + 2, 4);
    const uintptr_t at = 0x401B31;
    const uint8_t prologue[6] = {0xC7, 0x06, 0x8C, 0x30, 0x68, 0x00};   // mov dword [esi], CAnimBlendAssociation vtable
    if (std::memcmp(reinterpret_cast<const void*>(at), prologue, sizeof prologue) != 0) {
        log(("anim guard: CAnimBlendAssociation's destructor reads " + hex_bytes(at, 6) + "; not hooked").c_str());
        return;
    }
    uint8_t head[] = {0x60,                     // pushad
                      0x56,                     // push esi
                      0xE8, 0, 0, 0, 0,         // call clear_vehicle_anim_refs
                      0x83, 0xC4, 0x04,         // add esp, 4
                      0x61};                    // popad
    uint8_t* stub = make_entry_stub(head, sizeof head, at, prologue, sizeof prologue);
    if (!stub) return;
    const int32_t rel = int32_t(uintptr_t(&clear_vehicle_anim_refs) - uintptr_t(stub + 2 + 5));
    std::memcpy(stub + 3, &rel, 4);
    write_entry_jump(at, stub, sizeof prologue);
    char text[96];
    std::snprintf(text, sizeof text, "anim guard: m_pVehicleAnim (+0x%X) cleared when its animation dies", vehicle_anim_off);
    log(text);
}

void log_vehicle_anim_clears() {   // once a minute, when there are new ones
    static DWORD next = 0;
    if (GetTickCount() < next) return;
    next = GetTickCount() + 60000;
    const LONG n = vehicle_anims_cleared;
    if (n == vehicle_anims_logged) return;
    std::string text = "anim guard: " + std::to_string(n) + " dangling m_pVehicleAnim cleared so far (each one a crash averted)";
    for (LONG i = vehicle_anims_logged; i < n && i < 8; ++i) {
        char one[48];
        std::snprintf(one, sizeof one, "; ped 0x%X net id %u", unsigned(anim_clears[i].handle), unsigned(anim_clears[i].net_id));
        text += one;
    }
    vehicle_anims_logged = n;
    log(text.c_str());
}

// ---- The team's wanted level (docs/WANTED_RESEARCH.md §3) -------------------
// VC:MP stops GTA's wanted system: a `ret` over the first byte of
// CWanted::UpdateWantedLevel and CWanted::Update (vcmp+0x1155F0) and
// SetMaximumWantedLevel(0) at start. The server owns the team's level
// (WANTED_LEVEL); the game sets it with its own commands, so chaos and the cop
// limits follow. With the police on (/police, on by default) both first bytes
// go back: crimes raise the level (WANTED_REPORT), cops chase and arrest this
// game's own player, one star wears off away from the cops.
struct PoliceSite { uintptr_t at; uint8_t disk[5]; const char* name; };
const PoliceSite POLICE_SITES[] = {
    {0x4D2110, {0x8B, 0x15, 0xDC, 0x10, 0x69}, "CWanted::UpdateWantedLevel"},   // mov edx,[nMaximumWantedLevel] (the chaos cap; disk)
    {0x4D2260, {0x53, 0x56, 0x89, 0xCB, 0x57}, "CWanted::Update"},              // push ebx; push esi; mov ebx,ecx; push edi
    // The police heli at 3+ stars (2026-10-01 census: chopper loaded, none made).
    // Local to each game like the cop cars; VC:MP hooks nothing else in CHeli.
    {0x5ACDA0, {0x53, 0x56, 0x57, 0x55, 0x81}, "CHeli::UpdateHelis"},           // push ebx; push esi; push edi; push ebp; sub esp,
};

void set_police_code(bool on) {
    for (const PoliceSite& s : POLICE_SITES) {
        auto p = reinterpret_cast<const uint8_t*>(s.at);
        const uint8_t want = on ? s.disk[0] : 0xC3;
        if (p[0] == want) continue;
        char text[128];
        if ((p[0] != 0xC3 && p[0] != s.disk[0]) || std::memcmp(p + 1, s.disk + 1, 4) != 0) {
            static int said = 0;
            std::snprintf(text, sizeof text, "police: %s at 0x%X reads %s, unknown; left alone", s.name, unsigned(s.at), hex_bytes(s.at, 5).c_str());
            if (said < 4 && ++said) log(text);
            continue;
        }
        write_code(s.at, &want, 1);
        std::snprintf(text, sizeof text, "police: %s %s", s.name, on ? "running (GTA's crimes, cops, busted)" : "stopped again (0xC3)");
        log(text);
    }
}

int32_t wanted_applied = -1;   // the team level last set with ALTER_WANTED_LEVEL

void on_wanted_level(const uint8_t* p, size_t n) {
    if (n < 3) return;
    team_wanted = p[0], team_max_wanted = p[1], police_on = p[2] != 0;
    wanted_known = wanted_dirty = true;
}

// The local vehicle pool's handles (index << 8 | flags), at most `max`.
int vehicle_handles_guarded(int32_t* out, int max) {   // plain frame for __try
    int n = 0;
    __try {
        auto site = reinterpret_cast<const uint8_t*>(STORE_CAR_VEHICLE_POOL);
        if (site[0] != 0x8B || site[1] != 0x0D) return 0;
        uintptr_t holder;
        std::memcpy(&holder, site + 2, 4);
        auto pool = *reinterpret_cast<const uintptr_t**>(holder);
        auto flags = reinterpret_cast<const uint8_t*>(pool[1]);
        for (int32_t i = 0; i < int32_t(pool[2]) && n < max; ++i)
            if (!(flags[i] & 0x80)) out[n++] = i << 8 | flags[i];
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}

// Measurement (2026-10-01: 3 stars brought cops only, no Vice Cheetahs, no
// police heli). SP spawns them from this game's own CWanted: the models are
// streamed in first (CStreaming::StreamVehiclesAndPeds), then CCarCtrl picks
// the Vice Cheetah (every 120 s at most) and CHeli::UpdateHelis the heli. Every
// 10 s at 3 stars or more: our level, which models are loaded, how many exist.
// Measurement (2026-10-01: the police heli took no rocket kill and over 500
// minigun rounds): calls into CHeli::TestBulletCollision 0x5AC6C0 (from the
// weapon fire code) and CHeli::TestRocketCollision 0x5AC9A0 (from the
// projectile update), counted at their entry. SP downs a heli on a rocket
// within 8 u or 700 bullet damage (4 a hit). Logged with the police census.
volatile LONG heli_bullet_tests = 0, heli_rocket_tests = 0;

void install_heli_test_counters() {
    struct Site { uintptr_t at; uint8_t prologue[7]; volatile LONG* counter; const char* name; };
    static const Site SITES[] = {
        {0x5AC6C0, {0x53, 0x56, 0x57, 0x55, 0x83, 0xEC, 0x30}, &heli_bullet_tests, "CHeli::TestBulletCollision"},   // push x4; sub esp,0x30
        {0x5AC9A0, {0x53, 0x55, 0x30, 0xC9, 0x83, 0xEC, 0x08}, &heli_rocket_tests, "CHeli::TestRocketCollision"},   // push ebx; push ebp; xor cl,cl; sub esp,8
    };
    for (const Site& s : SITES) {
        if (std::memcmp(reinterpret_cast<const void*>(s.at), s.prologue, 7) != 0) {
            log((std::string("heli test counter: unexpected bytes at ") + s.name + ", not counted").c_str());
            continue;
        }
        uint8_t head[7] = {0xF0, 0xFF, 0x05};   // lock inc dword [counter]
        const uint32_t a = uint32_t(uintptr_t(s.counter));
        std::memcpy(head + 3, &a, 4);
        if (uint8_t* stub = make_entry_stub(head, sizeof head, s.at, s.prologue, 7)) write_entry_jump(s.at, stub, 7);
    }
}

void police_census() {
    static DWORD next = 0;
    static int logged = 0;
    if (!police_on || team_wanted < 3 || logged >= 30 || GetTickCount() < next) return;
    next = GetTickCount() + 10000, ++logged;
    int32_t level = -1;
    scm_run(ScmCode(0x01C0).i(0).out(0), &level, 1);   // STORE_WANTED_LEVEL
    static const int32_t MODELS[] = {165, 227, 236, 156, 157, 220, 162};   // CHOPPER, POLMAV, VICECHEE, POLICE, ENFORCER, FBIRANCH, RHINO
    static const char* const NAMES[] = {"chopper", "polmav", "vicechee", "police", "enforcer", "fbiranch", "rhino"};
    int count[7] = {};
    int32_t handles[256];
    const int n = vehicle_handles_guarded(handles, 256);
    for (int i = 0; i < n; ++i) {
        int32_t m = -1;
        if (!scm_run(ScmCode(0x0441).i(handles[i]).out(0), &m, 1)) continue;   // GET_CAR_MODEL
        for (int k = 0; k < 7; ++k) count[k] += m == MODELS[k];
    }
    std::string line = "police census: level " + std::to_string(level) + ", " + std::to_string(n) + " vehicles;";
    for (int k = 0; k < 7; ++k) {
        bool loaded = false;
        scm_run(ScmCode(0x0248).i(MODELS[k]), nullptr, 0, &loaded);   // HAS_MODEL_LOADED
        line += std::string(" ") + NAMES[k] + (loaded ? " loaded " : " - ") + std::to_string(count[k]);
    }
    line += "; heli tests: bullet " + std::to_string(heli_bullet_tests) + ", rocket " + std::to_string(heli_rocket_tests);
    log(line.c_str());
}

void wanted_frame() {
    police_census();
    static DWORD next = 0;
    if (!wanted_known || GetTickCount() < next) return;
    next = GetTickCount() + 250;
    set_police_code(police_on);
    if (player_char() == -1) return;
    // Busted (2026-10-01): GTA arrests and restarts the player at a police station
    // with no VC:MP respawn, at 100 HP in this game while the server keeps the
    // last reported HP (16). Not playing with health left is an arrest (a death
    // has 0); once playing again the server is told (BUSTED).
    static bool arrested = false;
    bool playing = true;
    int32_t hp = 0;
    if (scm_run(ScmCode(0x0256).i(0), nullptr, 0, &playing) && !playing) {   // IS_PLAYER_PLAYING
        if (!arrested && scm_run(ScmCode(0x0225).i(0).out(0), &hp, 1) && hp > 0) arrested = true;   // GET_PLAYER_HEALTH
    } else if (arrested) {
        arrested = false;
        send_message(coop_protocol::BUSTED, std::string());
        log("police: busted and restarted; server told");
    }
    static int32_t reported = -1;
    if (wanted_dirty) {   // player 0 is this game's own player
        // A new maximum alone keeps a higher level (SP: the cap applies from the
        // next change); a new team level, or a game below it (a death's Reset), is set.
        wanted_dirty = false, reported = -1;
        int32_t local = -1;
        scm_run(ScmCode(0x01C0).i(0).out(0), &local, 1);   // STORE_WANTED_LEVEL
        bool ok = scm_run(ScmCode(0x01F0).i(team_max_wanted));   // SET_MAX_WANTED_LEVEL
        if (team_wanted != wanted_applied || local < (std::min)(team_wanted, team_max_wanted))
            ok = ok && scm_run(ScmCode(0x010D).i(0).i(team_wanted)), wanted_applied = team_wanted;   // ALTER_WANTED_LEVEL
        static int logged = 0;
        if (logged < 50 && ++logged) {
            char text[96];
            std::snprintf(text, sizeof text, "police: team wanted level %d (max %d, police %s)%s", team_wanted, team_max_wanted,
                          police_on ? "on" : "off", ok ? "" : " FAULTED");
            log(text);
        }
        return;
    }
    int32_t level = 0;
    bool flashing = false;
    if (!police_on || !scm_run(ScmCode(0x01C0).i(0).out(0), &level, 1) || level == team_wanted) return;   // STORE_WANTED_LEVEL
    // A rise (a crime) and SP's 1 -> 0 decay go to the server; any other drop
    // (a death's Reset, VC:MP's raw write) is undone here, except a respray's.
    if (level > team_wanted || (level == 0 && team_wanted == 1)) {
        if (level != reported) send_message(coop_protocol::WANTED_REPORT, std::string(1, char(level))), reported = level;
    } else if (level < (std::min)(team_wanted, team_max_wanted) && scm_run(ScmCode(0x057B), nullptr, 0, &flashing) && !flashing) {   // WANTED_STARS_ARE_FLASHING
        wanted_dirty = true;
    }
}

// Called by the area-update stub once per frame, with every register and flag
// saved around it (install_area_hook). Never throws: run_command guards the call.
extern "C" void __cdecl coop_frame() {
    // VC:MP's area update runs under the Steam exe as well, where every game
    // command below would jump into 1.0 addresses; and before HELLO there is no
    // player to act on.
    if (!game_thread_id || !is_gta_10()) return;
    static bool logged_running = false;
    if (!logged_running) {
        logged_running = true;
        log("coop_frame: running");
    }
    ambient_frame();
    standins_frame();
    radio_frame();
    garages_frame();
    wanted_frame();
    log_vehicle_anim_clears();
    // A script area (an interior) must hold for the whole frame: the models of
    // Ken's office load and CStreaming::LoadScene runs, yet the room stays
    // empty, which fits VC:MP writing its area value somewhere else in the
    // frame as well. Read it back here, say so once, and put ours back.
    if (area_override >= 0) {
        int32_t now = -1;
        __try {
            now = *reinterpret_cast<const int32_t*>(base + VCMP_AREA);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        if (now != area_override) {
            static int logged = 0;
            if (logged < 3) {
                ++logged;
                char text[96];
                std::snprintf(text, sizeof text, "area %d was overwritten with %d; putting it back", area_override, now);
                log(text);
            }
            write_vcmp_area(area_override);
        }
    }
    // A code buffer per marker, kept alive: the handler makes the marker's id
    // from the script's address plus m_nIp, so one shared buffer would fold
    // every marker into one, and a moving one would recreate them every frame.
    blips_frame();
    static uint8_t code[MAX_MARKERS][22], script[0x88];
    LONG n = marker_count;
    if (n > MAX_MARKERS) n = MAX_MARKERS;
    if (n > (32 - blip_arrows) / 3) n = (32 - blip_arrows) / 3;   // an arrow can take a cylinder's slot, a cylinder not an arrow's
    if (cutscene_on) n = 0;
    int ran_ok = 0;
    for (LONG i = 0; i < n; ++i) {
        uint8_t* c = code[i];
        c[0] = 0xA1, c[1] = 0x03;   // DRAW_SPHERE x y z radius
        for (int a = 0; a < 4; ++a) {
            c[2 + a * 5] = 1;   // ARGUMENT_INT32: floats go in as their bits
            std::memcpy(c + 3 + a * 5, &markers[i][a], 4);
        }
        if (run_command(script, c)) ++ran_ok;   // return value only counted below, nothing else read back
    }
    static LONG last_logged_n = -1;
    if (n != last_logged_n) {
        last_logged_n = n;
        char text[80];
        std::snprintf(text, sizeof text, "coop_frame: %ld DRAW_SPHERE issued, %d ran", long(n), ran_ok);
        log(text);
    }

    report_radar_null();

    // Sweep CRadar::ms_RadarTrace before the game renders it this frame:
    // clear m_bInUse on any CAR/CHAR/OBJECT blip whose entity handle no
    // longer resolves, so Draw3dMarkers (see the block above mark_script_ped)
    // skips it instead of dereferencing a dead entity's position. Fixed,
    // small array (75 * 56 bytes) - cheap enough to do every frame, no
    // allocation.
    {
        struct SweptBlip { int32_t index, type; uint32_t handle; };
        SweptBlip swept[4];
        int swept_n = 0;
        __try {
            auto cmp = reinterpret_cast<const uint8_t*>(RADAR_IN_USE_CMP);
            uint32_t disp;
            std::memcpy(&disp, cmp + 2, 4);
            uint8_t* trace0 = reinterpret_cast<uint8_t*>(uintptr_t(disp - RADAR_TRACE_IN_USE));
            static bool logged_base = false;
            if (!logged_base) {
                logged_base = true;
                char text[96];
                std::snprintf(text, sizeof text, "coop_frame: radar trace at 0x%X (bytes %s)", unsigned(uintptr_t(trace0)),
                              cmp[0] == 0x80 && cmp[1] == 0xBD && cmp[6] == 0 ? "ok" : "unexpected, not sweeping");
                log(text);
            }
            const int32_t blips = cmp[0] == 0x80 && cmp[1] == 0xBD && cmp[6] == 0 ? NUM_RADAR_BLIPS : 0;
            for (int32_t i = 0; i < blips; ++i) {
                uint8_t* trace = trace0 + i * RADAR_TRACE_SIZE;
                if (!trace[RADAR_TRACE_IN_USE]) continue;
                int32_t type;
                std::memcpy(&type, trace + RADAR_TRACE_BLIP_TYPE, 4);
                uintptr_t pool_site;
                if (type == BLIP_CAR) pool_site = STORE_CAR_VEHICLE_POOL;
                else if (type == BLIP_CHAR) pool_site = STORE_CAR_PED_POOL;
                else if (type == BLIP_OBJECT) pool_site = STORE_CAR_OBJECT_POOL;
                else continue;
                int32_t handle;
                std::memcpy(&handle, trace + RADAR_TRACE_ENTITY_HANDLE, 4);
                if (pool_handle_alive_guarded(pool_site, handle) != 0) continue;   // alive, or unreadable: leave it alone
                trace[RADAR_TRACE_IN_USE] = 0;
                if (swept_n < 4) swept[swept_n++] = {i, type, uint32_t(handle)};
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        static int logged = 0;
        for (int k = 0; k < swept_n && logged < 5; ++k, ++logged) {
            char text[96];
            std::snprintf(text, sizeof text, "coop_frame: swept dead radar blip %d, type %d, handle 0x%X",
                          int(swept[k].index), int(swept[k].type), swept[k].handle);
            log(text);
        }
    }
}

// This client's player ped handle (GET_PLAYER_CHAR 0 0@), or -1.
int32_t player_char() {
    const uint8_t code[16] = {0xF5, 0x01, 0x04, 0x00, 0x03, 0x00, 0x00};
    uint8_t script[0x88] = {};
    if (!run_command(script, code)) return -1;
    int32_t h;
    std::memcpy(&h, script + 0x30, 4);
    return h;
}

// MISSION_CLEANUP: MARK_CHAR_AS_NO_LONGER_NEEDED on every ped EXEC created (the
// game ignores handles of peds that are gone). A follower with ambient on
// deletes its copies instead: the leader's released peds become ambient peds
// and come back through the ambient sync, so a kept copy would be a double.
void mission_cleanup() {
    const bool drop = !coop_leader && ambient_on;
    for (const CreatedPed& ped : created_peds) {
        uint8_t code[16] = {uint8_t(drop ? 0x9B : 0xC2), uint8_t(drop ? 0x00 : 0x01), 0x01};   // DELETE_CHAR / MARK_CHAR_AS_NO_LONGER_NEEDED
        std::memcpy(code + 3, &ped.handle, 4);
        uint8_t script[0x88] = {};
        run_command(script, code);
    }
    char text[64];
    std::snprintf(text, sizeof text, "mission cleanup: %zu peds %s", created_peds.size(), drop ? "deleted (follower)" : "let go");
    log(text);
    created_peds.clear();
    ped_creation.clear(), ped_setup.clear();
    release_standins();
    area_override = -1;
    write_vcmp_area(0);
    remove_buildings_not_in_area(0);
    clear_widescreen();
}

// ---- ped sync (PED_TICK / PED_STATE / PED_DAMAGE) ----------------------------
// The newest ped created into shadow key `key`, or null. ponytail: a reused
// variable leaves the older ped's entry behind; newest wins, the stale one is
// only let go of at cleanup.
CreatedPed* find_ped(uint32_t key) {
    for (auto it = created_peds.rbegin(); it != created_peds.rend(); ++it)
        if (it->key == key) return &*it;
    return nullptr;
}

// `opcode` handle args... then `outs` locals (read back into out). Floats are
// passed and read as their bits. The condition, or -1 if the game faulted.
int ped_command(uint16_t opcode, int32_t handle, const int32_t* args = nullptr, int nargs = 0, int32_t* out = nullptr, int outs = 0) {
    uint8_t code[48] = {uint8_t(opcode), uint8_t(opcode >> 8), 1};
    std::memcpy(code + 3, &handle, 4);
    size_t at = 7;
    for (int i = 0; i < nargs; ++i, at += 5) {
        code[at] = 1;   // ARGUMENT_INT32
        std::memcpy(code + at + 1, &args[i], 4);
    }
    for (int i = 0; i < outs; ++i, at += 3) code[at] = 3, code[at + 1] = uint8_t(i);   // ARGUMENT_LOCALVAR i
    uint8_t script[0x88] = {};
    if (!run_command(script, code)) return -1;
    if (outs) std::memcpy(out, script + 0x30, 4 * outs);
    return script[0x79];
}

int32_t float_bits(float f) {
    int32_t v;
    std::memcpy(&v, &f, 4);
    return v;
}

struct PedRead {
    bool ok = false;   // false: the ped is gone (e.g. removed with a streamed-out vehicle) or a read faulted; skip it
    bool dead = true;
    float xyz[3] = {}, heading = 0;
    int32_t health = 0;
    bool in_car = false;
};

// A ped that is gone is not dead: reporting it would kill the leader's ped.
PedRead read_ped(int32_t h) {
    PedRead r;
    int32_t v[3];
    if (ped_command(0x056D, h) != 1) return r;   // DOES_CHAR_EXIST
    const int dead = ped_command(0x0118, h);     // IS_CHAR_DEAD
    if (dead < 0) return r;
    if (dead) return r.ok = true, r;
    if (ped_command(0x00A0, h, nullptr, 0, v, 3) < 0) return r;   // GET_CHAR_COORDINATES
    std::memcpy(r.xyz, v, 12);
    if (ped_command(0x0172, h, nullptr, 0, v, 1) < 0) return r;   // GET_CHAR_HEADING
    std::memcpy(&r.heading, v, 4);
    if (ped_command(0x0226, h, nullptr, 0, &r.health, 1) < 0) return r;   // GET_CHAR_HEALTH
    const int in_car = ped_command(0x00DF, h);                            // IS_CHAR_IN_ANY_CAR
    if (in_car < 0) return r;
    r.in_car = in_car != 0;
    r.dead = false;
    r.ok = true;
    return r;
}

void append(std::string& s, const void* v, size_t n) { s.append(static_cast<const char*>(v), n); }

// Non-leader: health lost (or death) since last_health, as a PED_DAMAGE entry.
// Only for a copy near our own player (60 u), the one case where our player can
// have caused it: a far copy dies of things that never happen on the leader's
// side. 2026-09-28, THE PARTY: the follower's Mercedes had climbed into its copy
// of the leader's car; the leader drove off, VC:MP streamed that car out with her
// in it, and her "death" report killed the real Mercedes at the pole position.
bool near_our_player(const float* at) {
    const int32_t me = player_char();
    int32_t v[3];
    if (me == -1 || ped_command(0x00A0, me, nullptr, 0, v, 3) < 0) return false;   // GET_CHAR_COORDINATES
    float p[3];
    std::memcpy(p, v, 12);
    const float dx = p[0] - at[0], dy = p[1] - at[1], dz = p[2] - at[2];
    return dx * dx + dy * dy + dz * dz < 60.0f * 60.0f;
}

void collect_damage(CreatedPed& ped, const PedRead& r, std::string& out, int& n) {
    const int32_t health = r.dead ? 0 : r.health;
    const int32_t damage = ped.last_health >= 0 ? ped.last_health - health : 0;
    const uint8_t newly_dead = r.dead && !ped.reported_dead;
    if (!r.dead) std::memcpy(ped.last_xyz, r.xyz, 12);   // a dead ped's coordinates are not read
    // Not reported either: a hit on our copy while it is on foot and the
    // leader's is in a car (2026-10-01, THE PARTY: our Mercedes, never seated,
    // was run over by the leader's bike here, and that killed his passenger).
    const bool desynced = ped.leader_in_car && !r.in_car;
    if ((damage > 0 || newly_dead) && (desynced || !near_our_player(ped.last_xyz))) {
        static int logged = 0;
        if (logged < 20 && ++logged) {
            char text[128];
            std::snprintf(text, sizeof text, "ped sync: our copy of key %u %s %s; not reported", ped.key,
                          newly_dead ? "died" : "was hurt", desynced ? "on foot while the leader's is in a car" : "far from our player");
            log(text);
        }
        if (r.dead) ped.reported_dead = true, ped.dead_unreported = true;
        ped.last_health = health;
        return;
    }
    if ((damage > 0 || newly_dead) && n < 255) {
        append(out, &ped.key, 4);
        append(out, &damage, 4);
        append(out, &newly_dead, 1);
        ++n;
        if (r.dead) ped.reported_dead = true;
    }
    ped.last_health = health;
}

void set_health(int32_t handle, int32_t health) { ped_command(0x0223, handle, &health, 1); }   // SET_CHAR_HEALTH (0 kills)

// GET_CHAR_WEAPON_IN_SLOT (0x04B8) 1..10: the game's own handler reads the
// ped's CWeapon array (1.0: type [ped+0x3F0+slot*0x18], ammo +0x3FC), so no
// field offset of ours can go stale if VC:MP moves it. False if any read faulted.
bool read_weapons(int32_t h, int32_t (&w)[10][2]) {
    for (int32_t slot = 1; slot <= 10; ++slot) {
        int32_t out[3];
        if (ped_command(0x04B8, h, &slot, 1, out, 3) < 0) return false;
        w[slot - 1][0] = out[0], w[slot - 1][1] = out[1];
    }
    return true;
}

// What CPed::SetDead drops for a ped that is not the player (SP
// CreateDeadPedWeaponPickups / CreateDeadPedMoney; 1.0 0x43DF30, called from
// 0x4F654B), sent to the server as PED_DROP; the server makes the pickups.
// Weapons: each slot's weapon at a GET_DEAD_CHAR_PICKUP_COORDS point (the
// game's own CreateDeadPedPickupCoors); the server applies the type/ammo rules.
// The game clears the weapons right after (ClearWeapons), so the array may be
// empty by now: then the last live tick's copy is used.
// Money: only after SET_CHAR_MONEY for a mission char, not cop..fireman
// (models 1..6), >= 10; CPickups::CreateSomeMoney's piles around the ped.
// Nothing for a ped in a vehicle.
void ped_drop_for(int32_t h, uint32_t key, const int32_t (*last_weapons)[2], int32_t money, bool emergency_checked);

void ped_drop(CreatedPed& ped) {
    ped.drop_done = true;
    ped_drop_for(ped.handle, ped.key, ped.weapons, ped.money, false);
}

// PED_DROP for ped `h`: its weapons (read now, else `last_weapons`) and `money`.
void ped_drop_for(int32_t h, uint32_t key, const int32_t (*last_weapons)[2], int32_t money, bool emergency_checked) {
    if (ped_command(0x00DF, h) != 0) return;   // IS_CHAR_IN_ANY_CAR (or faulted)
    int32_t now[10][2] = {};
    bool any = false;
    if (read_weapons(h, now))
        for (auto& s : now) any = any || s[0] != 0;
    static const int32_t none[10][2] = {};
    const int32_t(*w)[2] = any ? now : last_weapons ? last_weapons : none;
    const struct { uint32_t key; int32_t money; } ped = {key, money};
    std::string out(5, '\0');
    std::memcpy(&out[0], &ped.key, 4);
    int n = 0;
    auto entry = [&](int32_t kind, int32_t amount, const int32_t* xyz) {
        append(out, &kind, 4);
        append(out, &amount, 4);
        append(out, xyz, 12);
        ++n;
    };
    for (int i = 0; i < 10; ++i) {
        const int32_t* s = w[i];
        int32_t xyz[3];
        if (s[0] == 0 || ped_command(0x04A5, h, nullptr, 0, xyz, 3) < 0) continue;   // GET_DEAD_CHAR_PICKUP_COORDS
        entry(s[0], s[1], xyz);
    }
    bool emergency = emergency_checked;
    for (int32_t m = 1; m <= 6 && ped.money >= 10 && !emergency; ++m) emergency = emergency || ped_command(0x02F2, h, &m, 1) == 1;   // IS_CHAR_MODEL
    int32_t at[3];
    if (ped.money >= 10 && !emergency && ped_command(0x00A0, h, nullptr, 0, at, 3) >= 0) {   // GET_CHAR_COORDINATES
        float pos[3];
        std::memcpy(pos, at, 12);
        const int count = ped.money / 20 + 1 < 7 ? ped.money / 20 + 1 : 7;
        for (int i = 0; i < count; ++i) {
            pos[0] += 1.5f * std::sin((std::rand() % 256) * 3.14159265f / 128);
            pos[1] += 1.5f * std::cos((std::rand() % 256) * 3.14159265f / 128);
            const int32_t probe[2] = {float_bits(pos[1]), float_bits(pos[2])};
            int32_t ground;
            if (ped_command(0x02CE, float_bits(pos[0]), probe, 2, &ground, 1) < 0) continue;   // GET_GROUND_Z_FOR_3D_COORD
            float z;
            std::memcpy(&z, &ground, 4);
            if (z == 0.0f) continue;   // FindGroundZFor3DCoord's "not found"
            pos[2] = z + 0.5f;
            int32_t xyz[3];
            std::memcpy(xyz, pos, 12);
            entry(-1, ped.money / count + (std::rand() & 3), xyz);
        }
    }
    char text[128];
    std::snprintf(text, sizeof text, "ped drop: ped 0x%X (key %u) died, weapons %s, money %d, %d pickups", unsigned(h), ped.key,
                  any ? "read at death" : "from the last live tick", ped.money, n);
    log(text);
    if (!n) return;
    out[4] = char(n);
    send_message(coop_protocol::PED_DROP, out);
}

int32_t vehicle_by_server_id_guarded(int32_t server_handle);
bool run_command_warp_unhooked(uint8_t* script, const uint8_t* code, bool unhook);
int32_t standin_server_handle(int32_t car);

// The VC:MP id at +0x1D2 of local vehicle `h` (0: none, or not a server vehicle).
uint16_t server_id_of_vehicle_guarded(int32_t h) {   // plain frame for __try
    __try {
        auto site = reinterpret_cast<const uint8_t*>(STORE_CAR_VEHICLE_POOL);
        if (site[0] != 0x8B || site[1] != 0x0D) return 0;
        uintptr_t holder;
        std::memcpy(&holder, site + 2, 4);
        auto pool = *reinterpret_cast<const uintptr_t**>(holder);
        const int32_t i = h >> 8;
        if (i < 0 || i >= int32_t(pool[2]) || reinterpret_cast<const uint8_t*>(pool[1])[i] != uint8_t(h)) return 0;
        const uint16_t id = *reinterpret_cast<const uint16_t*>(pool[0] + i * VEHICLE_ENTRY_SIZE + VEHICLE_SERVER_ID_OFFSET);
        return uint16_t(id - 1) < 1000 ? id : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// Leader: the server vehicle and seat of script ped `h` (vehicle 0 when on foot or
// in a car the server does not know). A stand-in counts as its server vehicle.
void vehicle_seat_of(int32_t h, uint16_t& vehicle, uint8_t& seat) {
    vehicle = 0, seat = 0;
    int32_t car = -1, driver = -1;
    // _NO_SAVE: 00D9 would also make the car a mission vehicle and move the game's StoreVehicleIndex [SP].
    const bool ran = scm_run(ScmCode(0x03C0).i(h).out(0), &car, 1);   // STORE_CAR_CHAR_IS_IN_NO_SAVE
    const int32_t standin = ran && car != -1 ? standin_server_handle(car) : -1;
    if (ran && car != -1) vehicle = standin >= 0 ? uint16_t(standin - VEHICLE_HANDLE_BASE) : server_id_of_vehicle_guarded(car);
    if (ran && car != -1) seat = scm_run(ScmCode(0x046C).i(car).out(0), &driver, 1) && driver == h ? 0 : 1;   // GET_DRIVER_OF_CAR
    // Measurement (2026-10-01: every car came out as vehicle 0, so no follower
    // ever seated a copy): each step, once per ped.
    static std::set<int32_t> said;
    if (said.size() < 40 && said.insert(h).second) {
        char text[128];
        std::snprintf(text, sizeof text, "ped sync: ped 0x%X in car: query %s, car 0x%X, stand-in %d, server id %u, seat %u", unsigned(h),
                      ran ? "ran" : "FAILED", unsigned(car), standin, unsigned(vehicle), unsigned(seat));
        log(text);
    }
}

// Follower: seat our copy of a script ped where the leader has his (2026-09-28,
// THE PARTY: the leader's Mercedes rode in his car, ours was left behind and
// vanished), or take it out when his is on foot. At most once a second a ped.
void follow_seat(CreatedPed& ped, const PedRead& r, bool in_car, uint16_t vehicle, uint8_t seat, const float* xyz) {
    if (GetTickCount() - ped.seated_at < 1000) return;
    // Measurement (2026-10-01, THE PARTY: no seat attempt was logged at all):
    // why a copy whose leader's ped is in a car cannot follow it, once per ped.
    auto why_not = [&](const char* why) {
        static std::set<uint32_t> said;
        if (!said.insert(ped.key).second) return;
        char text[128];
        std::snprintf(text, sizeof text, "ped sync: copy of key %u not seated: %s (server vehicle %u)", ped.key, why, unsigned(vehicle));
        log(text);
    };
    if (in_car && !vehicle) why_not("the leader's car has no server id");
    if (in_car && vehicle) {
        const int32_t car = vehicle_by_server_id_guarded(VEHICLE_HANDLE_BASE + vehicle);
        if (car < 0) why_not("no such car here");
        bool there = false;
        if (car < 0 || (scm_run(ScmCode(0x00DB).i(ped.handle).i(car), nullptr, 0, &there) && there)) {   // IS_CHAR_IN_CAR
            if (car >= 0 && ped.boarding) {
                ped.boarding = false;
                char text[96];
                std::snprintf(text, sizeof text, "ped sync: ped 0x%X (key %u) boarded server vehicle %d", unsigned(ped.handle), ped.key, int(vehicle));
                log(text);
            }
            return;
        }
        // VC has no WARP_CHAR_INTO_CAR_AS_PASSENGER (reVC leaves it out; 0x0431 is
        // IS_CAR_PASSENGER_SEAT_FREE): a passenger copy boards as SP's group members
        // do, SET_CHAR_OBJ_ENTER_CAR_AS_PASSENGER, from next to the car. The order
        // is renewed every 4 s while it is not in.
        if (seat != 0 && ped.boarding && GetTickCount() - ped.seated_at < 4000) return;
        ped.seated_at = GetTickCount();
        if (r.in_car) scm_run(ScmCode(0x0362).i(ped.handle).f(xyz[0]).f(xyz[1]).f(xyz[2]));   // out of the wrong car first
        bool ok;
        if (seat != 0) {
            int32_t v[3];
            float at[3] = {};
            if (scm_run(ScmCode(0x00AA).i(car).out(0).out(1).out(2), v, 3)) std::memcpy(at, v, 12);   // GET_CAR_COORDINATES
            const float dx = r.xyz[0] - at[0], dy = r.xyz[1] - at[1];
            if (dx * dx + dy * dy > 8.0f * 8.0f) scm_run(ScmCode(0x00A1).i(ped.handle).f(at[0] + 2.0f).f(at[1]).f(at[2]));   // next to it
            ok = scm_run(ScmCode(0x01D4).i(ped.handle).i(car));   // SET_CHAR_OBJ_ENTER_CAR_AS_PASSENGER
            ped.boarding = true;
        } else {
            ScmCode warp(0x036A);   // WARP_CHAR_INTO_CAR, past VC:MP's player-only hook
            warp.i(ped.handle).i(car);
            uint8_t code[80] = {};
            std::memcpy(code, warp.b, warp.n);
            uint8_t script[0x88] = {};
            std::memcpy(script + 8, "coop", 5);
            ok = run_command_warp_unhooked(script, code, true);
        }
        static int logged = 0;
        if (logged < 20 && ++logged) {
            char text[128];
            std::snprintf(text, sizeof text, "ped sync: ped 0x%X (key %u) %s server vehicle %d%s", unsigned(ped.handle), ped.key,
                          seat == 0 ? "seated as driver in" : "told to board as passenger", int(vehicle), ok ? "" : " FAULTED");
            log(text);
        }
    } else if (!in_car) {
        ped.boarding = false;   // steer_to's goto replaces a boarding order
    }
    if (!in_car && r.in_car) {
        ped.seated_at = GetTickCount();
        scm_run(ScmCode(0x0362).i(ped.handle).f(xyz[0]).f(xyz[1]).f(xyz[2]));   // WARP_CHAR_FROM_CAR_TO_COORD
    }
}

void remote_player_peds_guarded(int32_t* peds, uint16_t* ids, int& count, int max);

// The ped of the player nearest script ped `subject`: ours or a remote player's
// streamed into our game; `id` gets that player's VC:MP id.
int32_t nearest_player(int32_t subject, int32_t& id) {
    int32_t v[3];
    float at[3] = {};
    const bool located = ped_command(0x00A0, subject, nullptr, 0, v, 3) >= 0;   // GET_CHAR_COORDINATES
    if (located) std::memcpy(at, v, 12);
    auto d2 = [&](int32_t h) {
        float p[3];
        if (!located || ped_command(0x00A0, h, nullptr, 0, v, 3) < 0) return 1e18f;
        std::memcpy(p, v, 12);
        return (p[0] - at[0]) * (p[0] - at[0]) + (p[1] - at[1]) * (p[1] - at[1]) + (p[2] - at[2]) * (p[2] - at[2]);
    };
    int32_t best = player_char();
    id = coop_my_id;
    float best_d2 = best != -1 ? d2(best) : 1e18f;
    int32_t peds[16];
    uint16_t ids[16];
    int n = 0;
    remote_player_peds_guarded(peds, ids, n, 16);
    for (int i = 0; i < n; ++i)
        if (const float d = d2(peds[i]); d < best_d2) best = peds[i], id = ids[i], best_d2 = d;
    return best;
}

// Leader: every 2 s, a ped with a kill order turns on whichever player is now
// nearest to it (2026-09-29: each game ran its own enemies, each after its own
// player; now one set of enemies, in our game, goes after the nearest).
void retarget_kills() {
    static DWORD next = 0;
    if (GetTickCount() < next) return;
    next = GetTickCount() + 2000;
    for (CreatedPed& ped : created_peds) {
        if (!ped.kill_op || find_ped(ped.key) != &ped) continue;
        const PedRead r = read_ped(ped.handle);
        if (!r.ok || r.dead) continue;
        int32_t id = -1;
        const int32_t target = nearest_player(ped.handle, id);
        if (target == -1 || id == ped.target_id) continue;
        scm_run(ScmCode(ped.kill_op).i(ped.handle).i(target));
        static int logged = 0;
        if (logged < 30 && ++logged) {
            char text[96];
            std::snprintf(text, sizeof text, "ped sync: ped 0x%X (key %u) now goes after player %d", unsigned(ped.handle), ped.key, id);
            log(text);
        }
        ped.target_id = id;
    }
}

// Walks, runs or teleports ped `h` to where the owner's ped is now: `xyz`
// reported at `reported`, moving at `vel` (`speed` u/s). `going`/`goto_xyz`
// remember the goto order given, so it is not repeated every frame.
void steer_to(int32_t h, const PedRead& r, const float* xyz, const float* vel, float speed, DWORD reported, float heading, bool& going,
              float* goto_xyz) {
    // Where the owner's ped is now: its last report moved on by its velocity
    // (reports come 4 times a second, relayed; 2026-09-28 two-client run: puppets
    // lagged and snapped, so each player saw peds where the other had none).
    const float age = (std::min)(float(GetTickCount() - reported) / 1000.0f, 1.0f);
    const float at[3] = {xyz[0] + vel[0] * age, xyz[1] + vel[1] * age, xyz[2]};
    const float dx = at[0] - r.xyz[0], dy = at[1] - r.xyz[1], dz = at[2] - r.xyz[2];
    const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (d > 3.0f + speed) {   // too far behind to walk it off: a runner may trail by a second
        scm_run(ScmCode(0x00A1).i(h).f(at[0]).f(at[1]).f(at[2] - 1.0f));   // SET_CHAR_COORDINATES
        scm_run(ScmCode(0x0173).i(h).f(heading));
        going = false;
    } else if (d > 0.8f || speed > 0.5f) {
        // Aim half a second ahead, so the ped keeps walking between reports.
        const float to[2] = {at[0] + vel[0] * 0.5f, at[1] + vel[1] * 0.5f};
        const float gx = goto_xyz[0] - to[0], gy = goto_xyz[1] - to[1];
        if (!going || gx * gx + gy * gy > 0.5f) {
            const bool run = speed > 2.5f || d > 2.5f;   // GTA walks at about 1.5 u/s
            scm_run(ScmCode(run ? 0x0239 : 0x0211).i(h).f(to[0]).f(to[1]));   // SET_CHAR_OBJ_RUN_TO_COORD / GOTO_COORD_ON_FOOT
            goto_xyz[0] = to[0], goto_xyz[1] = to[1], goto_xyz[2] = at[2];
            going = true;
        }
    } else if (going) {
        going = false;
        scm_run(ScmCode(0x0173).i(h).f(heading));
    }
}

void remake_in_car(CreatedPed& ped);
void ped_tick(const uint8_t* p, uint32_t size) {   // PED_TICK: u8 is_leader
    if (size < 1) return;
    const bool leader = p[0] != 0;
    coop_leader = leader;
    if (size >= 2) coop_leader_id = p[1];
    if (size >= 3) coop_my_id = p[2];
    if (leader) retarget_kills();
    // The weapons, for the death drop, once a second: 10 commands a ped.
    static DWORD weapons_next = 0;
    const bool read_arms = leader && GetTickCount() >= weapons_next;
    if (read_arms) weapons_next = GetTickCount() + 1000;
    std::string out(1, '\0');
    int n = 0;
    std::vector<uint32_t> remake;   // leader: keys of peds VC:MP deleted with their car
    for (CreatedPed& ped : created_peds) {
        if (find_ped(ped.key) != &ped) continue;   // stale entry of a reused variable
        const PedRead r = read_ped(ped.handle);
        if (!r.ok) {
            // Leader: a ped of ours that is gone is dead to the story, as SP's
            // IS_CHAR_DEAD says for a handle with no ped (2026-10-01, THE PARTY:
            // Mercedes, killed on the bike, vanished; the server kept her alive
            // and the mission waited for her). Once, with the dead flag.
            // Not when it went with the server car it sat in, which VC:MP streamed
            // out of this game (it deletes the occupants with it): far from the
            // leader, alive to the story; made again in that car when the car is
            // back (2026-10-01, GENERL3: Diaz, left behind in his car during the
            // Sanchez chase, was reported dead and the mission failed).
            if (leader && !ped.reported_dead && ped.last_vehicle &&
                (ped.gone_logged || (vehicle_by_server_id_guarded(VEHICLE_HANDLE_BASE + ped.last_vehicle) < 0 &&
                                     ped_command(0x056D, ped.handle) != 1))) {   // DOES_CHAR_EXIST
                if (!ped.gone_logged) {
                    ped.gone_logged = true;
                    char text[128];
                    std::snprintf(text, sizeof text, "ped sync: ped 0x%X (key %u) went with server vehicle %d, streamed out here; not reported dead",
                                  unsigned(ped.handle), ped.key, int(ped.last_vehicle));
                    log(text);
                }
                remake.push_back(ped.key);   // after the loop: making it adds to created_peds
                continue;
            }
            if (leader && !ped.reported_dead && n < 255 && ped_command(0x056D, ped.handle) != 1) {   // DOES_CHAR_EXIST
                ped.reported_dead = true;
                const uint8_t zeros[20] = {};   // position, heading, health 0
                append(out, &ped.key, 4);
                append(out, zeros, 20);
                const uint8_t tail[5] = {1, 0, 0, 0, 0xFF};   // dead; no vehicle, seat 0, no target
                append(out, tail, 5);
                ++n;
                char text[96];
                std::snprintf(text, sizeof text, "ped sync: ped 0x%X (key %u) is gone: reported dead", unsigned(ped.handle), ped.key);
                log(text);
            }
            continue;
        }
        if (r.dead && !ped.drop_done) {
            if (leader) ped_drop(ped);   // before this tick's PED_STATE; the server dedupes anyway
            else ped.drop_done = true;   // the leader drops it
        } else if (!r.dead && read_arms) {
            int32_t w[10][2];
            if (read_weapons(ped.handle, w)) std::memcpy(ped.weapons, w, sizeof w);
        }
        if (!leader) {
            collect_damage(ped, r, out, n);
        } else if (n < 255) {
            const uint8_t flags = r.dead ? 1 : r.in_car ? 2 : 0;
            uint16_t vehicle = 0;
            uint8_t seat = 0;
            if (r.in_car) vehicle_seat_of(ped.handle, vehicle, seat);
            ped.last_vehicle = vehicle;   // for a stream-out (above)
            append(out, &ped.key, 4);
            append(out, r.xyz, 12);
            append(out, &r.heading, 4);
            append(out, &r.health, 4);
            append(out, &flags, 1);
            append(out, &vehicle, 2);
            append(out, &seat, 1);
            const uint8_t target = ped.kill_op && ped.target_id >= 0 ? uint8_t(ped.target_id) : 0xFF;
            append(out, &target, 1);
            ++n;
        }
    }
    for (uint32_t key : remake)
        if (CreatedPed* gone = find_ped(key)) remake_in_car(*gone);
    static int ticks = 0;
    if (ticks < 3) {   // the first ticks of a session, to see the sync start
        ++ticks;
        char text[96];
        std::snprintf(text, sizeof text, "ped tick: leader %d, %zu peds, %d reported", leader, created_peds.size(), n);
        log(text);
    }
    if (!n) return;
    out[0] = char(n);
    send_message(leader ? coop_protocol::PED_STATE : coop_protocol::PED_DAMAGE, out);
}

void exec(const uint8_t* p, uint32_t size);

// The arguments of an EXEC payload (u32 request, u16 opcode, u8 count, args):
// kind and the offset of its value, walked the way exec reads them.
struct ExecArgRef { uint8_t kind; size_t at; };
std::vector<ExecArgRef> exec_args(const std::vector<uint8_t>& p) {
    std::vector<ExecArgRef> args;
    size_t at = 7;
    for (uint8_t i = 0; p.size() >= 7 && i < p[6] && at < p.size(); ++i) {
        const uint8_t kind = p[at++];
        const size_t need = kind == coop_protocol::ARG_TEXT || kind == coop_protocol::ARG_SHADOW ? 8 : kind == coop_protocol::ARG_VEHICLE ? 20 : 4;
        if (at + need > p.size()) break;
        args.push_back({kind, at});
        at += need;
    }
    return args;
}

bool creates_ped_in_car(const std::vector<uint8_t>& creation) {
    for (const ExecArgRef& a : exec_args(creation))
        if (a.kind == coop_protocol::ARG_VEHICLE) return true;
    return false;
}

// For CREATE_CHAR_INSIDE_CAR (0129 car type model) and CREATE_CHAR_AS_PASSENGER
// (01C8 car type model seat): the same ped as CREATE_CHAR (009A type model x y z)
// at `xyz` (the leader's ped; CREATE_CHAR adds the centre-to-base distance), into
// the same shadow key. Empty for anything else (the random ones have no model).
std::vector<uint8_t> on_foot_creation(const std::vector<uint8_t>& creation, const float* xyz) {
    const std::vector<ExecArgRef> args = exec_args(creation);
    uint16_t opcode = 0;
    if (creation.size() >= 7) std::memcpy(&opcode, &creation[4], 2);
    if ((opcode != 0x0129 && opcode != 0x01C8) || args.size() < 4 || args.back().kind != coop_protocol::ARG_OUT) return {};
    std::vector<uint8_t> out(creation.begin(), creation.begin() + 4);   // request (zeroed)
    const uint8_t head[3] = {0x9A, 0x00, 6};
    out.insert(out.end(), head, head + 3);
    for (int k = 1; k <= 2; ++k) {   // type, model: as recorded (a value or a shadow variable)
        const ExecArgRef& a = args[k];
        if (a.kind != coop_protocol::ARG_VALUE && a.kind != coop_protocol::ARG_SHADOW) return {};
        out.push_back(a.kind);
        out.insert(out.end(), creation.begin() + a.at, creation.begin() + a.at + (a.kind == coop_protocol::ARG_SHADOW ? 8 : 4));
    }
    const float at[3] = {xyz[0], xyz[1], xyz[2] - 1.0f};
    for (float f : at) {
        out.push_back(coop_protocol::ARG_VALUE);
        const uint8_t* b = reinterpret_cast<const uint8_t*>(&f);
        out.insert(out.end(), b, b + 4);
    }
    out.push_back(coop_protocol::ARG_OUT);
    out.insert(out.end(), creation.begin() + args.back().at, creation.begin() + args.back().at + 4);
    return out;
}

// Follower: our copy of a script ped the leader still has is gone. Once it is
// within 150 u of our player (every 3 s at most), run its creating EXEC again
// (which writes the new handle into its shadow key, as the first time) and then
// its setup; the sync moves and seats it from the next PED_STATE.
void recreate_copy(CreatedPed& ped, const float* leader_xyz) {
    if (GetTickCount() - ped.recreate_at < 3000) return;
    ped.recreate_at = GetTickCount();
    const uint32_t key = ped.key;   // `ped` may move: exec adds to created_peds
    auto c = ped_creation.find(key);
    const int32_t me = player_char();
    int32_t v[3];
    float at[3] = {};
    const bool located = me != -1 && ped_command(0x00A0, me, nullptr, 0, v, 3) >= 0;   // GET_CHAR_COORDINATES
    if (located) std::memcpy(at, v, 12);
    const float dx = at[0] - leader_xyz[0], dy = at[1] - leader_xyz[1];
    // Near us, or the leader himself streamed in here (then we could see her).
    const bool leader_here = coop_leader_id >= 0 && player_ped_guarded(uint16_t(coop_leader_id)) != -1;
    const char* why = c == ped_creation.end() ? "no creation recorded" : !located ? "our player unknown"
                    : dx * dx + dy * dy > 150.0f * 150.0f && !leader_here ? "the leader is not streamed in here and his copy is over 150 u away" : nullptr;
    // Each outcome is logged once per ped, not every 3 s (2026-09-28: one lost
    // Mercedes never came back, no line said why).
    static std::map<uint32_t, std::string> said;
    if (why) {
        if (said[key] != why) said[key] = why, log(("ped sync: copy of key " + std::to_string(key) + " not made again: " + why).c_str());
        return;
    }
    const std::vector<uint8_t> creation = c->second;
    // A creation into a car (ARG_VEHICLE) is not replayed: that car's seat may be
    // a player's by now (a jack), and the fallback could pick another car. The
    // copy is made on foot at the leader's ped instead (CREATE_CHAR with the
    // recorded type and model) and follow_seat seats it from PED_STATE.
    const bool in_car = creates_ped_in_car(creation);
    const std::vector<uint8_t> on_foot = in_car ? on_foot_creation(creation, leader_xyz) : std::vector<uint8_t>();
    // Copied first: the creation EXEC clears the key's setup, as a new ped's (the
    // first run replayed 0 commands, 2026-09-28).
    std::map<uint16_t, std::vector<uint8_t>> copies;
    if (auto s = ped_setup.find(key); s != ped_setup.end()) copies = s->second;
    const size_t before = created_peds.size();
    if (!in_car) exec(creation.data(), uint32_t(creation.size()));
    else if (!on_foot.empty()) exec(on_foot.data(), uint32_t(on_foot.size())), ped_creation[key] = creation;   // keep the original
    const bool made = created_peds.size() > before;
    int setup = 0;
    if (made)
        for (const auto& [op, payload] : copies) exec(payload.data(), uint32_t(payload.size())), ++setup;
    const std::string outcome = !made ? (in_car && on_foot.empty() ? "no model to make it on foot" : "creation FAILED")
                                      : in_car ? "created on foot" : "created";
    if (said[key] == outcome && !made) return;
    said[key] = outcome;
    char text[128];
    std::snprintf(text, sizeof text, "ped sync: copy of key %u made again (%s, %d setup commands)", key, outcome.c_str(), setup);
    log(text);
}

// Leader: a script ped VC:MP deleted with the server car it sat in (ped_tick) is
// made again by its creating EXEC once that car is back in this game, every 3 s
// at most, then given its setup, as a follower's lost copy. ponytail: the
// creation is replayed as recorded, so a ped made in that car (GENERL3's Diaz
// and his men) is back in its seat; one made on foot and seated later comes
// back where it was made.
void remake_in_car(CreatedPed& ped) {
    if (GetTickCount() - ped.recreate_at < 3000) return;
    ped.recreate_at = GetTickCount();
    if (vehicle_by_server_id_guarded(VEHICLE_HANDLE_BASE + ped.last_vehicle) < 0) return;   // still streamed out
    const uint32_t key = ped.key;
    const int vehicle = ped.last_vehicle;
    auto c = ped_creation.find(key);
    if (c == ped_creation.end()) {
        static std::set<uint32_t> said;
        if (said.insert(key).second) log(("ped sync: key " + std::to_string(key) + " not made again: no creation recorded").c_str());
        return;
    }
    const std::vector<uint8_t> creation = c->second;
    std::map<uint16_t, std::vector<uint8_t>> copies;   // copied first: the creation clears the key's setup
    if (auto s = ped_setup.find(key); s != ped_setup.end()) copies = s->second;
    const size_t before = created_peds.size();
    exec(creation.data(), uint32_t(creation.size()));   // (ped is stale after this)
    const bool made = created_peds.size() > before;
    int setup = 0;
    if (made)
        for (const auto& [op, payload] : copies) exec(payload.data(), uint32_t(payload.size())), ++setup;
    char text[128];
    std::snprintf(text, sizeof text, "ped sync: key %u %s with server vehicle %d back (%d setup commands)", key,
                  made ? "made again" : "NOT made again", vehicle, setup);
    log(text);
}

void ped_state(const uint8_t* p, uint32_t size) {   // PED_STATE from the leader
    if (size < 1 || size != 1 + p[0] * coop_protocol::PED_STATE_RECORD) return;
    std::string damage(1, '\0');
    int n = 0;
    for (uint32_t i = 0; i < p[0]; ++i) {
        const uint8_t* e = p + 1 + i * coop_protocol::PED_STATE_RECORD;
        uint32_t key;
        float xyz[3], heading;
        int32_t health;
        std::memcpy(&key, e, 4);
        std::memcpy(xyz, e + 4, 12);
        std::memcpy(&heading, e + 16, 4);
        std::memcpy(&health, e + 20, 4);
        const uint8_t flags = e[24];
        CreatedPed* ped = find_ped(key);
        if (!ped) continue;
        {   // the leader's ped velocity, between his reports (4 a second)
            const DWORD now = GetTickCount();
            if (ped->rep_at && now > ped->rep_at) {
                const float mx = xyz[0] - ped->rep_xyz[0], my = xyz[1] - ped->rep_xyz[1], dt = float(now - ped->rep_at) / 1000.0f;
                ped->speed = std::sqrt(mx * mx + my * my) / dt;
                if (ped->speed > 12.0f) ped->speed = 0, ped->vel[0] = ped->vel[1] = 0;   // a jump (warp), not a walk
                else ped->vel[0] = mx / dt, ped->vel[1] = my / dt;
            }
            ped->rep_at = now;
            std::memcpy(ped->rep_xyz, xyz, 12);
        }
        const PedRead r = read_ped(ped->handle);
        if (!r.ok) {
            // Measurement (2026-09-28, THE PARTY: the follower's Mercedes vanished,
            // then every command on her faulted): where our copy was last seen.
            if (!ped->gone_logged && ped_command(0x056D, ped->handle) != 1) {   // DOES_CHAR_EXIST
                ped->gone_logged = true;
                char text[160];
                std::snprintf(text, sizeof text, "ped sync: our copy 0x%X of key %u is gone; last seen %s %d, the leader's is %s", unsigned(ped->handle),
                              key, ped->last_vehicle ? "in server vehicle" : "on foot, vehicle", int(ped->last_vehicle), e[24] & 2 ? "in a car" : "on foot");
                log(text);
            }
            if (ped->gone_logged && !(e[24] & 1)) recreate_copy(*ped, xyz);   // gone, not dead; (ped is stale after this)
            continue;
        }
        if (r.in_car) {
            int32_t car = -1;
            if (scm_run(ScmCode(0x03C0).i(ped->handle).out(0), &car, 1) && car != -1) ped->last_vehicle = server_id_of_vehicle_guarded(car);   // STORE_CAR_CHAR_IS_IN_NO_SAVE
        } else {
            ped->last_vehicle = 0;
        }
        ped->leader_in_car = (flags & 2) != 0;
        collect_damage(*ped, r, damage, n);   // a local hit since the last tick is reported before it is overwritten
        if (r.dead && ped->dead_unreported && !(flags & 1)) {
            // Our copy died unreported (far away, or on foot while the leader's rode)
            // and the leader's lives: the corpse goes, and the gone-copy path makes
            // it again (2026-10-01, THE PARTY: the dead copy was teleported along).
            ped_command(0x009B, ped->handle);   // DELETE_CHAR
            ped->gone_logged = true;
            char text[96];
            std::snprintf(text, sizeof text, "ped sync: our dead copy 0x%X of key %u deleted: the leader's lives", unsigned(ped->handle), key);
            log(text);
            continue;
        }
        if (r.dead) continue;
        static bool logged = false;
        if (!logged) logged = true, log("ped sync: first leader state applied");
        char text[96];
        if (flags & 1) {
            set_health(ped->handle, 0);
            ped->last_health = 0, ped->reported_dead = true;   // the leader knows
            std::snprintf(text, sizeof text, "ped sync: ped 0x%X (key %u) killed: dead on the leader", ped->handle, key);
            log(text);
            continue;
        }
        uint16_t vehicle;
        std::memcpy(&vehicle, e + 25, 2);
        follow_seat(*ped, r, (flags & 2) != 0, vehicle, e[27], xyz);
        // The script's AI runs only in the leader's game (the server sends AI
        // orders there alone). Our copy follows his ped, except while his has a
        // kill order on us: then ours fights us here, so hits land on this game's
        // player, and is only put back when it strays 8 u from his.
        const bool at_me = coop_my_id >= 0 && e[28] == coop_my_id;
        if (at_me != ped->attacking) {
            ped->attacking = at_me, ped->going = false;
            if (at_me) scm_run(ScmCode(0x01C9).i(ped->handle).i(player_char()));   // SET_CHAR_OBJ_KILL_CHAR_ON_FOOT
            else scm_run(ScmCode(0x011C).i(ped->handle));                          // SET_CHAR_OBJ_NO_OBJ
            static int logged = 0;
            if (logged < 30 && ++logged) {
                std::snprintf(text, sizeof text, "ped sync: ped 0x%X (key %u) %s", unsigned(ped->handle), key,
                              at_me ? "attacks us (the leader's goes after us)" : "follows the leader's again");
                log(text);
            }
        }
        const float dx = xyz[0] - r.xyz[0], dy = xyz[1] - r.xyz[1], dz = xyz[2] - r.xyz[2];
        const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (!(flags & 2) && !r.in_car && !ped->attacking) {   // peds in cars: the vehicle is VC:MP-synced
            steer_to(ped->handle, r, xyz, ped->vel, ped->speed, ped->rep_at, heading, ped->going, ped->goto_xyz);
        } else if (!(flags & 2) && !r.in_car && dist > 8.0f) {
            // SET_CHAR_COORDINATES adds the centre-to-base distance; GET returned the centre.
            const int32_t at[3] = {float_bits(xyz[0]), float_bits(xyz[1]), float_bits(xyz[2] - 1.0f)};
            const int32_t h = float_bits(heading);
            ped_command(0x00A1, ped->handle, at, 3);
            ped_command(0x0173, ped->handle, &h, 1);   // SET_CHAR_HEADING
            std::snprintf(text, sizeof text, "ped sync: ped 0x%X (key %u) moved %.1f units to the leader's", ped->handle, key, dist);
            log(text);
        }
        if (health > 0 && health != r.health) set_health(ped->handle, health);
        ped->last_health = health;
    }
    if (!n) return;
    damage[0] = char(n);
    send_message(coop_protocol::PED_DAMAGE, damage);
}

void ped_damage(const uint8_t* p, uint32_t size) {   // PED_DAMAGE from a non-leader (we lead)
    if (size < 1 || size != 1 + p[0] * 9u) return;
    for (uint32_t i = 0; i < p[0]; ++i) {
        const uint8_t* e = p + 1 + i * 9;
        uint32_t key;
        int32_t damage;
        std::memcpy(&key, e, 4);
        std::memcpy(&damage, e + 4, 4);
        CreatedPed* ped = find_ped(key);
        if (!ped || (damage <= 0 && !e[8])) continue;
        const PedRead r = read_ped(ped->handle);
        if (!r.ok || r.dead) continue;
        static bool logged = false;
        if (!logged) logged = true, log("ped sync: first damage report applied");
        const int32_t health = e[8] ? 0 : r.health - damage;
        set_health(ped->handle, health > 0 ? health : 0);
        if (health <= 0) {
            char text[96];
            std::snprintf(text, sizeof text, "ped sync: ped 0x%X (key %u) killed: %s on a player's client", ped->handle, key,
                          e[8] ? "dead" : "lethal damage");
            log(text);
        }
    }
}

// ---- M7 S3: ambient peds synced (AMBIENT_PED*, plugin ambient_peds.cpp) ------
// Every ped GTA generates here (marked 0xFFFF by the ped creation hook, not a
// script ped, a traffic driver or a puppet) is offered to the server. Accepted,
// it is ours: GTA's AI runs it and we report its state 4 times a second.
// Refused (area full), it is deleted. Peds another client owns are puppets
// here: script peds (CREATE_CHAR, so GTA's population never culls them) with
// their threat search off, walked or run to the owner's reported position by
// goto objectives, teleported when more than 3 u off. Health they lose here is
// sent to the owner. When the server moves ownership, a puppet becomes an AI
// ped (MARK_CHAR_AS_NO_LONGER_NEEDED: SP CleanUpThisPed gives it a wander
// path) and an AI ped we lose is replaced by a puppet (ponytail: delete and
// recreate at the same spot, its animation restarts; there is no command that
// makes a random ped a script ped again). Everything goes through the game's
// command handlers; the only fields read are CEntity's model (+0x5C) and
// VC:MP's id (+0x36A), both used the same way above.
struct AmbPed {
    int32_t handle = -1;     // the local ped, -1 = none yet (model loading, or recreate)
    int32_t model = 0;
    bool owner = false;
    bool removed = false;    // tombstone, so an older SET arriving late cannot bring it back
    uint32_t seq = 0;        // the newest server message applied
    float xyz[3] = {}, heading = 0;   // the owner's last reported state
    int32_t health = 100;
    uint8_t flags = 0;       // 1 dead, 2 in a car
    float speed = 0;         // u/s between the last two reports
    float vel[2] = {};       // the same as a velocity (x, y)
    DWORD state_at = 0, removed_at = 0;
    int32_t last_health = -1;          // puppet: health last applied or seen
    bool dead_reported = false;
    float last_pos[3] = {};            // owner: where it was last seen alive
    bool going = false;                // puppet: a goto objective is set, to goto_xyz
    float goto_xyz[3] = {};
};
std::map<uint32_t, AmbPed> amb_peds;
struct OfferedPed { DWORD sent; int32_t model; float xyz[3]; };
std::map<int32_t, OfferedPed> offered_peds;   // local handle -> offer

void read_state(AmbPed& e, const uint8_t* s) {   // f32 x, y, z, heading, i32 health, u8 flags
    float xyz[3];
    std::memcpy(xyz, s, 12);
    const DWORD now = GetTickCount();
    if (e.state_at && now > e.state_at) {
        const float dx = xyz[0] - e.xyz[0], dy = xyz[1] - e.xyz[1], dt = float(now - e.state_at) / 1000.0f;
        e.speed = std::sqrt(dx * dx + dy * dy) / dt;
        if (e.speed > 12.0f) e.speed = 0, e.vel[0] = e.vel[1] = 0;   // a jump (warp, respawn), not a walk
        else e.vel[0] = dx / dt, e.vel[1] = dy / dt;
    }
    e.state_at = now;
    std::memcpy(e.xyz, xyz, 12);
    std::memcpy(&e.heading, s + 12, 4);
    std::memcpy(&e.health, s + 16, 4);
    e.flags = s[20];
}

void delete_char(int32_t h) { scm_run(ScmCode(0x009B).i(h)); }   // DELETE_CHAR

void on_ambient_ped_ack(const uint8_t* p, uint32_t n) {
    if (n < 8) return;
    int32_t h;
    uint32_t key;
    std::memcpy(&h, p, 4), std::memcpy(&key, p + 4, 4);
    auto it = offered_peds.find(h);
    const int32_t model = it != offered_peds.end() ? it->second.model : 0;
    float offered_at[3] = {};
    if (it != offered_peds.end()) std::memcpy(offered_at, it->second.xyz, 12), offered_peds.erase(it);
    const bool exists = ped_command(0x056D, h) == 1;   // DOES_CHAR_EXIST
    if (!key) {
        if (exists) delete_char(h);
        return;
    }
    // A ped gone or dead during the round trip keeps its handle: the owner branch
    // then reports it gone (or its body) at the offer's spot, not at 0,0,0.
    AmbPed& e = amb_peds[key];
    e.handle = h;
    e.model = model;
    e.owner = true;
    e.removed = false;
    std::memcpy(e.xyz, offered_at, 12), std::memcpy(e.last_pos, offered_at, 12);
    const PedRead r = exists ? read_ped(h) : PedRead();
    if (r.ok && !r.dead) std::memcpy(e.xyz, r.xyz, 12), std::memcpy(e.last_pos, r.xyz, 12), e.heading = r.heading, e.health = r.health;
    static int logged = 0;
    if (logged < 30 && ++logged) {
        char text[96];
        std::snprintf(text, sizeof text, "ambient ped: local 0x%X is key %u, ours", unsigned(h), key);
        log(text);
    }
}

void on_ambient_ped_set(const uint8_t* p, uint32_t n) {   // u32 seq, u32 key, i32 model, u8 owner, state
    if (n < 13 + 21) return;
    uint32_t seq, key;
    int32_t model;
    std::memcpy(&seq, p, 4), std::memcpy(&key, p + 4, 4), std::memcpy(&model, p + 8, 4);
    const bool owner = p[12] != 0;
    AmbPed& e = amb_peds[key];
    if (e.seq >= seq) return;   // older than what we have
    e.seq = seq;
    e.model = model;
    e.removed = false;
    read_state(e, p + 13);
    if (owner && !e.owner && e.handle != -1) scm_run(ScmCode(0x01C2).i(e.handle));   // MARK_CHAR_AS_NO_LONGER_NEEDED: AI from now on
    if (!owner && e.owner && e.handle != -1) delete_char(e.handle), e.handle = -1;   // a puppet replaces it next frame
    if (owner != e.owner) {
        static int logged = 0;
        if (logged < 50 && ++logged) {
            char text[96];
            std::snprintf(text, sizeof text, "ambient ped: key %u %s (model %d)", key, owner ? "is ours now" : "is a puppet now", model);
            log(text);
        }
    }
    e.owner = owner;
    e.going = false;
}

void on_ambient_ped_states(const uint8_t* p, uint32_t n) {   // u32 seq, u8 count, per ped u32 key + state
    if (n < 5 || n != 5 + p[4] * 25u) return;
    uint32_t seq;
    std::memcpy(&seq, p, 4);
    for (int i = 0; i < p[4]; ++i) {
        const uint8_t* s = p + 5 + i * 25;
        uint32_t key;
        std::memcpy(&key, s, 4);
        auto it = amb_peds.find(key);
        if (it == amb_peds.end() || it->second.removed || it->second.owner || it->second.seq >= seq) continue;
        it->second.seq = seq;
        read_state(it->second, s + 4);
    }
}

void on_ambient_ped_remove(const uint8_t* p, uint32_t n) {
    if (n < 8) return;
    uint32_t seq, key;
    std::memcpy(&seq, p, 4), std::memcpy(&key, p + 4, 4);
    AmbPed& e = amb_peds[key];
    if (e.seq >= seq) return;
    e.seq = seq;
    if (e.handle != -1) delete_char(e.handle);
    e.handle = -1;
    e.removed = true;
    e.removed_at = GetTickCount();
}

void on_ambient_ped_damage(const uint8_t* p, uint32_t n) {   // we own these: u8 count, per ped u32 key, i32 damage, u8 dead
    if (n < 1 || n != 1 + p[0] * 9u) return;
    for (int i = 0; i < p[0]; ++i) {
        const uint8_t* s = p + 1 + i * 9;
        uint32_t key;
        int32_t damage;
        std::memcpy(&key, s, 4), std::memcpy(&damage, s + 4, 4);
        auto it = amb_peds.find(key);
        if (it == amb_peds.end() || !it->second.owner || it->second.handle == -1) continue;
        const PedRead r = read_ped(it->second.handle);
        if (!r.ok || r.dead) continue;
        const int32_t health = s[8] ? 0 : r.health - damage;
        set_health(it->second.handle, health > 0 ? health : 0);
    }
}

// Handles of the ped pool's peds marked 0xFFFF, with their model.
void marked_peds_guarded(int32_t* handles, int16_t* models, int& count, int max) {   // plain frame for __try
    count = 0;
    __try {
        PedPool pp;
        if (!ped_pool(pp)) return;
        auto flags = pp.flags;
        for (int32_t i = 0; i < pp.count && count < max; ++i) {
            if (flags[i] & 0x80) continue;
            const uintptr_t ped = pp.entries + i * pp.size;
            if (*reinterpret_cast<const uint16_t*>(ped + 0x36A) != 0xFFFF) continue;
            handles[count] = i << 8 | flags[i];
            models[count] = *reinterpret_cast<const int16_t*>(ped + 0x5C);
            ++count;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        count = 0;
    }
}

// The ped of remote VC:MP player `id` (+0x36A holds id + 1; 0 is our own player),
// or -1: then `id` is us (or not streamed in) and the caller uses player_char().
int32_t player_ped_guarded(uint16_t id) {   // plain frame for __try
    __try {
        PedPool pp;
        if (!ped_pool(pp)) return -1;
        for (int32_t i = 0; i < pp.count; ++i)
            if (!(pp.flags[i] & 0x80) && *reinterpret_cast<const uint16_t*>(pp.entries + i * pp.size + 0x36A) == id + 1) return i << 8 | pp.flags[i];
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return -1;
}

// Every remote VC:MP player's ped streamed into our game (+0x36A = id + 1, ids 0..999).
void remote_player_peds_guarded(int32_t* peds, uint16_t* ids, int& count, int max) {   // plain frame for __try
    count = 0;
    __try {
        PedPool pp;
        if (!ped_pool(pp)) return;
        for (int32_t i = 0; i < pp.count && count < max; ++i) {
            if (pp.flags[i] & 0x80) continue;
            const uint16_t v = *reinterpret_cast<const uint16_t*>(pp.entries + i * pp.size + 0x36A);
            if (v >= 1 && v <= 1000) peds[count] = i << 8 | pp.flags[i], ids[count] = uint16_t(v - 1), ++count;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        count = 0;
    }
}

// A puppet for `e` at its reported spot, once its model is loaded. False while waiting.
bool make_puppet(uint32_t key, AmbPed& e) {
    bool loaded = false;
    if (!scm_run(ScmCode(0x0248).i(e.model), nullptr, 0, &loaded)) return false;   // HAS_MODEL_LOADED
    if (!loaded) {
        scm_run(ScmCode(0x0247).i(e.model));   // REQUEST_MODEL (again each frame is harmless)
        return false;
    }
    int32_t h = -1;
    // CREATE_CHAR adds the centre-to-base distance; the reported z is the centre.
    // ponytail: ped type 4 (civilian male) for every model; the model's own type is
    // in CPedModelInfo, which only a hardcoded address reaches. Cops are not synced.
    if (!scm_run(ScmCode(0x009A).i(4).i(e.model).f(e.xyz[0]).f(e.xyz[1]).f(e.xyz[2] - 1.0f).out(0), &h, 1) || h == -1) return false;
    mark_script_ped(h);
    scm_run(ScmCode(0x0249).i(e.model));            // MARK_MODEL_AS_NO_LONGER_NEEDED
    scm_run(ScmCode(0x0173).i(h).f(e.heading));     // SET_CHAR_HEADING
    e.handle = h;
    e.going = false;
    e.dead_reported = false;
    if (e.owner) {
        scm_run(ScmCode(0x01C2).i(h));   // MARK_CHAR_AS_NO_LONGER_NEEDED
    } else {
        scm_run(ScmCode(0x01ED).i(h));   // CLEAR_CHAR_THREAT_SEARCH: a puppet does not react on its own
        if (e.health > 0 && e.health < 100) set_health(h, e.health);
    }
    e.last_health = e.health;
    static int logged = 0;
    if (logged < 30 && ++logged) {
        char text[112];
        std::snprintf(text, sizeof text, "ambient ped: key %u created here as 0x%X (model %d, %s)", key, unsigned(h), e.model,
                      e.owner ? "ours" : "puppet");
        log(text);
    }
    return true;
}

// Steers a puppet to the owner's last reported state; collects the damage it took here.
void steer_puppet(uint32_t key, AmbPed& e, std::string& damage, int& n_damage) {
    const PedRead r = read_ped(e.handle);
    if (!r.ok) {
        if (ped_command(0x056D, e.handle) != 1) e.handle = -1;   // DOES_CHAR_EXIST: gone (it should not be); make it again
        return;
    }
    const int32_t seen = r.dead ? 0 : r.health;
    if (e.last_health >= 0 && (seen < e.last_health || (r.dead && !e.dead_reported)) && n_damage < 255) {
        const int32_t lost = e.last_health - seen;
        const uint8_t dead = r.dead;
        append(damage, &key, 4), append(damage, &lost, 4), append(damage, &dead, 1);
        ++n_damage;
    }
    e.last_health = seen;
    if (r.dead) {
        e.dead_reported = true;
        return;
    }
    if (e.flags & 1) {
        set_health(e.handle, 0);
        e.last_health = 0, e.dead_reported = true;
        return;
    }
    if (e.health > 0 && e.health != r.health) set_health(e.handle, e.health), e.last_health = e.health;
    if (e.flags & 2 || r.in_car) return;   // ponytail: a ped in a car is not followed
    steer_to(e.handle, r, e.xyz, e.vel, e.speed, e.state_at, e.heading, e.going, e.goto_xyz);
}

bool tracked_ped(int32_t h, int32_t player) {
    if (h == player || offered_peds.count(h)) return true;
    for (const auto& [key, e] : amb_peds)
        if (e.handle == h) return true;
    for (const CreatedPed& ped : created_peds)
        if (ped.handle == h) return true;
    for (const auto& [id, driver] : ambient_drivers)
        if (driver == h) return true;
    return false;
}

void amb_peds_counts(int& owned, int& puppets, int& waiting) {
    owned = puppets = waiting = 0;
    for (const auto& [key, e] : amb_peds)
        if (!e.removed) ++(e.handle == -1 ? waiting : e.owner ? owned : puppets);
}

void ambient_peds_frame() {   // every 250 ms while ambient is on
    static DWORD next = 0;
    if (GetTickCount() < next) return;
    next = GetTickCount() + 250;
    const DWORD now = GetTickCount();
    std::string states(1, '\0'), damage(1, '\0');
    int n_states = 0, n_damage = 0, made = 0;
    for (auto it = amb_peds.begin(); it != amb_peds.end();) {
        const uint32_t key = it->first;
        AmbPed& e = it->second;
        if (e.removed) {
            it = now - e.removed_at > 30000 ? amb_peds.erase(it) : std::next(it);
            continue;
        }
        if (e.handle == -1) {
            if (!e.owner && (e.flags & 1)) {   // a dead ped we never had: no body here
                ++it;
                continue;
            }
            if (made >= 4 || !make_puppet(key, e) || (++made, !e.owner)) {
                ++it;
                continue;
            }
        }
        if (!e.owner) {
            steer_puppet(key, e, damage, n_damage);
            ++it;
            continue;
        }
        uint8_t flags = 0;
        PedRead r;
        if (ped_command(0x056D, e.handle) != 1) {   // DOES_CHAR_EXIST: GTA removed it
            flags = 4;
        } else {
            r = read_ped(e.handle);
            if (!r.ok) {
                ++it;
                continue;
            }
            flags = r.dead ? 1 : r.in_car ? 2 : 0;
            if (!r.dead) std::memcpy(e.last_pos, r.xyz, 12);
            if (r.dead && !e.dead_reported) {
                // What SP's CPed::SetDead drops for a random ped (SP CreateDeadPedWeaponPickups /
                // CreateDeadPedMoney; its m_nPedMoney is random % 25, 23 meaning 400): GTA's own
                // pickups do not appear under VC:MP, so the server makes them (2026-09-26: "peds
                // never drop money"). Key 0x40000000 | key: an ambient ped, any owner may send it.
                e.dead_reported = true;
                int32_t money = std::rand() % 25;
                if (money == 23) money = 400;
                ped_drop_for(e.handle, 0x40000000u | key, nullptr, money, e.model <= 6);
            }
        }
        if (n_states < 150) {
            const int32_t health = r.dead ? 0 : r.health;
            // read_ped reads no position for a dead ped: a body reported at 0,0,0 had
            // no player near on the server, which removed it from every game, the
            // owner's too (2026-09-29, "killed peds vanish at once").
            append(states, &key, 4), append(states, r.dead ? e.last_pos : r.xyz, 12), append(states, &r.heading, 4), append(states, &health, 4);
            append(states, &flags, 1);
            ++n_states;
        }
        if (flags & 4) e.removed = true, e.removed_at = now, e.handle = -1;
        ++it;
    }
    if (n_states) states[0] = char(n_states), send_message(coop_protocol::AMBIENT_PED_STATES, states);
    if (n_damage) damage[0] = char(n_damage), send_message(coop_protocol::AMBIENT_PED_DAMAGE, damage);
    // Offer what GTA generated since, a few per frame.
    for (auto it = offered_peds.begin(); it != offered_peds.end();)   // no ack in 5 s: may be offered again
        it = now - it->second.sent > 5000 ? offered_peds.erase(it) : std::next(it);
    // A follower generates only for a pursuit (set_generation): its new peds but
    // the foot cops (models 1..6) are deleted at once, as its new cars are.
    if (!coop_leader && !generating) return;
    int32_t handles[160];
    int16_t models[160];
    int count;
    marked_peds_guarded(handles, models, count, 160);
    const int32_t player = player_char();
    int offers = 0;
    for (int k = 0; k < count && offers < 3; ++k) {
        const int32_t h = handles[k];
        if (models[k] < 7 || tracked_ped(h, player)) continue;   // 1..6: cops and the other services (S4)
        const PedRead r = read_ped(h);
        if (!coop_leader) {
            // ponytail: CPopulation refills to its cap every frame, so a wanted
            // follower churns through create/delete; lower its ped cap if that costs frames.
            if (r.ok && !r.in_car) {
                delete_char(h);
                static int logged = 0;
                if (logged < 10 && ++logged) log(("ambient ped: follower's own ped (model " + std::to_string(models[k]) + ") deleted").c_str());
            }
            continue;
        }
        if (!r.ok || r.dead || r.in_car) continue;
        std::string msg;
        const int32_t model = models[k];
        append(msg, &h, 4), append(msg, &model, 4), append(msg, r.xyz, 12), append(msg, &r.heading, 4);
        send_message(coop_protocol::AMBIENT_PED, msg);
        offered_peds[h] = {now, model, {r.xyz[0], r.xyz[1], r.xyz[2]}};
        ++offers;
    }
}

// The story's splash (LOAD_SPLASH_SCREEN) is shown by fades while the fade
// colour is 2 2 2, but during loading the game replaces the splash texture
// (e.g. the island change loads splash1-3), so it is put back on every message
// from the server while splash mode is on. LoadSplash (0x4A6E80, cdecl) only
// reloads when the name differs.
char story_splash[9] = {};
bool splash_mode = false;

void restore_splash_guarded(const char* name) {   // no C++ objects here: __try needs a plain frame
    __try {
        reinterpret_cast<void*(__cdecl*)(const char*)>(0x4A6E80)(name);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        splash_mode = false;
    }
}

void restore_splash() {
    if (splash_mode && story_splash[0]) restore_splash_guarded(story_splash);
}

// CUTSCENE_RESET (debug start): CLEAR_CUTSCENE, and CCutsceneMgr::ms_wasCutsceneSkipped
// back to false (WAS_CUTSCENE_SKIPPED case 0x630262: `cmp byte [flag], 0` at 0x630264);
// the game only resets it when the next cutscene loads.
void clear_skip_flag_guarded() {   // no C++ objects here: __try needs a plain frame
    __try {
        uintptr_t a;
        std::memcpy(&a, reinterpret_cast<void*>(0x630266), 4);
        *reinterpret_cast<uint8_t*>(a) = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void reset_cutscene() {
    const uint8_t clear[8] = {0xEA, 0x02};
    uint8_t script[0x88] = {};
    if (!is_gta_10() || !run_command(script, clear)) return;
    clear_skip_flag_guarded();
    clear_widescreen();
    area_override = -1;
    write_vcmp_area(0);
    remove_buildings_not_in_area(0);
    level_override = -1;
    splash_mode = false;
    cutscene_on = false;
    log("cutscene reset (debug start)");
}

// ---- saves (M6 S4) -------------------------------------------------------------
// SAVE_CHUNK / SAVE_DONE / LOAD_REQUEST / LOAD_CHUNK (shared/coop_protocol.hpp,
// docs/SAVES_RESEARCH.md §4): the server's saves, kept in coop_saves\ next to
// vccoop_log.txt. Never the single-player User Files folder.

std::string saves_dir() {
    char path[MAX_PATH];
    DWORD n = GetModuleFileNameA(real, path, MAX_PATH);
    std::string dir(path, n);
    return dir.substr(0, dir.find_last_of("\\/") + 1) + "coop_saves\\";
}

bool save_name_ok(const std::string& s) {   // the server's rule: no path can hide in it
    if (s.empty() || s.size() > 40) return false;
    for (char c : s)
        if (!std::isalnum(uint8_t(c)) && c != '-' && c != '_') return false;
    return true;
}

struct SaveInbox {
    std::string name, data;
    uint32_t got = 0;
};
std::map<uint32_t, SaveInbox> save_inbox;   // by save id

void save_done(uint32_t id, bool ok, const std::string& text) {
    std::string reply(4, '\0');
    std::memcpy(&reply[0], &id, 4);
    reply += char(ok);
    reply += text;
    send_message(coop_protocol::SAVE_DONE, reply);
    log(((ok ? "save stored: " : "save not stored: ") + text).c_str());
}

void on_save_chunk(const uint8_t* p, uint32_t n) {   // u32 id, u32 total, u32 offset, u8 len, name, bytes
    if (n < 13 || n < 13u + p[12]) return;
    uint32_t id, total, off;
    std::memcpy(&id, p, 4), std::memcpy(&total, p + 4, 4), std::memcpy(&off, p + 8, 4);
    const std::string name(reinterpret_cast<const char*>(p + 13), p[12]);
    const uint32_t len = n - 13 - p[12];
    SaveInbox& in = save_inbox[id];
    if (in.data.empty() && total > 0 && total <= (1u << 20)) in.name = name, in.data.resize(total);   // checked before the resize
    if (!save_name_ok(name) || total == 0 || total > (1u << 20) || total != in.data.size() || off > total || len > total - off) {
        save_inbox.erase(id);
        return save_done(id, false, "a bad chunk");
    }
    std::memcpy(&in.data[off], p + 13 + p[12], len);
    if ((in.got += len) < total) return;
    const std::string dir = saves_dir(), path = dir + name + ".vccs", tmp = path + ".tmp";
    CreateDirectoryA(dir.c_str(), nullptr);
    FILE* f = std::fopen(tmp.c_str(), "wb");
    bool ok = f && std::fwrite(in.data.data(), 1, in.data.size(), f) == in.data.size();
    if (f) ok &= std::fclose(f) == 0;
    ok = ok && MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
    save_inbox.erase(id);
    save_done(id, ok, ok ? path : "cannot write " + path);
}

void on_load_request(const uint8_t* p, uint32_t n) {   // u32 request, NAME (empty = the newest)
    if (n < 4) return;
    uint32_t req;
    std::memcpy(&req, p, 4);
    std::string name(reinterpret_cast<const char*>(p + 4), n - 4), err;
    const std::string dir = saves_dir();
    if (name.empty()) {   // the newest .vccs by write time
        WIN32_FIND_DATAA fd;
        FILETIME best{};
        HANDLE h = FindFirstFileA((dir + "*.vccs").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (CompareFileTime(&fd.ftLastWriteTime, &best) > 0) best = fd.ftLastWriteTime, name = fd.cFileName;
            } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
        if (name.size() > 5) name.resize(name.size() - 5);
        if (name.empty()) err = "no coop save in " + dir;
    }
    std::string data;
    if (err.empty() && !save_name_ok(name)) err = "bad save name '" + name + "'";
    if (err.empty()) {
        FILE* f = std::fopen((dir + name + ".vccs").c_str(), "rb");
        if (!f) {
            err = "no " + dir + name + ".vccs";
        } else {
            char buf[4096];
            for (size_t k; (k = std::fread(buf, 1, sizeof buf, f)) > 0 && data.size() <= (1u << 20);) data.append(buf, k);
            std::fclose(f);
            if (data.empty() || data.size() > (1u << 20)) err = name + ".vccs is empty or too big";
        }
    }
    std::string head(12, '\0');
    std::memcpy(&head[0], &req, 4);
    if (!err.empty()) {   // total 0: the reason
        send_message(coop_protocol::LOAD_CHUNK, head + err);
        log(("load request: " + err).c_str());
        return;
    }
    const uint32_t total = uint32_t(data.size());
    std::memcpy(&head[4], &total, 4);
    // ponytail: every chunk at once (~18 for a coop save); RakNet queues them.
    // Pace them per frame if a real client shows the burst hurts.
    for (uint32_t off = 0; off < total; off += 4000) {
        std::memcpy(&head[8], &off, 4);
        send_message(coop_protocol::LOAD_CHUNK, head + data.substr(off, 4000));
    }
    log(("load request: sent " + name + ".vccs, " + std::to_string(total) + " bytes").c_str());
}

// ---- /clienttest probes (CLIENT_PROBE) ----------------------------------------
// What the hooked game code does, which no SCM command shows.
uintptr_t site_target(uintptr_t at) {   // where the call/jmp rel32 at `at` goes
    int32_t rel;
    std::memcpy(&rel, reinterpret_cast<const void*>(at + 1), 4);
    return at + 5 + rel;
}

// PROBE_BLIP: the blip's radar table entry, then its entity looked up the way
// Draw3dMarkers does it: ecx from the case's own `mov ecx, [pool]` (7 bytes
// before the call), then the live call at the site -- whatever the game would
// run this frame (our stub, VC:MP's lookup). GetAt on the same pool is the
// expected answer. DrawBlips' sites jump back into the game, so for those only
// the jump target is checked (mask). v: see coop_protocol::PROBE_BLIP.
void probe_blip_guarded(int32_t blip, int32_t* v) {   // plain frame for __try
    v[0] = 0, v[1] = v[2] = v[3] = -1, v[4] = v[5] = 0;
    __try {
        for (int i = 0; i < 4; ++i)
            if (blip_stub_entry[i] && site_target(BLIP_LOOKUP_SITES[i].at) == blip_stub_entry[i]) v[5] |= 1 << i;
        auto cmp = reinterpret_cast<const uint8_t*>(RADAR_IN_USE_CMP);
        const int32_t index = blip & 0xFFFF;
        if (cmp[0] != 0x80 || cmp[1] != 0xBD || index >= NUM_RADAR_BLIPS) return;
        uint32_t disp;
        std::memcpy(&disp, cmp + 2, 4);
        auto trace = reinterpret_cast<const uint8_t*>(uintptr_t(disp - RADAR_TRACE_IN_USE)) + index * RADAR_TRACE_SIZE;
        v[0] = trace[RADAR_TRACE_IN_USE] && *reinterpret_cast<const uint16_t*>(trace + RADAR_TRACE_BLIP_INDEX) == uint16_t(uint32_t(blip) >> 16);
        std::memcpy(&v[1], trace + RADAR_TRACE_BLIP_TYPE, 4);
        std::memcpy(&v[2], trace + RADAR_TRACE_ENTITY_HANDLE, 4);
        if (v[1] != BLIP_CAR && v[1] != BLIP_CHAR) return;
        const uintptr_t call = BLIP_LOOKUP_SITES[v[1] == BLIP_CAR ? 0 : 1].at;
        auto mov = reinterpret_cast<const uint8_t*>(call - 7);
        if (mov[0] != 0x8B || mov[1] != 0x0D || mov[7] != 0xE8) return;
        uintptr_t holder;
        std::memcpy(&holder, mov + 2, 4);
        void* pool = *reinterpret_cast<void**>(holder);
        using Lookup = void*(__fastcall*)(void* pool, void* edx, int32_t handle);
        void* live = reinterpret_cast<Lookup>(site_target(call))(pool, nullptr, v[2]);
        void* own = reinterpret_cast<Lookup>(v[1] == BLIP_CAR ? 0x451C70 : 0x451CB0)(pool, nullptr, v[2]);   // CVehiclePool/CPedPool::GetAt
        v[4] = own != nullptr;
        v[3] = !live ? 0 : live == own ? 1 : 2;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        v[3] = -1;
    }
}

// PROBE_DAMAGE: CPed::InflictDamage (0x525B20, thiscall, ret 0x14) called at the
// exe's entry, so VC:MP's jump and install_damage_hook's stub run as for a real
// hit. Attacker this client's player ped, WEAPONTYPE_COLT45 (17), PEDPIECE_TORSO
// (0), direction 0 (the game's enum values).
void probe_damage_guarded(uintptr_t ped, uintptr_t attacker, float damage, int32_t* v) {   // plain frame for __try
    v[0] = v[1] = v[2] = -1;
    const uint32_t offset = ped_health_offset();
    if (!ped || !offset) return;
    __try {
        auto health = reinterpret_cast<const float*>(ped + offset);
        v[1] = int32_t(*health);
        using InflictDamage = bool(__fastcall*)(uintptr_t ped, void* edx, uintptr_t by, int32_t weapon, float damage, int32_t piece, uint8_t direction);
        v[0] = reinterpret_cast<InflictDamage>(0x525B20)(ped, nullptr, attacker, 17, damage, 0, 0);
        v[2] = int32_t(*health);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        v[0] = -1;
    }
}

void client_probe(const uint8_t* p, uint32_t size) {   // CLIENT_PROBE: u32 request, u8 kind, i32 a, i32 b
    if (size < 13 || !is_gta_10()) return;
    int32_t a, b, v[6];
    std::memcpy(&a, p + 5, 4);
    std::memcpy(&b, p + 9, 4);
    int n;
    char text[160];
    if (p[4] == coop_protocol::PROBE_BLIP) {
        probe_blip_guarded(a, v);
        n = 6;
        std::snprintf(text, sizeof text, "probe blip 0x%X: live %d, type %d, entity 0x%X, 3D lookup %d, GetAt %d, hooked sites 0x%X",
                      unsigned(a), v[0], v[1], unsigned(v[2]), v[3], v[4], v[5]);
    } else if (p[4] == coop_protocol::PROBE_DAMAGE) {
        const int32_t me = player_char();
        probe_damage_guarded(ped_pointer_guarded(a), me >= 0 ? ped_pointer_guarded(me) : 0, float(b), v);
        n = 3;
        std::snprintf(text, sizeof text, "probe damage ped 0x%X by %d: InflictDamage %d, health %d -> %d", unsigned(a), b, v[0], v[1], v[2]);
    } else {
        return;
    }
    log(text);
    std::string reply(reinterpret_cast<const char*>(p), 5);   // request, kind
    reply += char(n);
    reply.append(reinterpret_cast<const char*>(v), 4 * n);
    send_message(coop_protocol::PROBE_RESULT, reply);
}

// ---- onscreen clocks and counters (ONSCREEN) -----------------------------------
// The server counts them in its own globals and sends the values twice a second;
// each goes into the same global of our ScriptSpace (no script runs here), and
// GTA's own onscreen timer/counter shows it (2026-09-26: Road Kill had no timer).
struct Onscreen { uint8_t kind, type; char label[9]; };
std::map<uint16_t, Onscreen> onscreen;   // global byte offset -> what shows it

bool write_global_guarded(uint16_t offset, int32_t value) {   // plain frame for __try
    __try {
        *reinterpret_cast<int32_t*>(SCRIPT_SPACE + offset) = value;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void hide_onscreen(uint16_t offset, const Onscreen& o) {
    scm_run(ScmCode(o.kind == 2 ? 0x0151 : 0x014F).g(offset));   // CLEAR_ONSCREEN_COUNTER / CLEAR_ONSCREEN_TIMER
}

void on_onscreen(const uint8_t* p, uint32_t n) {
    if (n < 2 || n != 2 + p[1] * 16u) return;
    std::map<uint16_t, Onscreen> now;
    for (int i = 0; i < p[1]; ++i) {
        const uint8_t* s = p + 2 + i * 16;
        const uint16_t offset = uint16_t(s[1] | s[2] << 8);
        int32_t value;
        std::memcpy(&value, s + 3, 4);
        Onscreen o = {s[0], uint8_t(s[7] & 0x0F), {}};
        const int slot = s[7] >> 4;   // DISPLAY_NTH_ONSCREEN_COUNTER's slot - 1 (GENERL3: Diaz's and Lance's bars)
        std::memcpy(o.label, s + 8, 8);
        write_global_guarded(offset, value);
        auto old = onscreen.find(offset);
        if (old != onscreen.end() && (old->second.kind == 2) != (o.kind == 2)) hide_onscreen(offset, old->second), old = onscreen.end();
        if (old == onscreen.end()) {
            bool ok;
            if (o.kind == 2)
                // SP AddCounter keeps the first counter of a slot: without the slot a
                // second bar vanished (2026-09-29).
                ok = o.label[0] ? scm_run(ScmCode(0x04F7).g(offset).i(o.type).i(slot + 1).t(o.label))   // DISPLAY_NTH_ONSCREEN_COUNTER_WITH_STRING
                                : scm_run(ScmCode(0x0150).g(offset).i(o.type));                         // DISPLAY_ONSCREEN_COUNTER
            else
                ok = o.label[0] ? scm_run(ScmCode(0x03C3).g(offset).i(o.kind == 0).t(o.label))   // DISPLAY_ONSCREEN_TIMER_WITH_STRING
                                : scm_run(ScmCode(0x014E).g(offset).i(o.kind == 0));             // DISPLAY_ONSCREEN_TIMER
            char text[112];
            std::snprintf(text, sizeof text, "onscreen: %s at global 0x%X ('%s', value %d) %s", o.kind == 2 ? "counter" : "clock",
                          offset, o.label, value, ok ? "shown" : "FAULTED");
            log(text);
        }
        now[offset] = o;
    }
    for (const auto& [offset, o] : onscreen)
        if (!now.count(offset)) hide_onscreen(offset, o);
    onscreen = std::move(now);
    static bool frozen = false;
    if ((p[0] != 0) != frozen) frozen = p[0] != 0, scm_run(ScmCode(0x0396).i(p[0]));   // FREEZE_ONSCREEN_TIMER
}

// ---- stand-in cars (STANDIN_STATE / STANDIN_DROP) -----------------------------
// VC:MP sends a server vehicle to this client only near its player; a story car
// made far away (ASSIN1 "Road Kill": the target's car) was missing, so
// CREATE_CHAR_INSIDE_CAR was never answered and the target never existed
// (2026-09-26). A command that seats an AI ped in a server vehicle this game
// does not have makes a local stand-in (CREATE_CAR at the server's position)
// and runs there; later commands on that server vehicle use the stand-in. The
// leader reports it twice a second; the server hides its own vehicle and
// follows. ponytail: only for commands that seat an AI ped (a car the player
// must enter stays VC:MP's); other clients' stand-ins drive on their own.
std::map<int32_t, int32_t> standins;   // server handle (VEHICLE_HANDLE_BASE + id) -> local car
// The stand-in's model stays requested while it lives: VC:MP's memory-pressure
// unloader (vcmp+0xDE1D0) calls CStreaming::RemoveModel on any vehicle
// model whose streaming flags lack DONT_REMOVE/SCRIPT_OWNED, cars still using it
// or not (a Road Kill crash in RW frame sync, measured).
std::map<int32_t, int32_t> standin_models;   // server handle -> model
// Car-AI commands a stand-in got, run again on the real car at the swap back.
std::map<int32_t, std::map<uint16_t, std::vector<uint8_t>>> standin_ai;   // server handle -> opcode -> EXEC payload
const std::set<uint16_t> CAR_AI = {0x00A7, 0x02C2, 0x00A8, 0x00AD, 0x00AE, 0x00AF, 0x00A9, 0x03A2, 0x0423, 0x04E0,
                                   0x053F, 0x02AA, 0x01EC, 0x0508, 0x0519, 0x020A, 0x0397, 0x04BA};

void keep_standin_models() {
    for (const auto& [sh, model] : standin_models) scm_run(ScmCode(0x0247).i(model));   // REQUEST_MODEL (loaded: sets the flag)
}

void forget_standin(int32_t server_handle) {
    auto it = standin_models.find(server_handle);
    if (it == standin_models.end()) return;
    const int32_t model = it->second;
    standin_models.erase(it);
    for (const auto& [sh, m] : standin_models)
        if (m == model) return;
    scm_run(ScmCode(0x0249).i(model));   // MARK_MODEL_AS_NO_LONGER_NEEDED
}

bool is_standin(int32_t car) {
    for (const auto& [sh, h] : standins)
        if (h == car) return true;
    return false;
}

int32_t standin_server_handle(int32_t car) {   // the server handle a stand-in stands for, or -1
    for (const auto& [sh, h] : standins)
        if (h == car) return sh;
    return -1;
}

int32_t standin_of(int32_t server_handle) {
    auto it = standins.find(server_handle);
    if (it == standins.end()) return -1;
    bool dead = true;
    if (scm_run(ScmCode(0x0119).i(it->second), nullptr, 0, &dead) && !dead) return it->second;   // IS_CAR_DEAD (a deleted car reads dead)
    return -1;
}

int32_t make_standin(int32_t server_handle, int32_t model, const float* xyz) {
    int32_t h = -1;
    const bool ok = scm_run(ScmCode(0x0247).i(model)) && scm_run(ScmCode(0x038B)) &&    // REQUEST_MODEL, LOAD_ALL_MODELS_NOW
                    scm_run(ScmCode(0x00A5).i(model).f(xyz[0]).f(xyz[1]).f(xyz[2]).out(0), &h, 1) && h != -1;   // CREATE_CAR
    char text[160];
    std::snprintf(text, sizeof text, "stand-in: server vehicle %d (model %d at %.0f %.0f %.0f) is not here; %s 0x%X",
                  server_handle - VEHICLE_HANDLE_BASE, model, xyz[0], xyz[1], xyz[2], ok ? "made a local car" : "could NOT make a car", unsigned(h));
    log(text);
    if (!ok) {
        scm_run(ScmCode(0x0249).i(model));   // MARK_MODEL_AS_NO_LONGER_NEEDED
        return -1;
    }
    standins[server_handle] = h;
    standin_models[server_handle] = model;
    return h;
}

void drop_standin(int32_t server_handle) {
    auto it = standins.find(server_handle);
    if (it == standins.end()) return;
    scm_run(ScmCode(0x00A6).i(it->second));   // DELETE_CAR
    standins.erase(it);
    standin_ai.erase(server_handle);
    forget_standin(server_handle);
}

void release_standins() {   // MISSION_CLEANUP: GTA's own traffic from now on
    for (const auto& [sh, h] : standins) scm_run(ScmCode(0x01C3).i(h));   // MARK_CAR_AS_NO_LONGER_NEEDED
    standins.clear();
    standin_ai.clear();
    while (!standin_models.empty()) forget_standin(standin_models.begin()->first);
}

// Swap back (2026-09-28, LAWYER2's first try: Lance's Infernus became a stand-in,
// the server hid the real one, and nobody could get in). Once VC:MP streams the
// real car in -- the server shows it again while the leader is near -- its driver
// moves over, it takes the stand-in's place and speed, the car-AI commands the
// stand-in got are run again on it, and the stand-in goes.

int32_t vehicle_by_server_id_guarded(int32_t server_handle) {   // plain frame for __try
    const int32_t id = server_handle - VEHICLE_HANDLE_BASE;
    if (uint16_t(id - 1) >= 1000) return -1;
    __try {
        auto site = reinterpret_cast<const uint8_t*>(STORE_CAR_VEHICLE_POOL);
        if (site[0] != 0x8B || site[1] != 0x0D) return -1;
        uintptr_t holder;
        std::memcpy(&holder, site + 2, 4);
        auto pool = *reinterpret_cast<const uintptr_t**>(holder);
        auto entries = reinterpret_cast<const uint8_t*>(pool[0]);
        auto flags = reinterpret_cast<const uint8_t*>(pool[1]);
        for (int32_t i = 0; i < int32_t(pool[2]); ++i)
            if (!(flags[i] & 0x80) && *reinterpret_cast<const uint16_t*>(entries + i * VEHICLE_ENTRY_SIZE + VEHICLE_SERVER_ID_OFFSET) == uint16_t(id))
                return i << 8 | flags[i];
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return -1;
}

// ---- the server's blips (BLIPS; docs/RADAR_RESEARCH.md S3-S5) --------------
// The server owns one blip table for the team; each coop client draws it with
// its own game's CRadar through the game's own blip commands, so arrows over
// entities, height triangles, scale, colours, dim, short range and the pause
// map all work as in SP. An entity blip goes on this game's copy of the entity:
// a server car through its +0x1D2 stamp (or its stand-in), a script ped through
// its shadow key. Without one here it falls back to a coord blip at the
// position the server knows, recreated when that moved 5 u. Coord kinds are
// radar icons only: their ground cylinders come from MARKERS.
struct BlipRec {
    uint32_t id;
    uint8_t kind, bits, display, colour, scale, sprite;   // kind: 0 coord, 1 contact, 2 car, 3 char, 4 coord at x,y,z
    uint32_t target;
    float x, y, z;
};
struct LocalBlip {
    BlipRec r;
    int32_t handle, entity;   // entity -1: a coord blip
};
std::vector<BlipRec> blips_wanted;
std::map<uint32_t, LocalBlip> local_blips;
bool blips_dirty = false;

void set_blips(const uint8_t* p, uint32_t size) {
    if (size < 1 || size != 1 + uint32_t(p[0]) * coop_protocol::BLIP_RECORD) {
        static bool said = false;
        if (!said) said = true, log(("blips: BLIPS of " + std::to_string(size) + " bytes does not match its count; ignored").c_str());
        return;
    }
    blips_wanted.clear();
    for (uint32_t i = 0; i < p[0]; ++i) {
        const uint8_t* q = p + 1 + i * coop_protocol::BLIP_RECORD;
        BlipRec r;
        std::memcpy(&r.id, q, 4);
        r.kind = q[4], r.bits = q[5], r.display = q[6], r.colour = q[7], r.scale = q[8], r.sprite = q[9];
        std::memcpy(&r.target, q + 12, 4);
        std::memcpy(&r.x, q + 16, 4), std::memcpy(&r.y, q + 20, 4), std::memcpy(&r.z, q + 24, 4);
        blips_wanted.push_back(r);
    }
    blips_dirty = true;
}

int32_t blip_entity(const BlipRec& r) {   // this game's handle of the blip's entity, or -1
    if (r.kind == 2) {
        const int32_t v = vehicle_by_server_id_guarded(int32_t(r.target));
        return v >= 0 ? v : standin_of(int32_t(r.target));
    }
    if (r.kind != 3) return -1;
    const CreatedPed* ped = find_ped(r.target);
    bool exists = false;
    return ped && scm_run(ScmCode(0x056D).i(ped->handle), nullptr, 0, &exists) && exists ? ped->handle : -1;   // DOES_CHAR_EXIST
}

// VC:MP drops CRadar::GetRadarTraceColour from the blip drawing (NOPs over the
// call at 0x4C56B2, a jump at 0x4C5202) and draws m_nColor as RGBA, the way its
// own blips store it, so SP's colour index 5 came out black (2026-10-01). The
// blip gets SP's RGBA for its index instead, bright or dim [SP GetRadarTraceColour].
uint32_t blip_rgba(uint8_t colour, bool dim) {
    static const uint32_t BRIGHT[] = {0x712B49FF, 0x5FA06AFF, 0x80A7F3FF, 0xE1E1E1FF, 0xFFFF00FF, 0xFF00FFFF, 0x00FFFFFF};
    static const uint32_t DIM[] = {0x7F0000FF, 0x007F00FF, 0x00007FFF, 0x7F7F7FFF, 0x7F7F00FF, 0x7F007FFF, 0x007F7FFF};
    return (dim ? DIM : BRIGHT)[colour < 7 ? colour : 4];
}

void blip_style(int32_t h, const BlipRec& r, bool on_entity) {
    scm_run(ScmCode(0x0165).i(h).i(int32_t(blip_rgba(r.colour, r.bits & 2))));   // CHANGE_BLIP_COLOUR
    scm_run(ScmCode(0x0168).i(h).i(r.scale));                                     // CHANGE_BLIP_SCALE
    scm_run(ScmCode(0x018B).i(h).i(on_entity ? r.display : r.display & 2));       // CHANGE_BLIP_DISPLAY
}

int32_t blip_create(const BlipRec& r, int32_t entity) {
    uint16_t op = 0x018A;   // ADD_BLIP_FOR_COORD: the plain coord blip and every fallback
    if (entity >= 0) op = r.kind == 2 ? 0x0186 : 0x0187;   // ADD_BLIP_FOR_CAR / CHAR
    else if (r.kind <= 1 && (r.bits & 1)) op = r.kind ? 0x0570 : 0x04CE;   // ADD_SHORT_RANGE_SPRITE_BLIP_FOR_CONTACT_POINT / _COORD
    else if (r.kind <= 1 && r.sprite) op = r.kind ? 0x02A7 : 0x02A8;       // ADD_SPRITE_BLIP_FOR_CONTACT_POINT / _COORD
    else if (r.kind == 1) op = 0x0189;                                     // ADD_BLIP_FOR_CONTACT_POINT
    ScmCode c(op);
    if (entity >= 0) c.i(entity);
    else c.f(r.x).f(r.y).f(r.z);
    if (op == 0x0570 || op == 0x04CE || op == 0x02A7 || op == 0x02A8) c.i(r.sprite);
    int32_t h = 0;
    if (!scm_run(c.out(0), &h, 1)) return 0;
    blip_style(h, r, entity >= 0);
    return h;
}

void blips_frame() {
    static DWORD next = 0;
    if (!blips_dirty && GetTickCount() < next) return;
    next = GetTickCount() + 250, blips_dirty = false;
    std::set<uint32_t> seen;
    LONG arrows = 0;
    int on_entities = 0;
    for (const BlipRec& r : blips_wanted) {
        seen.insert(r.id);
        const int32_t e = blip_entity(r);
        auto it = local_blips.find(r.id);
        bool make = it == local_blips.end();
        if (!make) {
            const BlipRec& o = it->second.r;
            const float moved = std::hypot(r.x - o.x, r.y - o.y) + std::fabs(r.z - o.z);
            make = it->second.entity != e || o.kind != r.kind || o.sprite != r.sprite || o.target != r.target ||
                   ((o.bits ^ r.bits) & 1) || (e < 0 && moved > (r.kind <= 1 ? 0.1f : 5.0f));
            if (make) {
                scm_run(ScmCode(0x0164).i(it->second.handle));   // REMOVE_BLIP (a stale handle is ignored)
            } else if (o.colour != r.colour || o.scale != r.scale || o.display != r.display || ((o.bits ^ r.bits) & 2)) {
                blip_style(it->second.handle, r, e >= 0);
                it->second.r = r;
            }
        }
        if (make) local_blips[r.id] = {r, blip_create(r, e), e};
        if (e >= 0) ++on_entities, arrows += r.display & 1;
    }
    for (auto it = local_blips.begin(); it != local_blips.end();)
        if (seen.count(it->first)) ++it;
        else scm_run(ScmCode(0x0164).i(it->second.handle)), it = local_blips.erase(it);
    blip_arrows = arrows;
    static size_t logged_n = SIZE_MAX;
    static int logged_e = -1, lines = 0;
    if ((local_blips.size() != logged_n || on_entities != logged_e) && lines < 200) {
        ++lines, logged_n = local_blips.size(), logged_e = on_entities;
        char text[96];
        std::snprintf(text, sizeof text, "blips: %zu drawn, %d on entities here, %ld arrows", logged_n, on_entities, long(arrows));
        log(text);
    }
}

bool run_command_warp_unhooked(uint8_t* script, const uint8_t* code, bool unhook);
void exec(const uint8_t* p, uint32_t size);

void swap_standins() {
    for (auto it = standins.begin(); it != standins.end();) {
        const int32_t sh = it->first, local = it->second;
        const int32_t real = vehicle_by_server_id_guarded(sh);
        if (real < 0 || real == local) {
            ++it;
            continue;
        }
        int32_t pos[3] = {}, heading = 0, speed = 0, driver = -1;
        scm_run(ScmCode(0x00AA).i(local).out(0).out(1).out(2), pos, 3);   // GET_CAR_COORDINATES
        scm_run(ScmCode(0x0174).i(local).out(0), &heading, 1);           // GET_CAR_HEADING
        scm_run(ScmCode(0x02E3).i(local).out(0), &speed, 1);             // GET_CAR_SPEED
        scm_run(ScmCode(0x046C).i(local).out(0), &driver, 1);            // GET_DRIVER_OF_CAR
        bool moved = false;
        if (driver != -1) {
            // Out of the stand-in first: WarpPedIntoCar leaves the old car's driver
            // pointer on him, and DELETE_CAR then deleted him with the stand-in
            // (2026-09-28, Road Kill: the target vanished from his bike, mission stuck).
            float p[3];
            std::memcpy(p, pos, 12);
            scm_run(ScmCode(0x0362).i(driver).f(p[0]).f(p[1]).f(p[2] + 2.0f));   // WARP_CHAR_FROM_CAR_TO_COORD
            ScmCode warp(0x036A);   // WARP_CHAR_INTO_CAR, past VC:MP's player-only hook (as exec does)
            warp.i(driver).i(real);
            uint8_t code[80] = {};
            std::memcpy(code, warp.b, warp.n);
            uint8_t script[0x88] = {};
            std::memcpy(script + 8, "coop", 5);
            int32_t seated = -1;
            moved = run_command_warp_unhooked(script, code, true) &&
                    scm_run(ScmCode(0x046C).i(real).out(0), &seated, 1) && seated == driver;   // GET_DRIVER_OF_CAR
        }
        int32_t left = -1;   // nobody may be left in the stand-in when it goes
        if (scm_run(ScmCode(0x046C).i(local).out(0), &left, 1) && left != -1) {
            static int logged = 0;
            if (logged < 5 && ++logged) log("stand-in: its driver is still in it; not swapped");
            ++it;
            continue;
        }
        scm_run(ScmCode(0x00A6).i(local));   // DELETE_CAR the stand-in
        float at[3];
        std::memcpy(at, pos, 12);
        scm_run(ScmCode(0x00AB).i(real).f(at[0]).f(at[1]).f(at[2]));   // SET_CAR_COORDINATES
        scm_run(ScmCode(0x0175).i(real).i(heading));                   // SET_CAR_HEADING (float bits)
        scm_run(ScmCode(0x04BA).i(real).i(speed));                     // SET_CAR_FORWARD_SPEED (float bits)
        it = standins.erase(it);
        forget_standin(sh);
        int replayed = 0;
        if (auto ai = standin_ai.find(sh); ai != standin_ai.end()) {
            for (auto& [op, payload] : ai->second) exec(payload.data(), uint32_t(payload.size())), ++replayed;
            standin_ai.erase(ai);
        }
        const uint16_t id = uint16_t(sh - VEHICLE_HANDLE_BASE);
        const uint8_t flags = 2;   // swapped back
        std::string out(1, char(1));
        append(out, &id, 2), append(out, pos, 12), append(out, &flags, 1);
        if (coop_leader) send_message(coop_protocol::STANDIN_STATE, out);
        char text[160];
        std::snprintf(text, sizeof text, "stand-in: server vehicle %d streamed in; driver %s, %d car-AI commands again, stand-in 0x%X deleted",
                      int(id), driver == -1 ? "none" : moved ? "moved over" : "move FAULTED", replayed, unsigned(local));
        log(text);
    }
}

void standins_frame() {   // twice a second: swap back, and the leader reports its stand-ins
    static DWORD next = 0;
    if (standins.empty() || GetTickCount() < next) return;
    next = GetTickCount() + 500;
    swap_standins();
    std::string out(1, char(0));
    int n = 0;
    for (auto it = standins.begin(); it != standins.end() && n < 255;) {
        bool dead = true;
        int32_t pos[3] = {};
        const bool alive = scm_run(ScmCode(0x0119).i(it->second), nullptr, 0, &dead) && !dead &&
                           scm_run(ScmCode(0x00AA).i(it->second).out(0).out(1).out(2), pos, 3);   // GET_CAR_COORDINATES
        const uint16_t id = uint16_t(it->first - VEHICLE_HANDLE_BASE);
        const uint8_t flags = alive ? 0 : 1;
        append(out, &id, 2), append(out, pos, 12), append(out, &flags, 1);
        ++n;
        if (!alive) forget_standin(it->first), standin_ai.erase(it->first);
        it = alive ? std::next(it) : standins.erase(it);
    }
    out[0] = char(n);
    if (coop_leader && n) send_message(coop_protocol::STANDIN_STATE, out);
}

// WARP_CHAR_INTO_CAR: VC:MP's jump over CPed::WarpPedIntoCar (0x4EF8B0) takes
// the ped for the local player and never seats a script ped (buses respawned
// forever for want of a driver). With `unhook`, the original first bytes (push
// ebx, esi, edi, ebp; mov ebp, ecx) are put back for this one command.
bool run_command_warp_unhooked(uint8_t* script, const uint8_t* code, bool unhook) {
    const uintptr_t warp = 0x4EF8B0;
    const uint8_t warp_original[6] = {0x53, 0x56, 0x57, 0x55, 0x89, 0xCD};
    uint8_t warp_hooked[6];
    std::memcpy(warp_hooked, reinterpret_cast<const void*>(warp), 6);
    // Only VC:MP's own jmp (to vcmp+0x118070, byte 5 still the disk's CD) is lifted.
    unhook = unhook && warp_hooked[0] == 0xE9 && warp_hooked[5] == 0xCD && site_target(warp) == base + 0x118070;
    if (unhook) write_code(warp, warp_original, 6);
    const bool ran = run_command(script, code);
    if (unhook) write_code(warp, warp_hooked, 6);
    return ran;
}

void exec(const uint8_t* p, uint32_t size) {
    if (size < 7 || !is_gta_10()) return;
    uint32_t request;
    uint16_t opcode;
    std::memcpy(&request, p, 4);
    std::memcpy(&opcode, p + 4, 2);
    uint8_t count = p[6];
    std::vector<uint8_t> code(p + 4, p + 6);
    std::vector<uint32_t> outs;
    int32_t first_value = 0;   // for the log
    int32_t on_standin = -1;   // the server handle of a vehicle argument that is our stand-in
    uint32_t subject_key = 0;   // argument 0's shadow key (a script ped's), if it is one
    int32_t kill_target = -2;   // ARG_NEAREST_PLAYER: the player id it chose (-2: none in this command)
    auto add = [&](const void* v, size_t n) { code.insert(code.end(), static_cast<const uint8_t*>(v), static_cast<const uint8_t*>(v) + n); };
    size_t at = 7;
    for (uint8_t i = 0; i < count; ++i) {
        if (at >= size) return;
        uint8_t kind = p[at++];
        uint32_t key = 0;
        int32_t value = 0;
        if (kind == coop_protocol::ARG_TEXT) {
            if (at + 8 > size) return;
            if (opcode == 0x044D)   // LOAD_SPLASH_SCREEN: lowercase, as the command does
                for (int k = 0; k < 8; ++k) story_splash[k] = char(std::tolower(p[at + k]));
            add(p + at, 8);
            at += 8;
            continue;
        }
        size_t need = kind == coop_protocol::ARG_SHADOW ? 8 : kind == coop_protocol::ARG_VEHICLE ? 20 : 4;
        if (at + need > size) return;
        if (kind == coop_protocol::ARG_VALUE) {
            std::memcpy(&value, p + at, 4);
            if (i == 0) first_value = value;
            if (opcode == 0x03CB && i < 3) std::memcpy(&scene_at[i], p + at, 4);   // LOAD_SCENE's point
        } else if (kind == coop_protocol::ARG_NEAREST_PLAYER) {
            // A kill order's target: the player nearest the ped (argument 0), ours or
            // a remote one streamed in here. Only the leader gets these (AI orders).
            int32_t id = -1;
            value = i > 0 ? nearest_player(first_value, id) : -1;
            if (value == -1) value = player_char(), id = coop_my_id;
            kill_target = id;
        } else if (kind == coop_protocol::ARG_PLAYER) {
            // Argument 0 is the command's subject: our own player. A later one is a
            // ped's target (follow, face, kill, enter its car): the leader's ped, so
            // every client's copy of a script ped acts on the same player (2026-09-28:
            // two Mercedes in THE PARTY, two Lances in LAWYER2, one following each player).
            int32_t leader_id;
            std::memcpy(&leader_id, p + at, 4);
            const int32_t target = i > 0 && leader_id >= 0 ? player_ped_guarded(uint16_t(leader_id)) : -1;
            value = target != -1 ? target : player_char();
            if (i == 0) first_value = value;
        } else if (kind == coop_protocol::ARG_VEHICLE) {
            int32_t server_handle, model;
            float xyz[3], dist = 0;
            std::memcpy(&server_handle, p + at, 4);
            std::memcpy(&model, p + at + 4, 4);
            std::memcpy(xyz, p + at + 8, 12);
            value = find_vehicle_guarded(model, xyz[0], xyz[1], xyz[2], dist, server_handle);
            if (const int32_t s = standin_of(server_handle); s >= 0) value = s, dist = 0, on_standin = server_handle;
            else if (value < 0 && (opcode == 0x0129 || opcode == 0x01C8 || opcode == 0x0560 || opcode == 0x0561))
                value = make_standin(server_handle, model, xyz);
            static std::map<int32_t, int32_t> seen;   // server handle -> last outcome, for the log
            auto last = seen.find(server_handle);
            if (last == seen.end() || last->second != value) {
                char text[240];
                if (value < 0) {
                    const int32_t id = server_handle - VEHICLE_HANDLE_BASE;
                    VehiclePoolStats st = vehicle_pool_stats_guarded(model, xyz[0], xyz[1], xyz[2]);
                    if (st.same_model == 0) {
                        std::snprintf(text, sizeof text,
                                      "exec %04X: server vehicle 0x%X (id %d, model %d at %.0f %.0f %.0f) -> not found, no vehicle of model %d in pool (%d live)",
                                      opcode, server_handle, id, model, xyz[0], xyz[1], xyz[2], model, st.total_live);
                    } else {
                        std::snprintf(text, sizeof text,
                                      "exec %04X: server vehicle 0x%X (id %d, model %d at %.0f %.0f %.0f) -> not found, %d of model %d in pool, nearest 0x%X at %.0f %.0f %.0f (%.1f units), %d live",
                                      opcode, server_handle, id, model, xyz[0], xyz[1], xyz[2], st.same_model, model,
                                      st.nearest_handle, st.nearest_pos[0], st.nearest_pos[1], st.nearest_pos[2],
                                      std::sqrt(st.nearest_dist_sq), st.total_live);
                    }
                } else {
                    std::snprintf(text, sizeof text,
                                  "exec %04X: server vehicle 0x%X (model %d at %.0f %.0f %.0f) -> client vehicle 0x%X, %.1f units",
                                  opcode, server_handle, model, xyz[0], xyz[1], xyz[2], value, std::sqrt(dist));
                }
                log(text);
                seen[server_handle] = value;
            }
            if (value < 0) return;   // no reply: the server falls back after its timeout
        } else if (kind == coop_protocol::ARG_SHADOW) {
            std::memcpy(&key, p + at, 4);
            std::memcpy(&value, p + at + 4, 4);
            if (auto s = shadow.find(key); s != shadow.end()) value = s->second;
            if (i == 0) first_value = value, subject_key = key;   // the log shows which ped a ped command hit
        } else if (kind == coop_protocol::ARG_OUT) {
            if (outs.size() >= 16) return;   // locals 0..15 fit the 0x88-byte script
            std::memcpy(&key, p + at, 4);
            uint8_t local[3] = {3, uint8_t(outs.size()), 0};   // ARGUMENT_LOCALVAR, u16 index
            add(local, 3);
            outs.push_back(key);
            at += 4;
            continue;
        } else {
            return;
        }
        // SET_PLAYER_AS_LEADER char player: the group follows the leader's ped on
        // every client (SET_CHAR_AS_LEADER char char), as ARG_PLAYER targets do.
        if (opcode == 0x01DF && i == 1 && !coop_leader && coop_leader_id >= 0)
            if (const int32_t ped = player_ped_guarded(uint16_t(coop_leader_id)); ped != -1) value = ped, code[0] = 0xDE;
        at += need;
        code.push_back(1);   // ARGUMENT_INT32 (floats travel as their bits)
        add(&value, 4);
    }
    code.resize(code.size() + 16, 0);

    uint8_t script[0x88] = {};
    std::memcpy(script + 8, "coop", 5);
    script[0x83] = 1;   // m_bDeatharrestEnabled, as CRunningScript::Init
    const bool ran = run_command_warp_unhooked(script, code.data(), opcode == 0x036A);
    if (ran && subject_key && outs.empty() && !creates_ped(opcode) && !NOT_SETUP.count(opcode) && ped_creation.count(subject_key)) {
        std::vector<uint8_t> copy(p, p + size);
        std::memset(copy.data(), 0, 4);
        ped_setup[subject_key][opcode] = std::move(copy);
    }
    // Leader: a new objective replaces the ped's kill order, or is one (retargeted
    // to the nearest player by retarget_kills, reported in PED_STATE).
    if (ran && subject_key && OBJECTIVES.count(opcode))
        for (CreatedPed& ped : created_peds)
            if (ped.key == subject_key) ped.kill_op = kill_target != -2 ? opcode : 0, ped.target_id = kill_target != -2 ? kill_target : -1;
    if (ran && on_standin != -1 && CAR_AI.count(opcode)) {   // for the swap back: this payload, without its reply
        std::vector<uint8_t> copy(p, p + size);
        std::memset(copy.data(), 0, 4);
        standin_ai[on_standin][opcode] = std::move(copy);
    }
    if (ran && !script[0x79] && (opcode == 0x0248 || opcode == 0x023D)) {
        // A requested model back at "not loaded" (load state 0 with the
        // request flags kept) failed to load; waiting cannot help, so report
        // it as loaded. ponytail: seen for map models 637/445 in INT_M, cause
        // unknown (VC:MP streaming?).
        const int model = opcode == 0x023D ? MI_SPECIAL01 + first_value - 1 : first_value;
        uintptr_t state;
        std::memcpy(&state, reinterpret_cast<void*>(REQUEST_MODEL_LOAD_STATE_IMM), 4);
        auto e = reinterpret_cast<const uint8_t*>(state + 20 * model);
        if (model >= 0 && e[0] == 0 && (e[1] & 0x06)) {
            log(("model failed to load, reporting it loaded: " + streaming_info(model)).c_str());
            script[0x79] = 1;
        }
    }
    if (ran && creates_ped(opcode) && !outs.empty()) {
        int32_t h;
        std::memcpy(&h, script + 0x30, 4);
        created_peds.push_back({outs[0], h, -1, false});
        mark_script_ped(h);
        // A follower's copy has no AI of its own: the leader's game runs it, ours
        // follows (CLEAR_CHAR_THREAT_SEARCH: no reacting to threats here either).
        if (!coop_leader && coop_leader_id >= 0) scm_run(ScmCode(0x01ED).i(h));
        std::vector<uint8_t> copy(p, p + size);
        std::memset(copy.data(), 0, 4);
        ped_creation[outs[0]] = std::move(copy);
        ped_setup.erase(outs[0]);
        char text[64];
        std::snprintf(text, sizeof text, "exec %04X created ped 0x%X", opcode, h);
        log(text);
    }
    // SET_AREA_VISIBLE: VC:MP owns CGame::currArea and computes it from the local
    // player's position, so forcing the script's area only hid whatever sits in
    // area 0 (Ken's office, measured), and leaving VC:MP's value alone hid the
    // interiors that kept their own area (the hotel room in INTRO). Instead the
    // interior itself is moved into area 0 for as long as the script wants it,
    // which works whichever area the building carries.
    if (ran && opcode == 0x0249) keep_standin_models();   // the script released a model a stand-in uses
    if (ran && opcode == 0x03FE && code.size() >= 12) {   // SET_CHAR_MONEY handle amount: for the death drop
        int32_t h, money;
        std::memcpy(&h, &code[3], 4);
        std::memcpy(&money, &code[8], 4);
        for (CreatedPed& ped : created_peds)
            if (ped.handle == h) ped.money = money;
    }
    if (ran && opcode == 0x04BB) {
        const int32_t area = first_value > 0 ? first_value : 0;
        area_override = first_value > 0 ? first_value : -1;
        write_vcmp_area(area);
        const bool removed = remove_buildings_not_in_area(area);
        char text[112];
        std::snprintf(text, sizeof text, "SET_AREA_VISIBLE %d: VC:MP area %s%s", first_value,
                      first_value > 0 ? "held" : "released", removed ? "" : ", RemoveBuildingsNotInArea faulted");
        log(text);
    }
    if (ran && opcode == 0x03CB) {                                                 // LOAD_SCENE: keep its island
        level_override = current_level();
        char text[48];
        std::snprintf(text, sizeof text, "scene island %d held", level_override);
        log(text);
    }
    // CStreaming::LoadScene is the only thing that instances an area's buildings
    // (InstanceLoadedModels), and it instances only models that are already
    // loaded. The script's order is SET_AREA_VISIBLE, LOAD_SCENE, then the
    // cutscene's own model requests, so the interior can miss its own models.
    // Run the scene once more at START_CUTSCENE, when everything is loaded.
    if (ran && opcode == 0x02E7 && (scene_at[0] || scene_at[1])) {
        uint8_t code[20] = {0xCB, 0x03};
        for (int i = 0; i < 3; ++i) {
            code[2 + i * 5] = 1;   // ARGUMENT_INT32: the float's bits
            std::memcpy(code + 3 + i * 5, &scene_at[i], 4);
        }
        uint8_t scene_script[0x88] = {};
        char text[80];
        std::snprintf(text, sizeof text, "scene reloaded at %.0f %.0f %.0f for the cutscene", scene_at[0], scene_at[1], scene_at[2]);
        log(run_command(scene_script, code) ? text : "scene reload faulted");
    }
    if (ran && opcode == 0x02EA) {                                                 // CLEAR_CUTSCENE
        level_override = -1;
        clear_widescreen();   // as CCutsceneMgr::DeleteCutsceneData does; see clear_widescreen
        // (The widescreen write watch once armed here found the writer: VC:MP at
        // vcmp+0xFAC8E, fed every frame from its own per-player option byte.)
    }
    // The radar is hidden during a cutscene (single player does it through
    // CCutsceneMgr, which never runs here): DISPLAY_RADAR off with the scene,
    // on again when it is cleared. CHud::m_HideRadar is written by the game's
    // own command handler, so no address of ours can go stale.
    if (ran && opcode == 0x0581) script_radar = first_value;                       // DISPLAY_RADAR
    if (ran && (opcode == 0x02E7 || opcode == 0x02EA)) {
        cutscene_on = opcode == 0x02E7;
        uint8_t code[8] = {0x81, 0x05, 0x04, uint8_t(opcode == 0x02EA && script_radar != 0)};   // DISPLAY_RADAR 0 / the script's
        uint8_t radar_script[0x88] = {};
        run_command(radar_script, code);
    }
    if (ran && opcode == 0x0169) {                                                 // SET_FADING_COLOUR 2 2 2
        splash_mode = first_value == 2;
        if (splash_mode) log((std::string("splash mode on, keeping splash '") + story_splash + "'").c_str());
    }
    if (ran && opcode == 0x02E7) splash_mode = false;                              // START_CUTSCENE
    if (ran && opcode == 0x02E8) {   // GET_CUTSCENE_TIME: log each 5 s, and a timer that stops
        static int32_t last_time = -1, same = 0;
        int32_t t;
        std::memcpy(&t, script + 0x30, 4);
        same = t == last_time ? same + 1 : 0;
        if (t / 5000 != last_time / 5000 || same == 100) {
            CutsceneState st;
            read_cutscene_state(st);
            char text[256];
            std::snprintf(text, sizeof text,
                          "%s %d; area %d, extra colour on %d, extra colour %d; camera %.0f %.0f %.0f, "
                          "streaming disabled %d; streaming memory %d / %d KB; unreadable parts 0x%X",
                          same ? "cutscene time stuck at" : "cutscene time", t, st.area, st.extra_on, st.extra, st.camera[0],
                          st.camera[1], st.camera[2], st.streaming_disabled,
                          st.memory_used / 1024, st.memory_available / 1024, st.failed);
            log(text);
        }
        last_time = t;
    }
    if (!ran) {
        char text[64];
        std::snprintf(text, sizeof text, "exec %04X crashed in the game; skipped", opcode);
        log(text);
    } else {
        // Polled commands (asked every frame) are logged only when their answer
        // changes; only they are kept in the map (their first value is a model or slot).
        static std::map<uint32_t, int> last;
        const bool polled = opcode == 0x02E8 || opcode == 0x02E9 || opcode == 0x023D || opcode == 0x0248 || opcode == 0x056A;
        bool changed = true;
        if (polled) {
            auto it = last.try_emplace(uint32_t(opcode) << 16 | uint16_t(first_value), -1).first;
            changed = it->second != script[0x79];
            it->second = script[0x79];
        }
        if (changed) {
            char text[64];
            std::snprintf(text, sizeof text, "exec %04X %d cond %d", opcode, first_value, script[0x79]);
            std::string line = text;
            if (opcode == 0x023C || opcode == 0x023D) line += "; " + streaming_info(MI_SPECIAL01 + first_value - 1);
            if (opcode == 0x02F3 || opcode == 0x0248) line += "; " + streaming_info(first_value);
            log(line.c_str());
        }
    }

    std::string reply;
    reply.append(reinterpret_cast<const char*>(&request), 4);
    reply += char(script[0x79]);
    reply += char(outs.size());
    for (size_t i = 0; i < outs.size(); ++i) {
        int32_t v;
        std::memcpy(&v, script + 0x30 + 4 * i, 4);
        shadow[outs[i]] = v;
        reply.append(reinterpret_cast<const char*>(&v), 4);
    }
    if (request) send_message(coop_protocol::EXEC_RESULT, reply);
}

// GTA's streaming budget (ms_memoryAvailable, 45 MB, set at 0x410799) is small
// next to VC:MP's extra content; when it is full, map models are dropped and new
// requests fail. Raised like a limit adjuster would.
void raise_streaming_memory_guarded(int& before) {   // no C++ objects here: __try needs a plain frame
    __try {
        uintptr_t a;
        std::memcpy(&a, reinterpret_cast<void*>(0x40B7E1), 4);
        auto available = reinterpret_cast<int32_t*>(a);
        before = *available;
        if (*available < 256 * 1024 * 1024) *available = 256 * 1024 * 1024;
    } __except (EXCEPTION_EXECUTE_HANDLER) { before = -1; }
}

void raise_streaming_memory() {
    int before = 0;
    raise_streaming_memory_guarded(before);
    char text[96];
    std::snprintf(text, sizeof text, "streaming memory budget was %d KB, now at least 262144 KB", before / 1024);
    log(text);
}

// Proves the executor: GENERATE_RANDOM_INT_IN_RANGE 42 43 0@ must leave 42 in local 0.
// VC:MP moves CPed/CVehicle fields and rewrites the offset operands listed in
// its tables (e.g. 0x282 -> 0x58E). One listed address, 0x508D1D, is not an
// offset but the rel32 of `jne` at 0x508D1B in CPed::ProcessControl's
// PED_DRIVING case (the boat check after DriveVehicle, reached only by drivers
// that are not players). Rewritten, the jump lands at 0x5092AF, one byte into a
// `fstp; jmp 0x506908` stub, and the ped's ProcessControl loops forever: the
// game froze as soon as a script ped drove. Restores the original target 0x508FA3.
void fix_driver_jump() {
    auto site = reinterpret_cast<uint8_t*>(0x508D1B);
    const uint8_t broken[6] = {0x0F, 0x85, 0x8E, 0x05, 0x00, 0x00};
    if (std::memcmp(site, broken, 6) != 0) {
        log(("driver jump fix: unexpected bytes at 0x508D1B, left alone: " + hex_bytes(0x508D1B, 6)).c_str());
        return;
    }
    const uint8_t rel_low[2] = {0x82, 0x02};
    write_code(uintptr_t(site + 2), rel_low, 2);
    log("driver jump fix: 0x508D1B jne restored to 0x508FA3");
}

// CStreaming::LoadScene (0x40AF60, the call in LOAD_SCENE's command case at
// 0x45AA2C) is the only code that instances an area's buildings. An interior
// that never appears would be explained by VC:MP NOPing it, as it does with the
// script engine, so the first bytes go in the log: on disk they are
// 53 56 57 55 83 ec 70 ff.
void log_load_scene_bytes() {
    uint8_t b[8] = {};
    __try {
        std::memcpy(b, reinterpret_cast<const void*>(0x40AF60), sizeof b);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        log("CStreaming::LoadScene: unreadable");
        return;
    }
    char text[96];
    std::snprintf(text, sizeof text, "CStreaming::LoadScene bytes: %02x %02x %02x %02x %02x %02x %02x %02x", b[0], b[1], b[2],
                  b[3], b[4], b[5], b[6], b[7]);
    log(text);
}

void exec_selftest() {
    const uint8_t code[24] = {0x09, 0x02, 0x01, 42, 0, 0, 0, 0x01, 43, 0, 0, 0, 0x03, 0x00, 0x00};
    uint8_t script[0x88] = {};
    bool ok = run_command(script, code);
    int32_t v, ip;
    std::memcpy(&v, script + 0x30, 4);
    std::memcpy(&ip, script + 0x10, 4);
    char text[200];
    std::snprintf(text, sizeof text, "exec selftest: %s, local0 = %d, ip at +%d (expect 42, +15)", ok ? "ran" : "crashed", v,
                  int(uintptr_t(SCRIPT_SPACE) + ip - uintptr_t(code)));
    log(text);

    // Peds: this player's own ped (GET_PLAYER_CHAR, then GET_CHAR_COORDINATES on it).
    const int32_t me = player_char();
    uint8_t coords[16] = {0xA0, 0x00, 0x01};
    std::memcpy(coords + 3, &me, 4);
    coords[7] = 3, coords[8] = 0, coords[10] = 3, coords[11] = 1, coords[13] = 3, coords[14] = 2;
    uint8_t s2[0x88] = {};
    const bool got = me >= 0 && run_command(s2, coords);
    float xyz[3] = {};
    std::memcpy(xyz, s2 + 0x30, 12);
    float dist;
    const int32_t vehicles = find_vehicle_guarded(-1, 0, 0, 0, dist);   // model -1 matches nothing: checks the pool read
    std::snprintf(text, sizeof text, "exec selftest: player char 0x%X, coordinates %s %.1f %.1f %.1f; vehicle pool read %s", me,
                  got ? "read" : "crashed", xyz[0], xyz[1], xyz[2], vehicles == -1 ? "ok" : "failed");
    log(text);
}

// The body of 0x6E is a u32 (big endian) length followed by that many bytes.
int __cdecl script_data_hook(void* a, void* b, const uint8_t* body, uint32_t size) {
    if (size >= 9) {
        uint32_t len = uint32_t(body[0]) << 24 | body[1] << 16 | body[2] << 8 | body[3];
        const uint8_t* data = body + 4;
        if (len >= 5 && len <= size - 4 && std::memcmp(data, MAGIC, 4) == 0) {
            uint8_t type = data[4];
            restore_splash();
            if (type == coop_protocol::CUTSCENE_RESET) reset_cutscene();
            if (type == coop_protocol::MISSION_CLEANUP && is_gta_10()) mission_cleanup();
            if (type == HELLO) {
                log(is_gta_10() ? "hello from server (GTA VC 1.0)" : "hello from server (not GTA VC 1.0: no GTA features)");
                static bool checked = false;
                if (is_gta_10() && !checked) {
                    checked = true;
                    exec_selftest();
                    log_load_scene_bytes();
                    raise_streaming_memory();
                    start_watchdog();
                    fix_driver_jump();
                    fix_map_areas();
                    if (!install_player_info_hook()) log("unexpected bytes at GetPlayerInfoForThisPlayerPed: script peds driving may crash the game");
                    log(install_damage_hook() ? "damage hook installed: script peds take damage"
                                              : "unexpected bytes at CPed::InflictDamage: script peds stay immortal");
                    log(patch_radar_char_null() ? "radar char-blip null guard installed"
                                                : "unexpected bytes in Draw3dMarkers' char case: a null char blip still crashes");
                    log(install_blip_lookup_hooks() ? "blip lookup hooks installed: script peds and cars get blips"
                                                    : "unexpected bytes at VC:MP's blip lookups: script peds and cars get no blips");
                    log(patch_threat_scan_null() ? "threat scan null guard installed"
                                                 : "unexpected bytes in CPed::ScanForThreats: a NULL near ped still crashes");
                    log(patch_player_record_null() ? "player record null guard installed (vcmp+0xE5340)"
                                                   : "unexpected bytes at vcmp+0xE5338: a ped with a stale player id still crashes");
                    install_ambient_hooks();   // the police make peds too (the heli's SWAT), ambient or not
                    install_heli_test_counters();
                    log(patch_local_car_blowup() ? "local car blow-up: cars the server does not know explode again"
                                                 : "unexpected bytes at the burning car's BlowUpCar call: local cars burn for ever");
                    for (const NearGuard& g : NEAR_GUARDS)
                        log((std::string("near ped null guard ") + g.name + (patch_near_guard(g) ? " installed" : ": unexpected bytes, not installed")).c_str());
                    fix_path_block_disps();
                    log(patch_fire_shooter_lookups() ? "weapon fire shooter lookups guarded: script and ambient peds can shoot"
                                                     : "unexpected bytes in VC:MP's weapon fire lookups: a ped firing still crashes");
                    log(patch_bike_knockoff() ? "bike knock-off: our riders fall off again (VC:MP skipped every ped but the player)"
                                              : "unexpected bytes at CBike::KnockOffRider: our riders stay on");
                    log(patch_ambient_jack() ? "ambient jack: SetCarJack_AllClear routed through VC:MP's enter request for our drivers"
                                             : "unexpected bytes at CPed::SetCarJack_AllClear: jacking ambient drivers stays locked");
                }
                std::string v(4, '\0');
                std::memcpy(v.data(), &coop_protocol::VERSION, 4);
                send_message(HELLO_ACK, v);
            } else if (type == coop_protocol::FADE) {
                fade(data + 5, len - 5);
            } else if (type >= coop_protocol::AUDIO_LOAD && type <= coop_protocol::AUDIO_QUERY) {
                mission_audio(type, data + 5, len - 5);
            } else if (type == coop_protocol::EXEC) {
                exec(data + 5, len - 5);
            } else if (type == coop_protocol::PED_TICK && is_gta_10()) {
                ped_tick(data + 5, len - 5);
            } else if (type == coop_protocol::PED_STATE && is_gta_10()) {
                ped_state(data + 5, len - 5);
            } else if (type == coop_protocol::PED_DAMAGE && is_gta_10()) {
                ped_damage(data + 5, len - 5);
            } else if (type == coop_protocol::MARKERS && is_gta_10()) {
                set_markers(data + 5, len - 5);
            } else if (type == coop_protocol::BLIPS && is_gta_10()) {
                set_blips(data + 5, len - 5);
            } else if (type == coop_protocol::CLIENT_PROBE) {
                client_probe(data + 5, len - 5);
            } else if (type == coop_protocol::AMBIENT && len >= 6 && is_gta_10()) {
                float mult = 0;
                if (len >= 10) std::memcpy(&mult, data + 6, 4);
                ambient_set(data[5] != 0, mult);
            } else if (type == coop_protocol::RADIO_CLOCK && len >= 9 && is_gta_10()) {
                std::memcpy(&radio_clock, data + 5, 4);
                radio_clock_tick = GetTickCount();
            } else if (type == coop_protocol::DRIVER_MONEY && len >= 9 && is_gta_10()) {
                std::memcpy(&driver_money, data + 5, 4);
                driver_money_at = GetTickCount();
            } else if (type == coop_protocol::WANTED_LEVEL && is_gta_10()) {
                on_wanted_level(data + 5, len - 5);
            } else if (type == coop_protocol::RESPRAY_STARS && len >= 6 && is_gta_10()) {
                respray_stars = data[5];
            } else if (type == coop_protocol::GARAGES && is_gta_10()) {
                on_garages(data + 5, len - 5);
            } else if (type == coop_protocol::ONSCREEN && is_gta_10()) {
                on_onscreen(data + 5, len - 5);
            } else if (type == coop_protocol::STANDIN_DROP && len >= 7 && is_gta_10()) {
                drop_standin(VEHICLE_HANDLE_BASE + (data[5] | data[6] << 8));
            } else if (type == coop_protocol::AMBIENT_EJECT && len >= 9 && is_gta_10()) {
                int32_t id;
                std::memcpy(&id, data + 5, 4);
                eject_ambient_driver(id, "a player enters");
            } else if (type == coop_protocol::AMBIENT_CAR_ACK && is_gta_10()) {
                on_ambient_car_ack(data + 5, len - 5);
            } else if (type == coop_protocol::AMBIENT_PED_ACK && is_gta_10()) {
                on_ambient_ped_ack(data + 5, len - 5);
            } else if (type == coop_protocol::AMBIENT_PED_SET && is_gta_10()) {
                on_ambient_ped_set(data + 5, len - 5);
            } else if (type == coop_protocol::AMBIENT_PED_STATES && is_gta_10()) {
                on_ambient_ped_states(data + 5, len - 5);
            } else if (type == coop_protocol::AMBIENT_PED_REMOVE && is_gta_10()) {
                on_ambient_ped_remove(data + 5, len - 5);
            } else if (type == coop_protocol::AMBIENT_PED_DAMAGE && is_gta_10()) {
                on_ambient_ped_damage(data + 5, len - 5);
            } else if (type == coop_protocol::PICKUP_SOUND) {
                pickup_sound(data + 5, len - 5);
            } else if (type == coop_protocol::SAVE_CHUNK) {   // M6 saves
                on_save_chunk(data + 5, len - 5);
            } else if (type == coop_protocol::LOAD_REQUEST) {
                on_load_request(data + 5, len - 5);
            }
            return 0;   // ours: the client's scripts never see it
        }
    }
    return original_handler(a, b, body, size);
}

// A 5-byte jmp over the handler's first 8 bytes (push ebp; lea ebp,[esp-0x1118]:
// both position independent), with those bytes replayed in a trampoline.
bool install_hook() {
    auto site = reinterpret_cast<uint8_t*>(base + RVA_SCRIPT_DATA_HANDLER);
    if (std::memcmp(site, HANDLER_PROLOGUE, sizeof HANDLER_PROLOGUE) != 0) {
        log("unexpected bytes at the script-data handler: unknown VC:MP build, not hooking");
        return false;
    }
    auto tramp = alloc_code(16);
    if (!tramp) return false;
    std::memcpy(tramp, site, 8);
    tramp[8] = 0xE9;
    int32_t back = int32_t((site + 8) - (tramp + 13));
    std::memcpy(tramp + 9, &back, 4);
    original_handler = reinterpret_cast<Handler>(tramp);

    uint8_t jump[8] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
    const int32_t rel = int32_t(reinterpret_cast<uint8_t*>(&script_data_hook) - (site + 5));
    std::memcpy(jump + 1, &rel, 4);
    write_code(uintptr_t(site), jump, 8);
    return true;
}

}  // namespace

// The game's start check wants 12 MB of free video memory from DirectDraw's
// GetAvailableVidMem (0x601E1A: cmp [free], 0xC00000; jae ok) and quits with
// "not enough video memory" otherwise. Through Windows Sandbox's shared GPU
// DirectDraw reports less (2026-09-28, an RTX 4080 behind it), so the jae
// becomes a jmp. Harmless on a real card: the check only ever lets it pass.
bool patch_video_memory_check() {
    const uint8_t check[12] = {0x81, 0x3D, 0x7C, 0x3C, 0x7F, 0x00, 0x00, 0x00, 0xC0, 0x00, 0x59, 0x59};
    auto at = reinterpret_cast<const uint8_t*>(0x601E1A);
    if (std::memcmp(at, check, sizeof check) != 0 || at[12] != 0x73 || at[13] != 0x38) return false;
    const uint8_t jmp = 0xEB;
    write_code(0x601E26, &jmp, 1);
    return true;
}

// CPhysical::ApplyMoveSpeed (0x4BAC70): for a frozen entity (bIsFrozen, +0x11B
// bit 0; FREEZE_CAR_POSITION / FREEZE_CHAR_POSITION) it zeroes the speeds and
// `jmp 0x4BACBD`, its `ret`. VC:MP puts a 5-byte jmp at 0x4BACBA over that ret,
// so the jump lands inside it and the game crashes (2026-09-29, COL_3 at the
// bikers: both games at eip 0x4BACC3 after `exec 0519`). The jump becomes the
// `ret` it meant.
bool patch_frozen_move_speed() {
    auto at = reinterpret_cast<const uint8_t*>(0x4BAC8D);
    if (at[0] != 0xEB || at[1] != 0x2E || at[2] != 0x90) return false;
    const uint8_t ret[2] = {0xC3, 0x90};
    write_code(0x4BAC8D, ret, 2);
    return true;
}

BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(self);

    // <dir>\vcmp-steam.dll -> <dir>\vcmp-steam.real.dll
    char path[MAX_PATH];
    DWORD n = GetModuleFileNameA(self, path, MAX_PATH);
    if (n <= 4 || n >= MAX_PATH) return FALSE;
    std::string real_path(path, n);
    real_path.insert(real_path.size() - 4, ".real");

    real = LoadLibraryA(real_path.c_str());
    if (!real) {   // no MessageBox: user32 under the loader lock can deadlock
        OutputDebugStringA(("[vccoop] could not load " + real_path + "\n").c_str());
        return FALSE;
    }
    base = reinterpret_cast<uintptr_t>(real);
    log(install_hook() ? "loaded, script-data hook installed" : "loaded without hook");
    if (!install_area_hook()) log("unexpected bytes at VC:MP's area update: script areas (interiors) will not show");
    if (!install_island_hook()) log("unexpected bytes at the island switch: scenes on another island may miss their ground");
    AddVectoredExceptionHandler(1, watch_handler);   // before the logger: its own exception codes
    AddVectoredExceptionHandler(0, crash_logger);
    if (!install_vehicle_status_hook()) log("unexpected bytes at VC:MP's vehicle status update: script drivers may take the player's keys");
    if (!patch_seat_player_check()) log("unexpected bytes at VC:MP's seat player check: script peds in vehicles may crash it");
    log(patch_video_memory_check() ? "video memory check skipped (sandbox GPUs report too little)"
                                   : "unexpected bytes at the video memory check: left alone");
    install_engine_sound_patch();
    install_vehicle_anim_guard();
    if (!patch_frozen_move_speed()) log("unexpected bytes at 0x4BAC8D: frozen cars and peds may crash the game (VC:MP's jmp at 0x4BACBA)");
    return TRUE;
}
