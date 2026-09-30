#include "vm.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <regex>
#include <stdexcept>

namespace scm {

namespace {

// Logic commands that come in many VAR/LVAR/NUMBER spellings share one
// meaning; the arguments carry their own type, so only the operation and
// int/float matter. Classified once per opcode from the command name.
enum class Kind : uint8_t { unknown, world, assign, add, sub, mul, div, timed_add, timed_sub, gt, ge, eq, cast, abs };

struct Class {
    Kind kind = Kind::unknown;
    bool is_float = false;
};

Class classify(const OpInfo& op) {
    static const std::regex assign("^SET_L?VAR_(INT|FLOAT)(_TO_(L?VAR_(INT|FLOAT)|CONSTANT))?$");
    static const std::regex arith("^(ADD|SUB|MULT|DIV)_(VAL|INT_L?VAR|FLOAT_L?VAR)_(TO|FROM|BY)_(INT|FLOAT)_L?VAR(_BY_VAL)?$");
    static const std::regex arith_by("^(MULT|DIV)_(INT|FLOAT)_L?VAR_BY_(VAL|INT_L?VAR|FLOAT_L?VAR)$");
    static const std::regex timed("^(ADD|SUB)_TIMED_VAL_(TO|FROM)_FLOAT_L?VAR$");
    static const std::regex cmp("^IS_(INT_L?VAR|FLOAT_L?VAR|NUMBER)_(GREATER_THAN|GREATER_OR_EQUAL_TO|EQUAL_TO)_(INT_L?VAR|FLOAT_L?VAR|NUMBER|CONSTANT)$");
    static const std::regex cast("^CSET_L?VAR_(INT|FLOAT)_TO_L?VAR_(INT|FLOAT)$");
    static const std::regex abs("^ABS_L?VAR_(INT|FLOAT)$");
    std::string n = op.name;
    std::smatch m;
    Class c;
    c.is_float = n.find("FLOAT") != std::string::npos;
    if (std::regex_match(n, m, assign)) c.kind = Kind::assign;
    else if (std::regex_match(n, m, timed)) c.kind = m[1] == "ADD" ? Kind::timed_add : Kind::timed_sub;
    else if (std::regex_match(n, m, arith) || std::regex_match(n, m, arith_by)) {
        std::string o = m[1];
        c.kind = o == "ADD" ? Kind::add : o == "SUB" ? Kind::sub : o == "MULT" ? Kind::mul : Kind::div;
    } else if (std::regex_match(n, m, cmp)) {
        std::string o = m[2];
        c.kind = o == "GREATER_THAN" ? Kind::gt : o == "EQUAL_TO" ? Kind::eq : Kind::ge;
    } else if (std::regex_match(n, m, cast)) {
        c.kind = Kind::cast;
        c.is_float = m[1] == "FLOAT";   // destination type
    } else if (std::regex_match(n, m, abs)) c.kind = Kind::abs;
    else c.kind = Kind::world;
    return c;
}

const Class& class_of(const OpInfo& op) {
    static std::array<Class, 0x8000> cache{};
    Class& c = cache[op.id];
    if (c.kind == Kind::unknown) c = classify(op);
    return c;
}

const float DEG2RAD = 3.14159265f / 180.0f;

std::string hex(uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%X", v);
    return b;
}

}  // namespace

Vm::Vm(Script s) : script(std::move(s)) {}

void Vm::start() {
    start_thread(script.code_start, false);
}

Thread& Vm::start_thread(uint32_t ip, bool mission) {
    auto t = std::make_unique<Thread>();
    t->ip = ip;
    t->name = "noname";
    t->id = ++next_thread_id_;
    t->is_mission = mission;
    t->wake_time = now;
    Thread& ref = *t;
    started_.push_back(std::move(t));
    return ref;
}

std::string Vm::deatharrest(bool force) {
    if (mission_flag_offset < 0) return "";
    Arg flag{GLOBAL_VAR};
    flag.i = mission_flag_offset;
    Thread globals;   // a global does not depend on the thread
    if (get_int(globals, flag) != 1 && !force) return "";   // CTheScripts::IsPlayerOnAMission (/start leaves it clear)
    for (auto& t : threads) {
        if (!t->alive || !t->is_mission || (!t->deatharrest && !force) || (force && !t->mission_flag) || t->sp <= 0) continue;
        while (t->sp > 1) --t->sp;
        t->ip = t->stack[--t->sp];
        t->deatharrest_executed = true;
        t->wake_time = now;
        set_int(globals, flag, 0);   // the game's other mission scripts then see no mission: only this one fails
        return t->name;
    }
    return "";
}

// --- Save block (CTheScripts::SaveAllScripts / LoadAllScripts) ---
// 'SCR\0' u32 size | u32 varSpace | varSpace bytes | SCR_TAIL bytes | n x SAVED_THREAD
namespace {

const uint32_t SCRIPT_DATA_SIZE = 584;   // the u32 VC writes after the variable space (real saves, not 968)
const size_t SCR_TAIL = 4 + SCRIPT_DATA_SIZE + 4;   // that u32, the script data, the thread count
const size_t SAVED_THREAD = 136;         // CRunningScript::nSaveStructSize

void put(std::string& b, uint32_t v, int n) {
    for (int i = 0; i < n; ++i) b += char(v >> (8 * i));
}

uint32_t get(const uint8_t* p, int n) {
    uint32_t v = 0;
    for (int i = 0; i < n; ++i) v |= uint32_t(p[i]) << (8 * i);
    return v;
}

void save_thread(std::string& b, const Thread& t) {
    b.append(8, '\0');                   // next/prev pointers
    char name[8] = {};
    std::memcpy(name, t.name.data(), std::min<size_t>(t.name.size(), 8));
    b.append(name, 8);
    put(b, t.ip, 4);
    for (uint32_t a : t.stack) put(b, a, 4);
    put(b, uint32_t(t.sp), 2);
    put(b, 0, 2);
    for (int32_t v : t.locals) put(b, uint32_t(v), 4);
    b += char(1);                        // m_bIsActive
    b += char(t.cond);
    b += char(t.is_mission);
    b += char(0);                        // m_bSkipWakeTime: not modelled
    put(b, t.wake_time, 4);
    put(b, uint32_t(t.andor), 2);
    b += char(t.not_flag);
    b += char(t.deatharrest);
    b += char(t.deatharrest_executed);
    b += char(t.mission_flag);
    put(b, 0, 2);
}

}  // namespace

std::string Vm::save_scripts() const {
    uint32_t var_space = script.globals_offset + script.globals_size;
    std::string b("SCR\0\0\0\0\0", 8);   // tag, size patched below
    put(b, var_space, 4);
    b.append(reinterpret_cast<const char*>(script.data.data()), var_space);
    put(b, SCRIPT_DATA_SIZE, 4);
    put(b, mission_flag_offset < 0 ? 0 : uint32_t(mission_flag_offset), 4);   // OnAMissionFlag
    put(b, 0, 4);                                      // LastMissionPassedTime
    b.append(25 * 16 + 20 * 8, '\0');                  // BuildingSwapArray, InvisibilitySettingArray
    put(b, 1, 1);                                      // bUsingAMultiScriptFile
    put(b, 0, 3);                                      // bPlayerHasMetDebbieHarry, pad
    put(b, script.main_size, 4);
    put(b, script.largest_mission, 4);
    put(b, uint32_t(script.missions.size()), 2);
    put(b, 0, 2);                                      // exclusive missions (0 in main.scm)
    // pActiveScripts order: threads not yet joined sit at the head, newest first.
    put(b, uint32_t(started_.size() + threads.size()), 4);
    for (auto it = started_.rbegin(); it != started_.rend(); ++it) save_thread(b, **it);
    for (auto& t : threads) save_thread(b, *t);
    uint32_t size = uint32_t(b.size() - 8);
    for (int i = 0; i < 4; ++i) b[4 + i] = char(size >> (8 * i));
    return b;
}

bool Vm::load_scripts(const uint8_t* p, size_t n, std::string& err) {
    const uint32_t var_space = script.globals_offset + script.globals_size;
    auto fail = [&](std::string m) {
        err = std::move(m);
        return false;
    };
    if (n < 12 || std::memcmp(p, "SCR\0", 4) != 0) return fail("no SCR block");
    if (get(p + 4, 4) != n - 8) return fail("SCR size field does not match the block");
    if (get(p + 8, 4) != var_space) return fail("variable space is " + std::to_string(get(p + 8, 4)) + ", main.scm has " + std::to_string(var_space));
    if (n < 12 + var_space + SCR_TAIL) return fail("SCR block truncated");
    const uint8_t* g = p + 12;
    if (std::memcmp(g, script.data.data(), script.globals_offset) != 0) return fail("the save's main.scm header differs");
    const uint8_t* d = g + var_space;   // SCRIPT_DATA_SIZE, then the script data
    if (get(d, 4) != SCRIPT_DATA_SIZE) return fail("script data size " + std::to_string(get(d, 4)));
    uint32_t mission_flag = get(d + 4, 4);
    if (mission_flag != 0 && (mission_flag < script.globals_offset || mission_flag > var_space - 4))
        return fail("OnAMissionFlag " + std::to_string(mission_flag) + " outside the variable space");
    const uint8_t* h = d + 12 + 25 * 16 + 20 * 8;   // flags, then the main.scm sizes
    if (get(h + 4, 4) != script.main_size || get(h + 8, 4) != script.largest_mission ||
        get(h + 12, 2) != script.missions.size())
        return fail("the save is for a different main.scm (MAIN, largest mission or mission count differ)");
    uint32_t count = get(h + 16, 4);
    if (count > MAX_SAVED_THREADS) return fail(std::to_string(count) + " threads (max " + std::to_string(MAX_SAVED_THREADS) + ")");
    const uint8_t* r = h + 20;
    if (size_t(p + n - r) != count * SAVED_THREAD) return fail("thread records do not fill the block");

    // Every saved ip and return address must be an instruction start in MAIN:
    // table missions are never in a save (the script only saves outside them).
    std::vector<bool> starts(script.main_size);
    try {
        for (uint32_t off = script.code_start; off < script.main_size;) {
            starts[off] = true;
            off += script.decode(off).size;
        }
    } catch (const std::exception& e) {
        return fail(std::string("MAIN does not decode: ") + e.what());
    }
    auto code = [&](uint32_t a) { return a < starts.size() && starts[a]; };

    std::vector<std::unique_ptr<Thread>> loaded;
    for (uint32_t i = 0; i < count; ++i, r += SAVED_THREAD) {
        auto t = std::make_unique<Thread>();
        std::string where = "thread " + std::to_string(i) + ": ";
        for (int k = 0; k < 8 && r[8 + k]; ++k) t->name += char(std::tolower(r[8 + k]));
        t->ip = get(r + 16, 4);
        if (!code(t->ip)) return fail(where + "ip " + hex(t->ip) + " is not an instruction in MAIN");
        t->sp = int(get(r + 44, 2));
        if (t->sp > STACK_DEPTH) return fail(where + "sp " + std::to_string(t->sp));
        for (int k = 0; k < STACK_DEPTH; ++k) {
            t->stack[k] = get(r + 20 + 4 * k, 4);
            if (k < t->sp && !code(t->stack[k])) return fail(where + "return address " + hex(t->stack[k]) + " is not an instruction in MAIN");
        }
        for (int k = 0; k < NUM_LOCALS + 2; ++k) t->locals[k] = int32_t(get(r + 48 + 4 * k, 4));
        t->cond = r[121];
        t->is_mission = r[122];
        t->wake_time = get(r + 124, 4);
        t->andor = int(get(r + 128, 2));
        if (t->andor != 0 && !(t->andor >= 1 && t->andor <= 8) && !(t->andor >= 21 && t->andor <= 28))
            return fail(where + "andor " + std::to_string(t->andor));
        t->not_flag = r[130];
        t->deatharrest = r[131];
        t->deatharrest_executed = r[132];
        t->mission_flag = r[133];
        loaded.push_back(std::move(t));
    }

    std::memcpy(script.data.data(), g, var_space);
    mission_flag_offset = mission_flag ? int32_t(mission_flag) : -1;
    started_.clear();
    threads = std::move(loaded);   // keep the file order (VC reverses it on every load)
    mission_running = false;
    for (auto& t : threads) {
        t->id = ++next_thread_id_;
        mission_running |= t->mission_flag;
    }
    return true;
}

const int32_t* Vm::slot(const Thread& t, const Arg& a) const {
    if (a.type == LOCAL_VAR) {
        if (a.i < 0 || a.i >= NUM_LOCALS + 2) throw std::runtime_error("local " + std::to_string(a.i) + " out of range");
        return &t.locals[a.i];
    }
    if (a.type == GLOBAL_VAR) {
        uint32_t off = uint32_t(a.i);
        if (off < script.globals_offset || off + 4 > script.globals_offset + script.globals_size)
            throw std::runtime_error("global " + std::to_string(off) + " outside the variable space");
        return reinterpret_cast<const int32_t*>(script.data.data() + off);
    }
    return nullptr;
}

int32_t* Vm::slot(Thread& t, const Arg& a) {
    return const_cast<int32_t*>(static_cast<const Vm*>(this)->slot(static_cast<const Thread&>(t), a));
}

// Globals are read in place from the script's variable space (x86: little
// endian, no alignment traps).
int32_t Vm::get_int(const Thread& t, const Arg& a) const {
    if (auto p = slot(t, a)) return *p;
    if (a.type == FLOAT) return int32_t(a.f);
    return a.i;
}

float Vm::get_float(const Thread& t, const Arg& a) const {
    if (auto p = slot(t, a)) {
        float f;
        std::memcpy(&f, p, 4);
        return f;
    }
    if (a.type == FLOAT) return a.f;
    return float(a.i);
}

void Vm::set_int(Thread& t, const Arg& a, int32_t v) {
    auto p = slot(t, a);
    if (!p) throw std::runtime_error("write to a non-variable argument");
    *p = v;
}

void Vm::set_float(Thread& t, const Arg& a, float v) {
    auto p = slot(t, a);
    if (!p) throw std::runtime_error("write to a non-variable argument");
    std::memcpy(p, &v, 4);
}

// CRunningScript::UpdateCompareFlag
void Vm::compare(Thread& t, bool r) {
    if (t.not_flag) r = !r;
    if (t.andor == 0) {
        t.cond = r;
        return;
    }
    if (t.andor >= 1 && t.andor <= 8) {
        t.cond = t.cond && r;
        if (t.andor == 1) {
            t.andor = 0;
            return;
        }
    } else if (t.andor >= 21 && t.andor <= 28) {
        t.cond = t.cond || r;
        if (t.andor == 21) {
            t.andor = 0;
            return;
        }
    } else {
        return;
    }
    --t.andor;
}

// CTheScripts::Process: new threads join next frame; timers count real ms.
void Vm::tick(uint32_t now_ms) {
    uint32_t dt = now_ms - now;
    now = now_ms;
    time_step = std::clamp(dt / 20.0f, 0.01f, 3.0f);   // CTimer's clamp; `now` and the timers stay on real ms
    for (auto& t : started_) threads.insert(threads.begin(), std::move(t));
    started_.clear();

    for (size_t i = 0; i < threads.size(); ++i) {
        Thread& t = *threads[i];
        if (!t.alive) continue;
        t.locals[TIMERA] += int32_t(dt);
        t.locals[TIMERB] += int32_t(dt);
        if (now < t.wake_time) continue;
        uint32_t budget = INSTRUCTION_BUDGET;
        try {
            while (t.alive && !step(t))
                if (--budget == 0) throw std::runtime_error("no WAIT within " + std::to_string(INSTRUCTION_BUDGET) + " commands");
        } catch (const std::exception& e) {
            say("[scm] thread '" + t.name + "' killed at " + hex(t.ip) + ": " + e.what());
            t.alive = false;
            mission_killed(t);
        }
    }
    std::erase_if(threads, [](const auto& t) { return !t->alive; });
}

// Else mission_running and OnAMissionFlag stay set forever (no saves, no new mission).
void Vm::mission_killed(const Thread& t) {
    if (!t.mission_flag) return;
    mission_running = false;
    if (mission_flag_offset >= 0) {
        Arg flag{GLOBAL_VAR};
        flag.i = mission_flag_offset;
        Thread globals;
        set_int(globals, flag, 0);
    }
    say("[scm] mission '" + t.name + "' aborted");
}

bool Vm::step(Thread& t) {
    if (!t.preload.empty()) {   // debug start: loads the skipped range depended on (/startcutscene)
        for (uint32_t at : t.preload) world(*this, t, script.decode(at));
        t.preload.clear();
    }
    Instruction ins = script.decode(t.ip);
    uint32_t at = t.ip;
    t.ip += ins.size;
    t.not_flag = ins.negated;
    ++t.executed;
    ++instructions;
    const auto& A = ins.args;
    // Mission-relative labels resolve against the instruction's own region.
    auto label = [&](const Arg& a) { return script.resolve_label(get_int(t, a), at); };

    switch (ins.opcode) {
    case 0x0000: return false;                                   // NOP
    case 0x0001:                                                 // WAIT
        if (t.jump_at_wait) {   // debug start: the mission's own setup ran, now go to the target
            t.ip = t.jump_at_wait;
            t.jump_at_wait = 0;
            return false;
        }
        t.wake_time = now + uint32_t(get_int(t, A[0]));
        return true;
    case 0x0002: t.ip = label(A[0]); return false;            // GOTO
    case 0x004C: if (t.cond) t.ip = label(A[0]); return false;    // GOTO_IF_TRUE
    case 0x004D: if (!t.cond) t.ip = label(A[0]); return false;   // GOTO_IF_FALSE
    case 0x004E:                                                 // TERMINATE_THIS_SCRIPT
        if (t.mission_flag) mission_running = false;
        say("[scm] '" + t.name + "' terminated");
        t.alive = false;
        return true;
    case 0x004F: {                                               // START_NEW_SCRIPT
        Thread& n = start_thread(label(A[0]), false);
        for (size_t i = 1; i < A.size() && i - 1 < NUM_LOCALS; ++i)
            n.locals[i - 1] = A[i].type == FLOAT ? [&] { int32_t b; std::memcpy(&b, &A[i].f, 4); return b; }()
                                                  : get_int(t, A[i]);
        return false;
    }
    case 0x0050:                                                 // GOSUB
        if (t.sp >= STACK_DEPTH) throw std::runtime_error("GOSUB stack overflow");
        t.stack[t.sp++] = t.ip;
        t.ip = label(A[0]);
        return false;
    case 0x0051:                                                 // RETURN
        if (t.sp <= 0) throw std::runtime_error("RETURN with an empty stack");
        t.ip = t.stack[--t.sp];
        return false;
    case 0x00D6: {                                               // IF (ANDOR)
        t.andor = get_int(t, A[0]);
        if (t.andor >= 1 && t.andor <= 8) {
            t.cond = true;
            ++t.andor;
        } else if (t.andor >= 21 && t.andor <= 28) {
            t.cond = false;
            ++t.andor;
        } else {
            t.cond = false;
        }
        // The IF itself is not a condition; do not let its NOT bit leak.
        return false;
    }
    case 0x00D7: {                                               // LAUNCH_MISSION
        Thread& n = start_thread(label(A[0]), true);
        say("[scm] LAUNCH_MISSION " + hex(n.ip));
        return false;
    }
    case 0x0417: {                                               // LOAD_AND_LAUNCH_MISSION_INTERNAL
        int32_t idx = get_int(t, A[0]);
        if (idx < 0 || size_t(idx) >= script.missions.size())
            throw std::runtime_error("mission " + std::to_string(idx) + " not in the table");
        if (idx == skip_launch) {   // /setup: MAIN's intro launch
            skip_launch = -1;
            say("[scm] mission " + std::to_string(idx) + " launch skipped (/setup)");
            return false;
        }
        start_thread(script.missions[idx], true).mission_flag = true;
        mission_running = true;
        say("[scm] mission " + std::to_string(idx) + " launched at " + hex(script.missions[idx]));
        return false;
    }
    case 0x00D8:                                                 // MISSION_HAS_FINISHED
        if (t.is_mission) say("[scm] mission '" + t.name + "' finished");
        if (world) world(*this, t, ins);   // the world owns MissionCleanUp
        ++world_calls[ins.opcode];
        return false;
    case 0x0111: t.deatharrest = get_int(t, A[0]) == 1; return false;   // SET_DEATHARREST_STATE
    case 0x0112: compare(t, t.deatharrest_executed); return false;      // HAS_DEATHARREST_BEEN_EXECUTED
    case 0x0180: mission_flag_offset = A[0].i; return false;            // DECLARE_MISSION_FLAG
    case 0x03A4: {                                               // SCRIPT_NAME
        std::string n = A[0].text;
        for (auto& c : n) c = char(std::tolower(uint8_t(c)));
        if (t.name != n)   // some threads re-run SCRIPT_NAME inside their loop
            say("[scm] thread " + hex(at) + " is '" + n + "'" + (t.is_mission ? " (mission)" : ""));
        t.name = n;
        return false;
    }
    case 0x0459: {                                               // TERMINATE_ALL_SCRIPTS_WITH_THIS_NAME
        std::string n = A[0].text;
        for (auto& c : n) c = char(std::tolower(uint8_t(c)));
        bool self = false;
        for (auto& o : threads)
            if (o->alive && o->name == n) {
                o->alive = false;
                self |= o.get() == &t;
                mission_killed(*o);
            }
        for (auto& o : started_)
            if (o->alive && o->name == n) o->alive = false, mission_killed(*o);
        return self;
    }
    case 0x0099: set_int(t, A[0], std::rand() & 0x7FFF); return false;   // GENERATE_RANDOM_INT
    case 0x0208: {                                               // GENERATE_RANDOM_FLOAT_IN_RANGE
        float lo = get_float(t, A[0]), hi = get_float(t, A[1]);
        set_float(t, A[2], lo + (hi - lo) * float(std::rand() & 0x7FFF) / 32768.0f);
        return false;
    }
    case 0x0209: {                                               // GENERATE_RANDOM_INT_IN_RANGE
        int32_t lo = get_int(t, A[0]), hi = get_int(t, A[1]);
        set_int(t, A[2], hi > lo ? lo + std::rand() % (hi - lo) : lo);
        return false;
    }
    case 0x01BD: set_int(t, A[0], int32_t(now)); return false;   // GET_GAME_TIMER
    case 0x01FB: set_float(t, A[1], std::sqrt(get_float(t, A[0]))); return false;   // SQRT
    case 0x02F6: set_float(t, A[1], std::sin(get_float(t, A[0]) * DEG2RAD)); return false;   // SIN
    case 0x02F7: set_float(t, A[1], std::cos(get_float(t, A[0]) * DEG2RAD)); return false;   // COS
    case 0x0509: {                                               // GET_DISTANCE_BETWEEN_COORDS_2D
        float dx = get_float(t, A[2]) - get_float(t, A[0]), dy = get_float(t, A[3]) - get_float(t, A[1]);
        set_float(t, A[4], std::sqrt(dx * dx + dy * dy));
        return false;
    }
    case 0x050A: {                                               // GET_DISTANCE_BETWEEN_COORDS_3D
        float dx = get_float(t, A[3]) - get_float(t, A[0]), dy = get_float(t, A[4]) - get_float(t, A[1]),
              dz = get_float(t, A[5]) - get_float(t, A[2]);
        set_float(t, A[6], std::sqrt(dx * dx + dy * dy + dz * dz));
        return false;
    }
    default: break;
    }

    const Class& c = class_of(*ins.info);
    auto f0 = [&] { return get_float(t, A[0]); };
    auto f1 = [&] { return get_float(t, A[1]); };
    auto i0 = [&] { return get_int(t, A[0]); };
    auto i1 = [&] { return get_int(t, A[1]); };
    switch (c.kind) {
    case Kind::assign: c.is_float ? set_float(t, A[0], f1()) : set_int(t, A[0], i1()); return false;
    case Kind::add: c.is_float ? set_float(t, A[0], f0() + f1()) : set_int(t, A[0], i0() + i1()); return false;
    case Kind::sub: c.is_float ? set_float(t, A[0], f0() - f1()) : set_int(t, A[0], i0() - i1()); return false;
    case Kind::mul: c.is_float ? set_float(t, A[0], f0() * f1()) : set_int(t, A[0], i0() * i1()); return false;
    case Kind::div:
        if (c.is_float) set_float(t, A[0], f0() / f1());
        else set_int(t, A[0], i1() ? i0() / i1() : 0);   // the game would crash; we keep going
        return false;
    case Kind::timed_add: set_float(t, A[0], f0() + time_step * f1()); return false;
    case Kind::timed_sub: set_float(t, A[0], f0() - time_step * f1()); return false;
    case Kind::gt: compare(t, c.is_float ? f0() > f1() : i0() > i1()); return false;
    case Kind::ge: compare(t, c.is_float ? f0() >= f1() : i0() >= i1()); return false;
    case Kind::eq: compare(t, c.is_float ? f0() == f1() : i0() == i1()); return false;
    case Kind::cast: c.is_float ? set_float(t, A[0], float(i1())) : set_int(t, A[0], int32_t(f1())); return false;
    case Kind::abs: c.is_float ? set_float(t, A[0], std::fabs(f0())) : set_int(t, A[0], std::abs(i0())); return false;
    default: break;
    }

    ++world_calls[ins.opcode];
    retry = false;
    bool r = world ? world(*this, t, ins) : false;
    if (retry) {   // the world is waiting for an answer: run this command again next frame
        t.ip = at;
        return true;
    }
    if (ins.info->is_condition) compare(t, r);
    return false;
}

bool stub_world(Vm& vm, Thread& t, const Instruction& ins) {
    static int32_t next_handle = 1000;
    std::string n = ins.info->name;
    bool constructor = n.rfind("CREATE_", 0) == 0 || n.rfind("ADD_BLIP", 0) == 0 ||
                       n.rfind("ADD_SPRITE_BLIP", 0) == 0 || n.rfind("ADD_SHORT_RANGE", 0) == 0 ||
                       n == "GET_PLAYER_CHAR" || n.rfind("STORE_CAR", 0) == 0;
    // Cutscenes cannot play here: report them as long over so the script moves on.
    int32_t value = n == "GET_CUTSCENE_TIME" ? 1000000 : 0;
    for (size_t i = ins.args.size() - ins.info->num_outputs; i < ins.args.size(); ++i)
        vm.set_int(t, ins.args[i], constructor ? next_handle++ : value);
    if (!ins.info->is_condition) return false;
    return (n.rfind("HAS_", 0) == 0 && (n.find("LOADED") != std::string::npos || n.find("FINISHED") != std::string::npos)) ||
           n == "IS_PLAYER_PLAYING" || n == "CAN_PLAYER_START_MISSION";
}

}  // namespace scm
