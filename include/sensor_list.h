#pragma once
// List of Airthings serial numbers this gateway reads, stored in flash as
// comma-separated text. Pure C++ so it can be unit-tested on a PC.

#include <stdint.h>
#include <string>
#include <vector>

namespace sensorlist {

static const size_t MAX_SENSORS = 8;

// Exactly 10 digits, e.g. "2950043963".
inline bool parseSerial(const std::string &s, uint32_t &out) {
    if (s.size() != 10) return false;
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + (uint64_t)(c - '0');
    }
    if (v > 0xFFFFFFFFULL) return false;
    out = (uint32_t)v;
    return true;
}

inline std::vector<uint32_t> parseList(const std::string &s) {
    std::vector<uint32_t> out;
    std::string cur;
    for (size_t i = 0; i <= s.size(); i++) {
        char c = i < s.size() ? s[i] : ',';
        if (c == ',' || c == '\n' || c == ' ') {
            uint32_t v;
            bool dup = false;
            if (parseSerial(cur, v)) {
                for (uint32_t x : out) dup |= (x == v);
                if (!dup && out.size() < MAX_SENSORS) out.push_back(v);
            }
            cur.clear();
        } else {
            cur += c;
        }
    }
    return out;
}

inline std::string serializeList(const std::vector<uint32_t> &list) {
    std::string s;
    for (size_t i = 0; i < list.size(); i++) {
        if (i) s += ',';
        s += std::to_string(list[i]);
    }
    return s;
}

}  // namespace sensorlist
