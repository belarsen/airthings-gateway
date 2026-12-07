#pragma once
// Sensor name table: serial number -> human-readable name, plus small
// helpers for the serial CLI. Pure C++ (no Arduino dependencies) so it can be
// unit-tested on a PC. Stored in flash (NVS) as text, one "serial=name" per line.

#include <cctype>
#include <stdint.h>
#include <string>
#include <vector>

namespace nametable {

static const size_t MAX_NAME_LEN = 32;
static const size_t MAX_ENTRIES  = 32;

struct Entry {
    uint32_t    serial;
    std::string name;
};

inline std::string lower(std::string s) {
    for (char &c : s) c = (char)tolower((unsigned char)c);
    return s;
}

// Names become part of MQTT topics (airthings/<name>/state), so keep them to
// safe characters, and keep "gateway" free for the gateway's own topics.
inline bool validName(const std::string &n) {
    if (n.empty() || n.size() > MAX_NAME_LEN) return false;
    if (lower(n) == "gateway") return false;
    for (char c : n) {
        if (!isalnum((unsigned char)c) && c != '-' && c != '_') return false;
    }
    return true;
}

inline int findSerial(const std::vector<Entry> &t, uint32_t serial) {
    for (size_t i = 0; i < t.size(); i++)
        if (t[i].serial == serial) return (int)i;
    return -1;
}

inline int findName(const std::vector<Entry> &t, const std::string &name) {
    for (size_t i = 0; i < t.size(); i++)
        if (lower(t[i].name) == lower(name)) return (int)i;
    return -1;
}

inline std::vector<Entry> parseTable(const std::string &s) {
    std::vector<Entry> t;
    size_t pos = 0;
    while (pos < s.size() && t.size() < MAX_ENTRIES) {
        size_t end = s.find('\n', pos);
        if (end == std::string::npos) end = s.size();
        std::string line = s.substr(pos, end - pos);
        pos = end + 1;
        size_t eq = line.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        uint64_t v = 0;
        bool digits = true;
        for (size_t i = 0; i < eq; i++) {
            if (line[i] < '0' || line[i] > '9') { digits = false; break; }
            v = v * 10 + (uint64_t)(line[i] - '0');
        }
        if (!digits || v > 0xFFFFFFFFULL) continue;
        Entry e{(uint32_t)v, line.substr(eq + 1)};
        if (!validName(e.name) || findSerial(t, e.serial) >= 0) continue;
        t.push_back(e);
    }
    return t;
}

inline std::string serializeTable(const std::vector<Entry> &t) {
    std::string s;
    for (const Entry &e : t) s += std::to_string(e.serial) + "=" + e.name + "\n";
    return s;
}

// Accepts "60:98:66:A7:22:1B", "60-98-66-a7-22-1b" or "609866a7221b"
// and returns 12 lowercase hex digits.
inline bool normalizeMac(const std::string &in, std::string &out) {
    std::string hex;
    for (char c : in) {
        if (c == ':' || c == '-' || c == '.') continue;
        if (!isxdigit((unsigned char)c)) return false;
        hex += (char)tolower((unsigned char)c);
    }
    if (hex.size() != 12) return false;
    out = hex;
    return true;
}

// "a4cf12345678" -> "A4:CF:12:34:56:78"
inline std::string formatMac(const std::string &mac12) {
    std::string out;
    for (size_t i = 0; i < mac12.size(); i++) {
        if (i > 0 && i % 2 == 0) out += ':';
        out += (char)toupper((unsigned char)mac12[i]);
    }
    return out;
}

// Split a command line on spaces/tabs.
inline std::vector<std::string> tokenize(const std::string &line) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : line) {
        if (c == ' ' || c == '\t') {
            if (!cur.empty()) out.push_back(cur), cur.clear();
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

}  // namespace nametable
