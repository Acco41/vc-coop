// scmrun MAIN.SCM [SECONDS] [--quiet]  -- run the SCM VM headless against the
//   stub world at 30 fps of game time and report what the script did.
// scmrun MAIN.SCM --load-save FILE.b [SECONDS]  -- load the script block of a
//   VC save (.b), re-save it, and run it 60 s (default) against the stub world.
// scmrun --selftest [MAIN.SCM]  -- hand-assembled programs check the VM's
//   semantics; with main.scm (default ../server/scm/main.scm) also the save round trip.
// scmrun --gxt FILE.gxt KEY [TABLE]  -- print one text entry.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "../src/gxt.hpp"
#include "../src/vm.hpp"

using namespace scm;

namespace {

// A tiny assembler for the selftest: opcode + typed arguments.
struct Asm {
    std::vector<uint8_t> code;
    void op(uint16_t id) { put(id, 2); }
    void i32(int32_t v) { code.push_back(INT32); put(uint32_t(v), 4); }
    void i8(int8_t v) { code.push_back(INT8); code.push_back(uint8_t(v)); }
    void f(float v) { code.push_back(FLOAT); uint32_t b; std::memcpy(&b, &v, 4); put(b, 4); }
    void g(uint16_t off) { code.push_back(GLOBAL_VAR); put(off, 2); }
    void l(uint16_t idx) { code.push_back(LOCAL_VAR); put(idx, 2); }
    void end() { code.push_back(END_ARGS); }
    uint32_t here() const { return base + uint32_t(code.size()); }
    void put(uint32_t v, int n) { for (int i = 0; i < n; ++i) code.push_back(uint8_t(v >> (8 * i))); }
    void patch(size_t at, uint32_t v) { for (int i = 0; i < 4; ++i) code[at + i] = uint8_t(v >> (8 * i)); }
    uint32_t base = 0;
};

const uint16_t G = 8;   // first global
int32_t gint(const Vm& vm, uint16_t off) {
    int32_t v;
    std::memcpy(&v, vm.script.data.data() + off, 4);
    return v;
}
float gfloat(const Vm& vm, uint16_t off) {
    float v;
    std::memcpy(&v, vm.script.data.data() + off, 4);
    return v;
}

Vm make_vm(const Asm& a) {
    Script s;
    s.globals_offset = 8;
    s.globals_size = 64;
    s.data.assign(a.base, 0);
    s.data.insert(s.data.end(), a.code.begin(), a.code.end());
    s.code_start = a.base;
    s.main_size = uint32_t(s.data.size());
    Vm vm(std::move(s));
    vm.world = stub_world;
    vm.start();
    return vm;
}

int check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "OK  " : "FAIL", what);
    return ok ? 0 : 1;
}

