#pragma once
// printf/scanf for guest format strings and guest argument lists
#include "cp949.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>

namespace guestfmt {

using NextArg = std::function<uint32_t()>;        // next 32-bit word of the argument list
using Mem = std::function<uint8_t*(uint32_t)>;    // guest address -> host pointer, or null

inline size_t wlen(const char16_t* s, size_t max = SIZE_MAX) {
    size_t n = 0;
    while (n < max && s[n]) n++;
    return n;
}

// C is char or char16_t. In the wide functions %s and %c take wide arguments, %S and %C narrow.
template <typename C>
std::basic_string<C> format(const C* f, const NextArg& next, const Mem& mem) {
    constexpr bool wide = sizeof(C) == 2;
    std::basic_string<C> out;
    auto pad = [&](std::basic_string<C> s, int width, bool left) {
        const size_t fill = width > (int)s.size() ? width - s.size() : 0;
        if (!left) out.append(fill, (C)' ');
        out += s;
        if (left) out.append(fill, (C)' ');
    };
    while (*f) {
        if (*f != '%') { out += *f++; continue; }
        const C* start = f++;
        if (*f == '%') { out += *f++; continue; }
        std::string flags;
        bool left = false;
        for (; *f && *f < 0x80 && strchr("-+ 0#", (char)*f); f++) { flags += (char)*f; left |= *f == '-'; }
        int width = 0, prec = -1;
        if (*f == '*') { width = (int)next(); f++; if (width < 0) { left = true; flags += '-'; width = -width; } }
        else while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
        if (*f == '.') {
            f++; prec = 0;
            if (*f == '*') { prec = (int)next(); f++; }
            else while (*f >= '0' && *f <= '9') prec = prec * 10 + (*f++ - '0');
        }
        if (width > 4096) width = 4096;
        if (prec > 4096) prec = 4096;
        bool is64 = false, isshort = false, islong = false;
        for (;; f++) {
            if (*f == 'I' && f[1] == '6' && f[2] == '4') { is64 = true; f += 2; }
            else if (*f == 'I' && f[1] == '3' && f[2] == '2') f += 2;
            else if (*f == 'l') { is64 |= islong; islong = true; }
            else if (*f == 'w') islong = true;
            else if (*f == 'h') isshort = true;
            else if (*f != 'L') break;
        }
        const char conv = *f < 0x80 ? (char)*f : 0;
        if (!conv) { out.append(start, f); continue; }
        f++;
        std::string spec = "%" + flags;
        if (width) spec += std::to_string(width);
        if (prec >= 0) spec += "." + std::to_string(prec);
        char buf[8800];
        int len = 0;
        switch (conv) {
            case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': {
                uint64_t v = next();
                if (is64) v |= (uint64_t)next() << 32;
                else if (conv == 'd' || conv == 'i') v = isshort ? (uint64_t)(int64_t)(int16_t)v : (uint64_t)(int64_t)(int32_t)v;
                else if (isshort) v &= 0xFFFF;
                len = snprintf(buf, sizeof(buf), (spec + "ll" + conv).c_str(), (unsigned long long)v);
                break;
            }
            case 'p':
                len = snprintf(buf, sizeof(buf), "%08X", next());
                break;
            case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': {
                uint64_t v = next();
                v |= (uint64_t)next() << 32;
                double d;
                memcpy(&d, &v, 8);
                len = snprintf(buf, sizeof(buf), (spec + conv).c_str(), d);
                break;
            }
            case 'c': case 'C': case 's': case 'S': {
                const bool wide_arg = isshort ? false : islong ? true : wide == (conv == 'c' || conv == 's');
                const uint32_t v = next();
                std::u16string ws;
                std::string ns;
                if (conv == 'c' || conv == 'C') {
                    if (wide_arg) ws = std::u16string(1, (char16_t)v); else ns = std::string(1, (char)v);
                } else if (const uint8_t* p = v ? mem(v) : nullptr) {
                    const size_t max = prec >= 0 ? (size_t)prec : 65536;
                    if (wide_arg) ws.assign((const char16_t*)p, wlen((const char16_t*)p, max));
                    else ns.assign((const char*)p, strnlen((const char*)p, max));
                } else {
                    (wide_arg ? (void)(ws = u"(null)") : (void)(ns = "(null)"));
                }
                if constexpr (wide) pad(wide_arg ? ws : cp949::toWide(ns.data(), ns.size()), width, left);
                else pad(wide_arg ? cp949::fromWide(ws.data(), ws.size()) : ns, width, left);
                continue;
            }
            case 'n': next(); continue;
            default: out += (C)conv; continue;
        }
        if (len >= (int)sizeof(buf)) len = sizeof(buf) - 1;
        for (int i = 0; i < len; i++) out += (C)buf[i];
    }
    return out;
}

