// The SCM virtual machine: runs main.scm's logic the way CRunningScript does
// in gta-vc.exe (threads, WAIT, GOSUB, IF/AND/OR/NOT, globals and locals,
// maths, START_NEW_SCRIPT, missions). Every command that touches the game
// world goes to `world`, which the plugin maps onto the server.
#pragma once
#include <array>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "scm.hpp"

namespace scm {

inline constexpr int NUM_LOCALS = 16;      // 0@..15@
inline constexpr int TIMERA = 16, TIMERB = 17;
inline constexpr int STACK_DEPTH = 6;      // GOSUB levels
inline constexpr uint32_t INSTRUCTION_BUDGET = 100000;   // per thread per tick
inline constexpr uint32_t MAX_SAVED_THREADS = 128;       // CTheScripts::ScriptsArray

struct Thread {
    std::string name;            // SCRIPT_NAME, lowercase like the game
    uint32_t id = 0;             // unique for the VM's lifetime
    uint32_t jump_at_wait = 0;   // debug: at the first WAIT, continue here instead (0 = off)
    std::vector<uint32_t> preload;   // debug: single instructions run through the world before the first step
    uint32_t ip = 0;
    std::array<uint32_t, STACK_DEPTH> stack{};
    int sp = 0;
    std::array<int32_t, NUM_LOCALS + 2> locals{};
    uint32_t wake_time = 0;
    bool cond = false;
    int andor = 0;               // IF state: 0 none, 1..8 AND, 21..28 OR
    bool not_flag = false;
    bool is_mission = false;     // started by LAUNCH_MISSION / LOAD_AND_LAUNCH_MISSION
    bool mission_flag = false;   // a real mission from the table: owns mission_running
    bool deatharrest = true;     // SET_DEATHARREST_STATE
    bool deatharrest_executed = false;
    bool alive = true;
    uint64_t executed = 0;
};

class Vm {
public:
    // Called for every command the VM does not implement itself. Returns the
    // condition result (ignored for non-condition commands). It must write
    // the command's outputs with set_int/set_float.
    using WorldFn = std::function<bool(Vm&, Thread&, const Instruction&)>;
    using LogFn = std::function<void(const std::string&)>;

    explicit Vm(Script s);

    WorldFn world;
    LogFn log;

    void start();                    // the MAIN thread at the first instruction
    void tick(uint32_t now_ms);      // one game frame for every thread

    // Argument access. Vars are int32 slots; floats are stored bitwise.
    int32_t get_int(const Thread& t, const Arg& a) const;
    float get_float(const Thread& t, const Arg& a) const;
    void set_int(Thread& t, const Arg& a, int32_t v);
    void set_float(Thread& t, const Arg& a, float v);

    Thread& start_thread(uint32_t ip, bool mission);

    // The player was wasted or busted (SP CRunningScript::DoDeatharrestCheck):
    // while OnAMissionFlag is set, the first mission thread with its death-arrest
    // check on returns to its outermost GOSUB's return address (the mission's
    // failure path), HAS_DEATHARREST_BEEN_EXECUTED turns true and OnAMissionFlag
    // is cleared. Returns that thread's name, or "" when none qualified.
    std::string deatharrest(bool force = false);   // force: /fail, also past SET_DEATHARREST_STATE 0

    // VC's script save block (CTheScripts::SaveAllScripts, from the 'SCR\0'
    // tag on): the variable space, then one 136-byte record per thread in
    // pActiveScripts order. Building swaps, invisibility settings and
    // LastMissionPassedTime are written as zeros (not tracked here). Take it
    // between two ticks.
    std::string save_scripts() const;
    // Replaces the globals and every thread with a block from save_scripts()
    // or from a VC save. The input is untrusted: on any error `err` says why
    // and the VM is left unchanged. Does not touch `now`; wake times in the
    // block are absolute, so the caller sets the clock the save was taken at.
    bool load_scripts(const uint8_t* p, size_t n, std::string& err);

    Script script;
    std::vector<std::unique_ptr<Thread>> threads;
    uint32_t now = 0;
    float time_step = 1.0f;          // CTimer::ms_fTimeStep: frame ms / 20
    int32_t mission_flag_offset = -1;   // DECLARE_MISSION_FLAG global
    bool mission_running = false;
    int32_t skip_launch = -1;        // LOAD_AND_LAUNCH_MISSION_INTERNAL index skipped once (/setup: 1, the intro)
    uint64_t instructions = 0;
    std::map<uint16_t, uint64_t> world_calls;   // opcode -> times sent to `world`
    // Set by `world` to leave the thread on the current command and run it
    // again next frame (its result is not ready yet).
    bool retry = false;

private:
    int32_t* slot(Thread& t, const Arg& a);
    const int32_t* slot(const Thread& t, const Arg& a) const;
    bool step(Thread& t);            // one command; true = yield this frame
    void compare(Thread& t, bool result);
    void mission_killed(const Thread& t);   // a mission_flag thread died without TERMINATE_THIS_SCRIPT
    void say(const std::string& s) {
        if (log) log(s);
    }
    std::vector<std::unique_ptr<Thread>> started_;   // join the list next tick
    uint32_t next_thread_id_ = 0;
};

// Placeholder world for M3: constructors return fake handles, streaming and
// "has finished" checks succeed, every other condition fails.
bool stub_world(Vm& vm, Thread& t, const Instruction& ins);

}  // namespace scm