int selftest() {
    int bad = 0;
    Asm a;
    a.base = 72;
    // $8 = 7; $12 = 2.5; $8 += 3; $12 *= 2.0; $16 = int($12)
    a.op(0x0004); a.g(G); a.i8(7);
    a.op(0x0005); a.g(G + 4); a.f(2.5f);
    a.op(0x0008); a.g(G); a.i8(3);
    a.op(0x0011); a.g(G + 4); a.f(2.0f);
    a.op(0x008C); a.g(G + 8); a.g(G + 4);
    // IF AND: $8 > 5 (true), NOT $8 == 10 (false)  -> cond false -> jump skips "$20 = 1"
    a.op(0x00D6); a.i8(1);
    a.op(0x0018); a.g(G); a.i8(5);
    a.op(0x8038); a.g(G); a.i8(10);
    a.op(0x004D); size_t j1 = a.code.size() + 1; a.i32(0);
    a.op(0x0004); a.g(G + 12); a.i8(1);
    a.patch(j1, a.here());
    // IF OR: $8 > 100, $8 == 10 -> true -> "$24 = 1" runs
    a.op(0x00D6); a.i8(21);
    a.op(0x0018); a.g(G); a.i8(100);
    a.op(0x0038); a.g(G); a.i8(10);
    a.op(0x004D); size_t j2 = a.code.size() + 1; a.i32(0);
    a.op(0x0004); a.g(G + 16); a.i8(1);
    a.patch(j2, a.here());
    // GOSUB sub; WAIT 100; START_NEW_SCRIPT child 42 1.5; loop: WAIT 0; GOTO loop
    a.op(0x0050); size_t gs = a.code.size() + 1; a.i32(0);
    a.op(0x0001); a.i8(100);
    a.op(0x004F); size_t ns = a.code.size() + 1; a.i32(0); a.i8(42); a.f(1.5f); a.end();
    uint32_t loop = a.here();
    a.op(0x0001); a.i8(0);
    a.op(0x0002); a.i32(int32_t(loop));
    // sub: $28 = 5; RETURN
    a.patch(gs, a.here());
    a.op(0x0004); a.g(G + 20); a.i8(5);
    a.op(0x0051);
    // child: $32 = 0@; $36 = 1@ (float); TERMINATE
    a.patch(ns, a.here());
    a.op(0x008A); a.g(G + 24); a.l(0);
    a.op(0x0088); a.g(G + 28); a.l(1);
    a.op(0x004E);

    Vm vm = make_vm(a);
    vm.tick(0);   // MAIN joins
    bad += check(gint(vm, G) == 10 && gfloat(vm, G + 4) == 5.0f && gint(vm, G + 8) == 5, "int/float arithmetic and CSET");
    bad += check(gint(vm, G + 12) == 0, "IF AND with NOT: false branch skipped");
    bad += check(gint(vm, G + 16) == 1, "IF OR: true branch taken");
    bad += check(gint(vm, G + 20) == 5, "GOSUB / RETURN");
    bad += check(gint(vm, G + 24) == 0, "WAIT yields before the child starts");
    vm.tick(50);
    bad += check(vm.threads.size() == 1 && vm.threads[0]->locals[TIMERA] == 50, "still waiting at 50 ms, TIMERA counts");
    vm.tick(100);   // MAIN wakes, starts child
    vm.tick(133);   // child runs
    bad += check(gint(vm, G + 24) == 42 && gfloat(vm, G + 28) == 1.5f, "START_NEW_SCRIPT passes int and float args");
    bad += check(vm.threads.size() == 1, "child TERMINATE_THIS_SCRIPT removed it");

    // Vm::retry: the world answers GET_CUTSCENE_TIME $40 on its third call; "$44 = 1" must wait for it.
    Asm r;
    r.base = 72;
    r.op(0x02E8); r.g(G + 32);
    r.op(0x0004); r.g(G + 36); r.i8(1);
    uint32_t idle = r.here();
    r.op(0x0001); r.i8(0);
    r.op(0x0002); r.i32(int32_t(idle));
    Vm rv = make_vm(r);
    int calls = 0;
    rv.world = [&](Vm& vm, Thread& t, const Instruction& ins) {
        if (++calls < 3) vm.retry = true;
        else vm.set_int(t, ins.args[0], 7);
        return false;
    };
    rv.tick(0);
    rv.tick(20);
    bad += check(calls == 2 && gint(rv, G + 36) == 0, "retry holds the thread on the command");
    rv.tick(40);
    bad += check(gint(rv, G + 32) == 7 && gint(rv, G + 36) == 1, "retry: the answer is stored and the thread goes on");

    // Save block: a thread in a GOSUB round-trips; bad blocks are refused and leave the VM alone.
    Vm sv = make_vm(a);
    sv.tick(0);   // MAIN waits at "WAIT 100" after the GOSUB returned
    std::string blk = sv.save_scripts();
    Vm lv = make_vm(a);   // its unjoined MAIN is replaced by the load
    std::string err;
    bool ok = lv.load_scripts(reinterpret_cast<const uint8_t*>(blk.data()), blk.size(), err);
    bad += check(ok && lv.save_scripts() == blk && lv.threads.size() == 1, "save_scripts / load_scripts round trip");
    auto refused = [&](std::string b, const char* what) {
        std::string e;
        size_t before = lv.threads.size();
        bool r = lv.load_scripts(reinterpret_cast<const uint8_t*>(b.data()), b.size(), e);
        bad += check(!r && !e.empty() && lv.threads.size() == before, what);
    };
    size_t rec = blk.size() - 136;   // the only thread record
    std::string b2 = blk;
    b2[rec + 16] = char(b2[rec + 16] + 1);   // ip into the middle of an instruction
    refused(b2, "load refuses an ip that is not an instruction start");
    b2 = blk;
    b2[rec + 44] = 7;
    refused(b2, "load refuses sp > 6");
    b2 = blk;
    b2[rec + 128] = 9;
    refused(b2, "load refuses andor 9");
    refused(blk.substr(0, blk.size() - 1), "load refuses a truncated block");
    b2 = blk;
    b2[blk.size() - 140] = char(200);   // the thread count, just before the record
    refused(b2, "load refuses 200 threads");
    refused(std::string(), "load refuses an empty block");
    return bad;
}