struct Source {
    std::function<int()> get;         // next character or -1
    std::function<void(int)> unget;
};

inline int scan(Source src, const char* f, const NextArg& next, const Mem& mem) {
    int matched = 0;
    long consumed = 0;
    auto get = [&] { int c = src.get(); if (c >= 0) consumed++; return c; };
    auto unget = [&](int c) { if (c >= 0) { src.unget(c); consumed--; } };
    auto space = [](int c) { return c == ' ' || (c >= 9 && c <= 13); };
    auto skip = [&] { int c; while (space(c = get())) {} unget(c); };
    auto fail = [&](int c) { return c < 0 && matched == 0 ? -1 : matched; };

    while (*f) {
        if (space((uint8_t)*f)) { skip(); f++; continue; }
        if (*f != '%' || f[1] == '%') {
            if (*f == '%') { f++; skip(); }
            int c = get();
            if (c != (uint8_t)*f) { unget(c); return fail(c); }
            f++;
            continue;
        }
        f++;
        bool discard = false;
        if (*f == '*') { discard = true; f++; }
        int width = 0;
        while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
        int size = 4;
        bool l = false;
        for (;; f++) {
            if (*f == 'h') size = size == 2 ? 1 : 2;
            else if (*f == 'l') { if (l) size = 8; l = true; }
            else if (*f == 'I' && f[1] == '6' && f[2] == '4') { size = 8; f += 2; }
            else if (*f != 'L') break;
        }
        const char conv = *f;
        if (!conv) break;
        f++;
        const int limit = width ? width : 4096;
        if (conv == 'n') {
            if (!discard) if (uint8_t* p = mem(next())) { int32_t n = (int32_t)consumed; memcpy(p, &n, 4); }
            continue;
        }
        if (conv != 'c' && conv != '[') skip();
        std::string tok;
        int c = -1;
        if (conv == 'c' || conv == 's' || conv == '[') {
            bool set[256] = {}, invert = false;
            if (conv == '[') {
                if (*f == '^') { invert = true; f++; }
                bool first = true;
                for (; *f && (first || *f != ']'); f++, first = false) {
                    if (f[1] == '-' && f[2] && f[2] != ']') {
                        for (int k = (uint8_t)*f; k <= (uint8_t)f[2]; k++) set[k] = true;
                        f += 2;
                    } else set[(uint8_t)*f] = true;
                }
                if (*f) f++;
            }
            const int max = conv == 'c' ? (width ? width : 1) : width ? width : 1 << 20;
            while ((int)tok.size() < max) {
                c = get();
                if (c < 0) break;
                if ((conv == 's' && space(c)) || (conv == '[' && set[c] == invert)) { unget(c); break; }
                tok += (char)c;
            }
            if (tok.empty() || (conv == 'c' && (int)tok.size() < max)) return fail(c);
            if (!discard) {
                if (uint8_t* p = mem(next())) memcpy(p, tok.data(), tok.size() + (conv != 'c'));
                matched++;
            }
            continue;
        }
        const bool real = strchr("efgEG", conv) != nullptr;
        int base = conv == 'x' || conv == 'X' || conv == 'p' ? 16 : conv == 'o' ? 8 : conv == 'i' ? 0 : 10;
        bool digits = false, dot = false, exponent = false;
        while ((int)tok.size() < limit) {
            c = get();
            bool ok = false;
            const char prev = tok.empty() ? 0 : tok.back();
            if (c == '+' || c == '-') ok = tok.empty() || (exponent && (prev == 'e' || prev == 'E'));
            else if (real) {
                if (c >= '0' && c <= '9') ok = digits = true;
                else if (c == '.' && !dot && !exponent) ok = dot = true;
                else if ((c == 'e' || c == 'E') && digits && !exponent) ok = exponent = true;
            } else if ((c == 'x' || c == 'X') && (base == 16 || base == 0) && (tok == "0" || tok == "-0" || tok == "+0")) {
                ok = true;
                base = 16;
            } else if (c >= 0) {
                const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
                            : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 99;
                ok = d < (base ? base : 10);
                digits |= ok;
            }
            if (!ok) { unget(c); break; }
            tok += (char)c;
        }
        if (!digits) return fail(tok.empty() ? c : 0);
        if (discard) continue;
        uint8_t* p = mem(next());
        matched++;
        if (!p) continue;
        if (real) {
            const double d = strtod(tok.c_str(), nullptr);
            if (l) memcpy(p, &d, 8);
            else { float s = (float)d; memcpy(p, &s, 4); }
        } else {
            const uint64_t v = tok.find('-') != std::string::npos ? (uint64_t)strtoll(tok.c_str(), nullptr, base)
                                                                  : strtoull(tok.c_str(), nullptr, base);
            memcpy(p, &v, size);
        }
    }
    return matched;
}

} // namespace guestfmt
