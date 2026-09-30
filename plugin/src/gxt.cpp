#include "gxt.hpp"

#include <cstring>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace gxt {

namespace {

uint32_t u32(const std::vector<uint8_t>& d, size_t off) {
    if (off + 4 > d.size()) throw std::runtime_error("gxt: read past end");
    uint32_t v;
    std::memcpy(&v, d.data() + off, 4);
    return v;
}

std::string name8(const std::vector<uint8_t>& d, size_t off) {
    if (off + 8 > d.size()) throw std::runtime_error("gxt: read past end");
    const char* p = reinterpret_cast<const char*>(d.data() + off);
    return std::string(p, strnlen(p, 8));
}

}  // namespace

void Text::load(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open " + path);
    data_.assign(std::istreambuf_iterator<char>(f), {});
    if (data_.size() < 8 || std::memcmp(data_.data(), "TABL", 4) != 0) throw std::runtime_error("gxt: no TABL");
    uint32_t size = u32(data_, 4);
    for (size_t e = 8; e + 12 <= 8 + size; e += 12) tables_[name8(data_, e)] = u32(data_, e + 8);
    main_ = read_table(8 + size);   // MAIN's TKEY follows the TABL chunk directly
}

// TKEY: u32 size, entries {u32 offset into TDAT, char key[8]}; TDAT: u32 size,
// UTF-16 strings. Only ASCII survives: VC's accented glyphs are not in a
// VC:MP chat/announce string anyway.
Text::Table Text::read_table(size_t off) const {
    if (off + 8 > data_.size() || std::memcmp(data_.data() + off, "TKEY", 4) != 0)
        throw std::runtime_error("gxt: no TKEY");
    uint32_t ksize = u32(data_, off + 4);
    size_t keys = off + 8, tdat = keys + ksize;
    if (tdat + 8 > data_.size() || std::memcmp(data_.data() + tdat, "TDAT", 4) != 0)
        throw std::runtime_error("gxt: no TDAT");
    size_t chars = tdat + 8, end = chars + u32(data_, tdat + 4);
    if (end > data_.size()) throw std::runtime_error("gxt: TDAT past end");
    Table t;
    for (size_t e = keys; e + 12 <= keys + ksize; e += 12) {
        std::string s;
        for (size_t p = chars + u32(data_, e); p + 2 <= end; p += 2) {
            uint16_t c = uint16_t(data_[p] | data_[p + 1] << 8);
            if (!c) break;
            s += c < 128 ? char(c) : '?';
        }
        t[name8(data_, e + 4)] = std::move(s);
    }
    return t;
}

bool Text::load_mission(const std::string& table) {
    auto it = tables_.find(table);
    if (it == tables_.end() || table == "MAIN") return false;
    mission_ = read_table(it->second + 8);   // 8-byte table name, then TKEY
    return true;
}

std::string Text::get(const std::string& key) const {
    if (auto it = main_.find(key); it != main_.end()) return it->second;
    if (auto it = mission_.find(key); it != mission_.end()) return it->second;
    return key;
}

}  // namespace gxt