// Save round trip on the real main.scm: run MAIN 600 s, save, load into a
// fresh VM, compare the blocks; run both 60 s more and compare the threads.
int roundtrip(const char* path) {
    Script s;
    try {
        s = Script::load(path);
    } catch (const std::exception& e) {
        std::printf("SKIP save round trip on the real main.scm (%s)\n", e.what());
        return 0;
    }
    int bad = 0;
    Vm a(s), b(s);
    a.world = b.world = stub_world;
    a.start();
    uint32_t ms = 0;
    for (; ms <= 600000; ms += 33) a.tick(ms);
    // The stub world never finishes INTRO (mission 1), and a save never holds
    // table-mission code: end it the way a failed mission ends before saving.
    size_t ended = std::erase_if(a.threads, [&](const auto& t) { return t->ip >= a.script.main_size; });
    a.mission_running = false;
    if (a.mission_flag_offset >= 0) std::memset(a.script.data.data() + a.mission_flag_offset, 0, 4);
    std::printf("     ended %zu mission thread(s) before the save\n", ended);
    std::string sa = a.save_scripts();
    std::string err;
    bool ok = b.load_scripts(reinterpret_cast<const uint8_t*>(sa.data()), sa.size(), err);
    b.now = a.now;
    bad += check(ok && b.save_scripts() == sa, "main.scm: 600 s, save, load into a fresh VM, same bytes");
    if (!ok) std::printf("     %s\n", err.c_str());
    std::printf("     %zu threads, %zu bytes\n", a.threads.size(), sa.size());
    std::srand(1);
    for (uint32_t t = ms; t <= ms + 60000; t += 33) a.tick(t);
    std::srand(1);
    for (uint32_t t = ms; t <= ms + 60000; t += 33) b.tick(t);
    bool same = a.threads.size() == b.threads.size();
    for (size_t i = 0; same && i < a.threads.size(); ++i)
        same = a.threads[i]->name == b.threads[i]->name && a.threads[i]->ip == b.threads[i]->ip;
    bad += check(same, "main.scm: both run 60 s more, same threads and IPs");
    std::printf("     after 60 s the two blocks are %s\n", a.save_scripts() == b.save_scripts() ? "identical" : "different");
    return bad;
}

std::vector<uint8_t> read_file(const char* path) {
    std::FILE* f = std::fopen(path, "rb");
    std::vector<uint8_t> d;
    if (!f) return d;
    uint8_t buf[65536];
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) d.insert(d.end(), buf, buf + n);
    std::fclose(f);
    return d;
}

uint32_t u32at(const std::vector<uint8_t>& d, size_t o) {
    return d[o] | d[o + 1] << 8 | d[o + 2] << 16 | uint32_t(d[o + 3]) << 24;
}

