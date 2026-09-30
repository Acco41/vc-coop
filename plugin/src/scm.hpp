// main.scm: file layout and instruction decoding (GTA Vice City, PC 1.0).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace scm {

// Parameter type bytes, as CRunningScript::CollectParameters reads them.
// A first byte outside 0..6 is not a type: it is the first character of a
// raw 8-byte text label (GXT key, zone name), which carries no type byte.
enum ArgType : uint8_t {
    END_ARGS = 0,   // terminates a variadic 'arguments' list
    INT32 = 1,
    GLOBAL_VAR = 2, // u16 offset into the global variable space
    LOCAL_VAR = 3,  // u16 local index
    INT8 = 4,
    INT16 = 5,
    FLOAT = 6,
    TEXT_LABEL = 0xFF,   // ours, not a wire value
};

struct Arg {
    ArgType type;
    int32_t i = 0;       // INT*, and the offset/index for *_VAR
    float f = 0;
    char text[9] = {};   // TEXT_LABEL, NUL-terminated
};

struct OpInfo {
    uint16_t id;
    uint8_t num_params;
    uint8_t num_outputs;    // trailing params that are result variables
    uint8_t variadic;       // last param is an END_ARGS-terminated list
    uint8_t is_condition;
    uint8_t label_mask;     // bit i = param i is a code label
    uint32_t char_mask;     // bit i = param i is a ped handle
    uint32_t car_mask;      // bit i = param i is a vehicle handle
    uint32_t model_mask;    // bit i = param i is a model id (negative = main.scm model table)
    const char* name;
};

const OpInfo* op_info(uint16_t id);   // nullptr = not a VC command

struct Instruction {
    uint32_t offset = 0, size = 0;
    uint16_t opcode = 0;    // without the NOT bit
    bool negated = false;   // bit 15: the condition result is inverted
    const OpInfo* info = nullptr;
    std::vector<Arg> args;  // variadic list included, END_ARGS excluded
};

struct Script {
    std::vector<uint8_t> data;
    uint32_t globals_offset = 0, globals_size = 0;   // variable space
    std::vector<std::string> models;                 // index 0 unused
    uint32_t main_size = 0;                          // MAIN = [0, main_size)
    uint32_t largest_mission = 0;
    uint32_t code_start = 0;                         // first MAIN instruction
    std::vector<uint32_t> missions;                  // absolute start offsets

    // Throws std::runtime_error on a malformed header.
    static Script load(const std::string& path);

    // Throws std::runtime_error on an unknown opcode or data past the end.
    Instruction decode(uint32_t offset) const;

    // End of the code region an offset belongs to (MAIN or one mission).
    uint32_t region_end(uint32_t offset) const;
    // Base for negative (mission-relative) labels at `offset`; 0 in MAIN.
    uint32_t region_base(uint32_t offset) const;
    // A label argument -> absolute file offset. Negative = mission-relative.
    uint32_t resolve_label(int32_t label, uint32_t at) const {
        return label < 0 ? region_base(at) + uint32_t(-label) : uint32_t(label);
    }
};

std::string format(const Script& s, const Instruction& ins);

}  // namespace scm
