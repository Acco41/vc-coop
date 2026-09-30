// scmdump MAIN.SCM [OUT.txt] -- disassemble every code region (MAIN and each
// mission) linearly and verify the decode:
//   * each region decodes to exactly its end, every opcode known;
//   * every label argument lands on an instruction start.
// Also prints how often each opcode is used (the SCM VM's work list).
// Exit code 0 only if both checks pass.
#include <cstdio>
#include <map>
#include <set>

#include "../src/scm.hpp"

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: scmdump MAIN.SCM [OUT.txt]\n");
        return 2;
    }
    scm::Script s;
    try {
        s = scm::Script::load(argv[1]);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "load failed: %s\n", e.what());
        return 1;
    }
    FILE* out = argc > 2 ? std::fopen(argv[2], "w") : nullptr;
    std::printf("globals %u bytes, %zu models, MAIN 0x%X..0x%X, %zu missions\n", s.globals_size,
                s.models.size(), s.code_start, s.main_size, s.missions.size());

    std::vector<std::pair<uint32_t, uint32_t>> regions{{s.code_start, s.main_size}};
    for (uint32_t m : s.missions) regions.push_back({m, s.region_end(m)});

    std::set<uint32_t> starts;
    std::vector<std::pair<uint32_t, uint32_t>> labels;   // (target, from)
    std::map<uint16_t, uint32_t> uses;
    int errors = 0;
    for (size_t r = 0; r < regions.size(); ++r) {
        auto [off, end] = regions[r];
        if (out) std::fprintf(out, r ? "\n; ---- mission %zu ----\n" : "; ---- MAIN ----\n", r - 1);
        try {
            while (off < end) {
                scm::Instruction ins = s.decode(off);
                starts.insert(off);
                ++uses[ins.opcode];
                for (size_t i = 0; i < ins.args.size() && i < 8; ++i)
                    if (ins.info->label_mask >> i & 1)
                        labels.push_back({s.resolve_label(ins.args[i].i, off), off});
                if (out) std::fprintf(out, "%s\n", scm::format(s, ins).c_str());
                off += ins.size;
            }
            if (off != end) {
                std::printf("region %zu overruns its end: 0x%X > 0x%X\n", r, off, end);
                ++errors;
            }
        } catch (const std::exception& e) {
            std::printf("region %zu: %s\n", r, e.what());
            ++errors;
        }
    }
    int bad_labels = 0;
    for (auto [target, from] : labels)
        if (!starts.count(target) && bad_labels++ < 10)
            std::printf("label 0x%X (from 0x%X) is not an instruction start\n", target, from);

    std::printf("%zu instructions, %zu distinct opcodes, %zu labels, %d region errors, %d bad labels\n",
                starts.size(), uses.size(), labels.size(), errors, bad_labels);
    std::printf("opcode uses:\n");
    for (auto [op, n] : uses) std::printf("  %04X %6u %s\n", op, n, scm::op_info(op)->name);
    if (out) std::fclose(out);
    return errors || bad_labels ? 1 : 0;
}
