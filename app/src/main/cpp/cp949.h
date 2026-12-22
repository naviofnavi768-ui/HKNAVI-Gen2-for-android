#pragma once
// Korean code page 949 <-> UTF-16
#include "cp949_table.h"
#include <string>
#include <unordered_map>

namespace cp949 {

inline std::u16string toWide(const char* s, size_t len) {
    std::u16string out;
    for (size_t i = 0; i < len; i++) {
        const uint8_t c = (uint8_t)s[i];
        if (c < 0x80) { out += (char16_t)c; continue; }
        const uint8_t t = i + 1 < len ? (uint8_t)s[i + 1] : 0;
        const uint16_t w = c >= 0x81 && c <= 0xFE && t >= 0x41 && t <= 0xFE ? k_cp949[(c - 0x81) * 190 + (t - 0x41)] : 0;
        if (w) { out += (char16_t)w; i++; }
        else out += (char16_t)c;
    }
    return out;
}

inline std::string fromWide(const char16_t* s, size_t len) {
    static const std::unordered_map<uint16_t, uint16_t> reverse = [] {
        std::unordered_map<uint16_t, uint16_t> m;
        for (int i = 0; i < 126 * 190; i++)
            if (k_cp949[i]) m.emplace(k_cp949[i], (uint16_t)(((i / 190 + 0x81) << 8) | (i % 190 + 0x41)));
        return m;
    }();
    std::string out;
    for (size_t i = 0; i < len; i++) {
        const uint16_t w = s[i];
        if (w < 0x80) { out += (char)w; continue; }
        auto it = reverse.find(w);
        if (it != reverse.end()) { out += (char)(it->second >> 8); out += (char)it->second; }
        else out += w < 0x100 ? (char)w : '?';
    }
    return out;
}

} // namespace cp949