// scmrun MAIN.SCM --load-save FILE.b [SECONDS]: load a VC save's script block
// and run it against the stub world from the save's CTimer ms.
int load_save(const char* scm_path, const char* save_path, double seconds) {
    std::vector<uint8_t> f = read_file(save_path);
    // Block 0 = simple vars, then u32 size + the SCR block. CTimer ms is at
    // block offset 108 in real PC saves (232-byte simple vars, not 228).
    if (f.size() < 8 || u32at(f, 0) > f.size() - 4 || u32at(f, 0) < 112) {
        std::printf("%s: not a VC save\n", save_path);
        return 1;
    }
    size_t end0 = 4 + u32at(f, 0);
    static const char tag[] = "SCR";
    auto k = std::search(f.begin() + 8, f.begin() + end0, tag, tag + 4);
    if (k == f.begin() + end0) {
        std::printf("no SCR block\n");
        return 1;
    }
    size_t at = size_t(k - f.begin()), size = u32at(f, at - 4);
    if (size > end0 - at) {
        std::printf("SCR block runs past block 0\n");
        return 1;
    }
    uint32_t ctimer = u32at(f, 4 + 108);
    Vm vm(Script::load(scm_path));
    vm.world = stub_world;
    int kills = 0;
    vm.log = [&](const std::string& s) {
        if (s.find("killed") != std::string::npos) {
            ++kills;
            std::printf("[%7.2f] %s\n", vm.now / 1000.0, s.c_str());
        }
    };
    std::string err;
    if (!vm.load_scripts(f.data() + at, size, err)) {
        std::printf("load refused: %s\n", err.c_str());
        return 1;
    }
    vm.now = ctimer;
    std::printf("loaded %zu threads, CTimer %u ms, mission running: %s\n", vm.threads.size(), ctimer,
                vm.mission_running ? "yes" : "no");
    // Re-save and compare with the file: everything we model must come back byte for byte.
    std::string re = vm.save_scripts();
    const uint8_t* orig = f.data() + at;
    uint32_t vs = u32at(f, at + 8);
    size_t diff_globals = 0, diff_threads = 0, rec0 = 12 + vs + 592, n = vm.threads.size();
    if (re.size() == size) {
        for (size_t i = 0; i < 12 + vs; ++i) diff_globals += uint8_t(re[i]) != orig[i];
        for (size_t t = 0; t < n; ++t)
            for (size_t i = 8; i < 136; ++i)   // skip the next/prev pointers
                diff_threads += uint8_t(re[rec0 + t * 136 + i]) != orig[rec0 + t * 136 + i];
        std::printf("re-saved: same size, header+globals %zu bytes differ, thread records %zu bytes differ\n",
                    diff_globals, diff_threads);
    } else {
        std::printf("re-saved: size %zu, file %zu\n", re.size(), size);
    }
    for (uint32_t ms = ctimer; ms <= ctimer + uint32_t(seconds * 1000); ms += 33) vm.tick(ms);
    std::printf("after %.0f s: %llu commands, %zu threads alive, %d killed, mission running: %s\n", seconds,
                (unsigned long long)vm.instructions, vm.threads.size(), kills, vm.mission_running ? "yes" : "no");
    for (auto& t : vm.threads)
        std::printf("  %-8s ip 0x%X sp %d%s, %llu commands\n", t->name.c_str(), t->ip, t->sp,
                    t->is_mission ? " (mission)" : "", (unsigned long long)t->executed);
    return kills ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 2 && std::strcmp(argv[1], "--selftest") == 0) {
        int bad = selftest() + roundtrip(argc > 2 ? argv[2] : "../server/scm/main.scm");
        std::printf(bad ? "%d FAILED\n" : "all OK\n", bad);
        return bad ? 1 : 0;
    }
    if (argc >= 4 && std::strcmp(argv[1], "--gxt") == 0) {
        gxt::Text text;
        text.load(argv[2]);
        if (argc > 4 && !text.load_mission(argv[4])) std::printf("no table %s\n", argv[4]);
        std::printf("%s\n", text.get(argv[3]).c_str());
        return 0;
    }
    if (argc < 2) {
        std::fprintf(stderr, "usage: scmrun MAIN.SCM [SECONDS] [--quiet] | scmrun MAIN.SCM --load-save FILE.b [SECONDS]"
                             " | scmrun --selftest [MAIN.SCM]\n");
        return 2;
    }
    if (argc >= 4 && std::strcmp(argv[2], "--load-save") == 0)
        return load_save(argv[1], argv[3], argc > 4 ? std::atof(argv[4]) : 60);
    double seconds = argc > 2 ? std::atof(argv[2]) : 300;
    bool quiet = argc > 3 && std::strcmp(argv[3], "--quiet") == 0;
    Vm vm(Script::load(argv[1]));
    vm.world = stub_world;
    vm.log = [&](const std::string& s) {
        if (!quiet) std::printf("[%7.2f] %s\n", vm.now / 1000.0, s.c_str());
    };
    vm.start();
    for (uint32_t ms = 0; ms <= uint32_t(seconds * 1000); ms += 33) vm.tick(ms);

    std::printf("\n%llu commands in %.0f s of game time\n", (unsigned long long)vm.instructions, seconds);
    std::printf("threads alive: %zu, mission running: %s\n", vm.threads.size(), vm.mission_running ? "yes" : "no");
    for (auto& t : vm.threads)
        std::printf("  %-8s ip 0x%X%s, %llu commands\n", t->name.c_str(), t->ip, t->is_mission ? " (mission)" : "",
                    (unsigned long long)t->executed);
    std::printf("world commands used (%zu distinct):\n", vm.world_calls.size());
    for (auto [op, n] : vm.world_calls) std::printf("  %04X %8llu %s\n", op, (unsigned long long)n, op_info(op)->name);
    return 0;
}
