#include "scm.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace scm {

namespace {

const OpInfo OPS[] = {
#include "opcodes.inc"
};

template <typename T>
T read(const std::vector<uint8_t>& d, uint32_t off) {
    if (off + sizeof(T) > d.size()) throw std::runtime_error("read past end of main.scm");
    T v;
    std::memcpy(&v, d.data() + off, sizeof v);   // little endian, like the exe
    return v;
}

std::string hex(uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%X", v);
    return b;
}

// Every segment starts with GOTO <int32 next segment>: 02 00 01 xx xx xx xx.
uint32_t segment_jump(const std::vector<uint8_t>& d, uint32_t off) {
    if (read<uint16_t>(d, off) != 0x0002 || read<uint8_t>(d, off + 2) != INT32)
        throw std::runtime_error("no segment GOTO at " + hex(off));
    return uint32_t(read<int32_t>(d, off + 3));
}

}  // namespace

const OpInfo* op_info(uint16_t id) {
    auto it = std::lower_bound(std::begin(OPS), std::end(OPS), id,
                               [](const OpInfo& o, uint16_t v) { return o.id < v; });
    return it != std::end(OPS) && it->id == id ? &*it : nullptr;
}

// Header: [GOTO seg2][u8 'm'][globals] [GOTO seg3][u8 0][u32 n][n x 24-byte model name]
// [GOTO code][u8 1][u32 main_size][u32 largest][u16 n][u16 exclusive][n x u32 offset]
Script Script::load(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open " + path);
    Script s;
    s.data.assign(std::istreambuf_iterator<char>(f), {});
    const auto& d = s.data;

    uint32_t seg2 = segment_jump(d, 0);
    s.globals_offset = 8;
    s.globals_size = seg2 - 8;

    uint32_t seg3 = segment_jump(d, seg2);
    uint32_t nmodels = read<uint32_t>(d, seg2 + 8);
    if (seg2 + 12 + 24 * uint64_t(nmodels) > d.size()) throw std::runtime_error("model table past the end");
    for (uint32_t i = 0; i < nmodels; ++i) {
        const char* p = reinterpret_cast<const char*>(d.data() + seg2 + 12 + 24 * i);
        s.models.emplace_back(p, strnlen(p, 24));
    }

    s.code_start = segment_jump(d, seg3);
    s.main_size = read<uint32_t>(d, seg3 + 8);
    s.largest_mission = read<uint32_t>(d, seg3 + 12);
    uint16_t nmissions = read<uint16_t>(d, seg3 + 16);
    for (uint32_t i = 0; i < nmissions; ++i) s.missions.push_back(read<uint32_t>(d, seg3 + 20 + 4 * i));
    if (s.main_size > d.size() || (!s.missions.empty() && s.missions[0] != s.main_size))
        throw std::runtime_error("mission table does not start at the end of MAIN");
    return s;
}

uint32_t Script::region_base(uint32_t off) const {
    auto it = std::upper_bound(missions.begin(), missions.end(), off);
    return it == missions.begin() ? 0 : *(it - 1);
}

uint32_t Script::region_end(uint32_t off) const {
    auto it = std::upper_bound(missions.begin(), missions.end(), off);
    if (it == missions.begin()) return main_size;
    return it == missions.end() ? uint32_t(data.size()) : *it;
}

Instruction Script::decode(uint32_t off) const {
    Instruction ins;
    ins.offset = off;
    uint16_t raw = read<uint16_t>(data, off);
    ins.opcode = raw & 0x7FFF;
    ins.negated = raw & 0x8000;
    ins.info = op_info(ins.opcode);
    if (!ins.info) throw std::runtime_error("unknown opcode " + hex(ins.opcode) + " at " + hex(off));
    uint32_t p = off + 2;

    auto read_arg = [&](bool allow_end) -> bool {
        Arg a;
        uint8_t t = read<uint8_t>(data, p);
        if (t > FLOAT) {
            a.type = TEXT_LABEL;
            if (p + 8 > data.size()) throw std::runtime_error("text label past end at " + hex(p));
            std::memcpy(a.text, data.data() + p, 8);
            p += 8;
            ins.args.push_back(a);
            return true;
        }
        a.type = ArgType(t);
        ++p;
        switch (a.type) {
        case END_ARGS:
            if (!allow_end) throw std::runtime_error("unexpected END_ARGS at " + hex(p - 1));
            return false;
        case INT32: a.i = read<int32_t>(data, p); p += 4; break;
        case GLOBAL_VAR:
        case LOCAL_VAR: a.i = read<uint16_t>(data, p); p += 2; break;
        case INT8: a.i = read<int8_t>(data, p); p += 1; break;
        case INT16: a.i = read<int16_t>(data, p); p += 2; break;
        case FLOAT: a.f = read<float>(data, p); p += 4; break;
        default: break;
        }
        ins.args.push_back(a);
        return true;
    };

    int fixed = ins.info->num_params - (ins.info->variadic ? 1 : 0);
    for (int i = 0; i < fixed; ++i) read_arg(false);
    if (ins.info->variadic)
        while (read_arg(true)) {}
    ins.size = p - off;
    return ins;
}

std::string format(const Script& s, const Instruction& ins) {
    std::string out = hex(ins.offset) + ": " + (ins.negated ? "NOT " : "") + ins.info->name;
    char b[64];
    for (size_t i = 0; i < ins.args.size(); ++i) {
        const Arg& a = ins.args[i];
        bool label = i < 8 && (ins.info->label_mask >> i & 1);
        switch (a.type) {
        case TEXT_LABEL: std::snprintf(b, sizeof b, " '%s'", a.text); break;
        case GLOBAL_VAR: std::snprintf(b, sizeof b, " &%d", a.i); break;
        case LOCAL_VAR: std::snprintf(b, sizeof b, " %d@", a.i); break;
        case FLOAT: std::snprintf(b, sizeof b, " %g", a.f); break;
        default:
            if (label)
                std::snprintf(b, sizeof b, " @%X", s.resolve_label(a.i, ins.offset));
            else
                std::snprintf(b, sizeof b, " %d", a.i);
        }
        out += b;
    }
    return out;
}

}  // namespace scm
