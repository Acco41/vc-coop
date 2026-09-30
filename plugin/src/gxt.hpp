// Vice City GXT text (TEXT/american.gxt), as CText loads it: a TABL of
// named tables, the MAIN table's TKEY/TDAT right after it, and one
// TKEY/TDAT per mission table that LOAD_MISSION_TEXT switches in.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace gxt {

class Text {
public:
    // Throws std::runtime_error if the file is missing or malformed.
    void load(const std::string& path);
    // LOAD_MISSION_TEXT. Unknown tables keep the previous one, like the game.
    bool load_mission(const std::string& table);
    // MAIN first, then the mission table. Missing keys come back as the key.
    std::string get(const std::string& key) const;

private:
    using Table = std::map<std::string, std::string>;
    Table read_table(size_t tkey_offset) const;

    std::vector<uint8_t> data_;
    std::map<std::string, size_t> tables_;   // name -> file offset
    Table main_, mission_;
};

}  // namespace gxt
