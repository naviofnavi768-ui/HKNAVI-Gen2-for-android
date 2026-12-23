// coredll functions that the navigation program does not import but its DLLs may
#include "wince_api.h"
#include "dynarmic_emu.h"
#include "pe_loader.h"
#include "vfs.h"
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwctype>
#include <sys/stat.h>
#include <unistd.h>

#define GPTR(addr) (emu_.getMemPtr((uint32_t)(addr)))

namespace {

template <typename C> C lowerOf(C c) { return c >= 'A' && c <= 'Z' ? (C)(c + 32) : c; }
template <typename C> C upperOf(C c) { return c >= 'a' && c <= 'z' ? (C)(c - 32) : c; }

template <typename C>
int compare(const C* a, const C* b, uint32_t n, bool fold) {
    using U = std::make_unsigned_t<std::conditional_t<sizeof(C) == 2, uint16_t, uint8_t>>;
    for (; n; n--, a++, b++) {
        const U x = (U)(fold ? lowerOf(*a) : *a), y = (U)(fold ? lowerOf(*b) : *b);
        if (x != y) return x < y ? -1 : 1;
        if (!x) break;
    }
    return 0;
}

template <typename C> uint32_t spanOf(const C* s, const C* set, bool in) {
    uint32_t n = 0;
    for (; s[n]; n++) {
        const C* p = set;
        while (*p && *p != s[n]) p++;
        if ((*p != 0) != in) break;
    }
    return n;
}

template <typename C> void number(C* out, uint64_t v, bool negative, uint32_t radix) {
    char b[70];
    int n = 0;
    if (radix < 2 || radix > 36) radix = 10;
    do { const int d = (int)(v % radix); b[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); v /= radix; } while (v);
    if (negative) *out++ = '-';
    while (n) *out++ = (C)b[--n];
    *out = 0;
}

} // namespace

void WinCEApi::registerCrt() {
    auto add = [this](const char* name, ApiFunction f) {
        if (!loader_.getApiAddress("coredll.dll", name)) loader_.registerApi("coredll.dll", name, std::move(f));
    };
    auto str = [this](uint32_t p) { return (char*)(p ? GPTR(p) : nullptr); };
    auto wstr = [this](uint32_t p) { return (char16_t*)(p ? GPTR(p) : nullptr); };
    static const auto real = [](const uint32_t* a) { double d; memcpy(&d, a, 8); return d; };
    static const auto put = [](uint32_t* a, double d) { uint32_t w[2]; memcpy(w, &d, 8); a[1] = w[1]; return w[0]; };

    // Comparing, searching
    add("wcsncmp", [=](uint32_t* a, int) -> uint32_t { return compare(wstr(a[0]), wstr(a[1]), a[2], false); });
    add("_wcsnicmp", [=](uint32_t* a, int) -> uint32_t { return compare(wstr(a[0]), wstr(a[1]), a[2], true); });
    add("strncmp", [=](uint32_t* a, int) -> uint32_t { return compare(str(a[0]), str(a[1]), a[2], false); });
    add("_strnicmp", [=](uint32_t* a, int) -> uint32_t { return compare(str(a[0]), str(a[1]), a[2], true); });
    add("_stricmp", [=](uint32_t* a, int) -> uint32_t { return compare(str(a[0]), str(a[1]), UINT32_MAX, true); });
    add("_memicmp", [=](uint32_t* a, int) -> uint32_t {
        const char *x = str(a[0]), *y = str(a[1]);
        for (uint32_t i = 0; i < a[2]; i++)
            if (lowerOf(x[i]) != lowerOf(y[i])) return (uint8_t)lowerOf(x[i]) - (uint8_t)lowerOf(y[i]);
        return 0;
    });
    add("memchr", [=](uint32_t* a, int) -> uint32_t {
        const char* s = str(a[0]);
        const void* p = s && a[2] ? memchr(s, (int)a[1], a[2]) : nullptr;
        return p ? a[0] + (uint32_t)((const char*)p - s) : 0;
    });
    add("strcspn", [=](uint32_t* a, int) -> uint32_t { return spanOf(str(a[0]), str(a[1]), false); });
    add("strspn", [=](uint32_t* a, int) -> uint32_t { return spanOf(str(a[0]), str(a[1]), true); });
    add("wcscspn", [=](uint32_t* a, int) -> uint32_t { return spanOf(wstr(a[0]), wstr(a[1]), false); });
    add("wcsspn", [=](uint32_t* a, int) -> uint32_t { return spanOf(wstr(a[0]), wstr(a[1]), true); });
    add("strpbrk", [=](uint32_t* a, int) -> uint32_t {
        const uint32_t n = spanOf(str(a[0]), str(a[1]), false);
        return str(a[0])[n] ? a[0] + n : 0;
    });
    add("wcspbrk", [=](uint32_t* a, int) -> uint32_t {
        const uint32_t n = spanOf(wstr(a[0]), wstr(a[1]), false);
        return wstr(a[0])[n] ? a[0] + n * 2 : 0;
    });
    add("wcstok", [=, next = 0u](uint32_t* a, int) mutable -> uint32_t {
        uint32_t s = a[0] ? a[0] : next;
        if (!s) return 0;
        s += spanOf(wstr(s), wstr(a[1]), true) * 2;
        if (!*wstr(s)) { next = 0; return 0; }
        const uint32_t end = s + spanOf(wstr(s), wstr(a[1]), false) * 2;
        next = *wstr(end) ? end + 2 : 0;
        *wstr(end) = 0;
        return s;
    });

    // Copying, changing
    add("strncat", [=](uint32_t* a, int) -> uint32_t { if (a[1]) strncat(str(a[0]), str(a[1]), a[2]); return a[0]; });
    add("wcsncat", [=](uint32_t* a, int) -> uint32_t {
        auto *d = wstr(a[0]); auto* s = wstr(a[1]);
        while (*d) d++;
        for (uint32_t n = a[2]; n && *s; n--) *d++ = *s++;
        *d = 0;
        return a[0];
    });
    add("_strdup", [=, this](uint32_t* a, int) -> uint32_t {
        if (!a[0]) return 0;
        const uint32_t n = (uint32_t)strlen(str(a[0])) + 1, p = emu_.guestAlloc(n);
        if (p) memcpy(GPTR(p), str(a[0]), n);
        return p;
    });
    add("_wcsdup", [=, this](uint32_t* a, int) -> uint32_t {
        if (!a[0]) return 0;
        const uint32_t n = ((uint32_t)std::char_traits<char16_t>::length(wstr(a[0])) + 1) * 2, p = emu_.guestAlloc(n);
        if (p) memcpy(GPTR(p), GPTR(a[0]), n);
        return p;
    });
    add("_memccpy", [=](uint32_t* a, int) -> uint32_t {
        for (uint32_t i = 0; i < a[3]; i++) {
            str(a[0])[i] = str(a[1])[i];
            if ((uint8_t)str(a[1])[i] == (uint8_t)a[2]) return a[0] + i + 1;
        }
        return 0;
    });
    add("_swab", [=](uint32_t* a, int) -> uint32_t {
        for (uint32_t i = 0; i + 1 < a[2]; i += 2) {
            const char x = str(a[0])[i], y = str(a[0])[i + 1];
            str(a[1])[i] = y; str(a[1])[i + 1] = x;
        }
        return 0;
    });
    add("toupper", [](uint32_t* a, int) -> uint32_t { return upperOf(a[0]); });
    add("tolower", [](uint32_t* a, int) -> uint32_t { return lowerOf(a[0]); });
    add("towupper", [](uint32_t* a, int) -> uint32_t { return upperOf(a[0]); });
    add("towlower", [](uint32_t* a, int) -> uint32_t { return lowerOf(a[0]); });
    add("_strlwr", [=](uint32_t* a, int) -> uint32_t { for (char* p = str(a[0]); *p; p++) *p = lowerOf(*p); return a[0]; });
    add("_strupr", [=](uint32_t* a, int) -> uint32_t { for (char* p = str(a[0]); *p; p++) *p = upperOf(*p); return a[0]; });
    add("_wcslwr", [=](uint32_t* a, int) -> uint32_t { for (char16_t* p = wstr(a[0]); *p; p++) *p = lowerOf(*p); return a[0]; });
    add("_wcsupr", [=](uint32_t* a, int) -> uint32_t { for (char16_t* p = wstr(a[0]); *p; p++) *p = upperOf(*p); return a[0]; });
    // A single character may be passed in place of the pointer
    add("CharUpperW", [=](uint32_t* a, int) -> uint32_t {
        if (!(a[0] >> 16)) return upperOf(a[0]);
        for (char16_t* p = wstr(a[0]); *p; p++) *p = upperOf(*p);
        return a[0];
    });
    add("CharLowerW", [=](uint32_t* a, int) -> uint32_t {
        if (!(a[0] >> 16)) return lowerOf(a[0]);
        for (char16_t* p = wstr(a[0]); *p; p++) *p = lowerOf(*p);
        return a[0];
    });
    // Character classes: upper 1, lower 2, digit 4, space 8, punctuation 10, control 20, blank 40, hex 80, letter 100
    for (const char* n : {"iswctype", "_isctype"}) add(n, [](uint32_t* a, int) -> uint32_t {
        const uint32_t c = a[0];
        uint32_t t = 0;
        if (c < 0x80) {
            if (isupper((int)c)) t |= 0x101;
            if (islower((int)c)) t |= 0x102;
            if (isdigit((int)c)) t |= 4;
            if (isspace((int)c)) t |= 8;
            if (ispunct((int)c)) t |= 0x10;
            if (iscntrl((int)c)) t |= 0x20;
            if (c == ' ') t |= 0x40;
            if (isxdigit((int)c)) t |= 0x80;
        } else if (c < 0x10000 && iswalpha((wint_t)c)) {
            t = 0x100;
        }
        return t & a[1];
    });

    // Numbers
    for (const char* name : {"strtol", "strtoul", "wcstol", "wcstoul"}) {
        const bool wide = name[0] == 'w', uns = strchr(name + 5, 'u');
        add(name, [=, this](uint32_t* a, int) -> uint32_t {
            std::string s;
            for (uint32_t i = 0; s.size() < 80; i++) {
                const uint32_t c = wide ? wstr(a[0])[i] : (uint8_t)str(a[0])[i];
                if (!c || c >= 0x80) break;
                s += (char)c;
            }
            char* end;
            const int64_t v = strtoll(s.c_str(), &end, (int)a[2]);
            if (a[1]) emu_.write32(a[1], a[0] + (uint32_t)(end - s.c_str()) * (wide ? 2 : 1));
            return uns ? (uint32_t)std::clamp<int64_t>(v, INT_MIN, UINT_MAX) : (uint32_t)std::clamp<int64_t>(v, INT_MIN, INT_MAX);
        });
    }
    for (const char* name : {"strtod", "wcstod"}) {
        const bool wide = name[0] == 'w';
        add(name, [=, this](uint32_t* a, int) -> uint32_t {
            std::string s;
            for (uint32_t i = 0; s.size() < 80; i++) {
                const uint32_t c = wide ? wstr(a[0])[i] : (uint8_t)str(a[0])[i];
                if (!c || c >= 0x80) break;
                s += (char)c;
            }
            char* end;
            const double v = strtod(s.c_str(), &end);
            if (a[1]) emu_.write32(a[1], a[0] + (uint32_t)(end - s.c_str()) * (wide ? 2 : 1));
            return put(a, v);
        });
    }
    for (const char* n : {"_itow", "_ltow", "_ultow"}) add(n, [=, uns = n[1] == 'u'](uint32_t* a, int) -> uint32_t {
        const bool neg = !uns && a[2] == 10 && (int32_t)a[0] < 0;
        number(wstr(a[1]), neg ? (uint64_t)-(int64_t)(int32_t)a[0] : a[0], neg, a[2]);
        return a[1];
    });
    for (const char* n : {"_itoa", "_ltoa", "_ultoa"}) add(n, [=, uns = n[1] == 'u'](uint32_t* a, int) -> uint32_t {
        const bool neg = !uns && a[2] == 10 && (int32_t)a[0] < 0;
        number(str(a[1]), neg ? (uint64_t)-(int64_t)(int32_t)a[0] : a[0], neg, a[2]);
        return a[1];
    });
    add("labs", [](uint32_t* a, int) -> uint32_t { return (int32_t)a[0] < 0 ? 0 - a[0] : a[0]; });
    struct Fn { const char* name; double (*f)(double); };
    for (Fn f : std::initializer_list<Fn>{{"ceil", ceil}, {"floor", floor}, {"log", log}, {"log10", log10}, {"exp", exp},
             {"sin", sin}, {"cos", cos}, {"tan", tan}, {"asin", asin}, {"acos", acos}, {"atan", atan}})
        add(f.name, [f](uint32_t* a, int) -> uint32_t { return put(a, f.f(real(a))); });
    add("fmod", [](uint32_t* a, int) -> uint32_t { return put(a, fmod(real(a), real(a + 2))); });
    add("pow", [](uint32_t* a, int) -> uint32_t { return put(a, pow(real(a), real(a + 2))); });
    add("atan2", [](uint32_t* a, int) -> uint32_t { return put(a, atan2(real(a), real(a + 2))); });
    add("_hypot", [](uint32_t* a, int) -> uint32_t { return put(a, hypot(real(a), real(a + 2))); });
    add("ldexp", [](uint32_t* a, int) -> uint32_t { return put(a, ldexp(real(a), (int)a[2])); });
    add("modf", [this](uint32_t* a, int) -> uint32_t {
        double whole;
        const double part = modf(real(a), &whole);
        if (a[2]) memcpy(GPTR(a[2]), &whole, 8);
        return put(a, part);
    });
    add("frexp", [this](uint32_t* a, int) -> uint32_t {
        int e;
        const double m = frexp(real(a), &e);
        if (a[2]) emu_.write32(a[2], (uint32_t)e);
        return put(a, m);
    });
    add("_isnan", [](uint32_t* a, int) -> uint32_t { return std::isnan(real(a)); });
    add("_finite", [](uint32_t* a, int) -> uint32_t { return std::isfinite(real(a)); });

    for (const char* n : {"__rt_udiv64by64", "__rt_urem64by64"}) add(n, [rem = n[6] == 'r'](uint32_t* a, int) -> uint32_t {
        const uint64_t x = (uint64_t)a[1] << 32 | a[0], y = (uint64_t)a[3] << 32 | a[2];
        const uint64_t r = !y ? 0 : rem ? x % y : x / y;
        a[1] = (uint32_t)(r >> 32);
        return (uint32_t)r;
    });

    // Memory
    add("??_U@YAPAXI@Z", [this](uint32_t* a, int) -> uint32_t { return emu_.guestAlloc(a[0] ? a[0] : 1); });
    add("??_V@YAXPAX@Z", [this](uint32_t* a, int) -> uint32_t { emu_.guestFree(a[0]); return 0; });
    add("LocalSize", [this](uint32_t* a, int) -> uint32_t { return emu_.guestSize(a[0]); });
    add("HeapSize", [this](uint32_t* a, int) -> uint32_t { return emu_.guestSize(a[2]); });
    add("HeapCreate", [this](uint32_t*, int) -> uint32_t { return allocHandle(); });
    add("HeapDestroy", [](uint32_t*, int) -> uint32_t { return 1; });
    add("HeapValidate", [](uint32_t*, int) -> uint32_t { return 1; });
    for (const char* n : {"IsBadReadPtr", "IsBadWritePtr"})
        add(n, [this](uint32_t* a, int) -> uint32_t { return a[1] && (!a[0] || !GPTR(a[0]) || !GPTR(a[0] + a[1] - 1)); });
    add("GlobalMemoryStatus", [this](uint32_t* a, int) -> uint32_t {
        if (!a[0]) return 0;
        const uint32_t s[8] = {32, 50, 256u << 20, 128u << 20, 0, 0, 512u << 20, 384u << 20};
        memcpy(GPTR(a[0]), s, sizeof s);
        return 0;
    });
    add("InterlockedExchangeAdd", [this](uint32_t* a, int) -> uint32_t {
        const uint32_t old = emu_.read32(a[0]);
        emu_.write32(a[0], old + a[1]);
        return old;
    });
    add("InterlockedTestExchange", [this](uint32_t* a, int) -> uint32_t {
        const uint32_t old = emu_.read32(a[0]);
        if (old == a[1]) emu_.write32(a[0], a[2]);
        return old;
    });
    // Guest threads never interrupt each other
    add("TryEnterCriticalSection", [](uint32_t*, int) -> uint32_t { return 1; });
    add("DisableThreadLibraryCalls", [](uint32_t*, int) -> uint32_t { return 1; });
    add("FlushInstructionCache", [](uint32_t*, int) -> uint32_t { return 1; });

    // Locale: Korean
    add("GetACP", [](uint32_t*, int) -> uint32_t { return 949; });
    add("GetOEMCP", [](uint32_t*, int) -> uint32_t { return 949; });
    add("GetSystemDefaultLCID", [](uint32_t*, int) -> uint32_t { return 0x412; });
    add("GetUserDefaultLCID", [](uint32_t*, int) -> uint32_t { return 0x412; });
    add("GetSystemDefaultLangID", [](uint32_t*, int) -> uint32_t { return 0x412; });
    add("GetUserDefaultLangID", [](uint32_t*, int) -> uint32_t { return 0x412; });
    add("IsDBCSLeadByte", [](uint32_t* a, int) -> uint32_t { return (a[0] & 0xFF) >= 0x81 && (a[0] & 0xFF) <= 0xFE; });

    // Files
    add("CreateFileForMappingW", [=, this](uint32_t* a, int) -> uint32_t {
        if (!a[0]) return INVALID_HANDLE_VALUE;
        std::string path;
        for (const char16_t* p = wstr(a[0]); *p; p++) path += (char)(*p < 256 ? *p : '?');
        const int fd = vfs_.openFile(vfs_.resolve(path), a[1], a[4]);
        if (fd < 0) return INVALID_HANDLE_VALUE;
        open_files_.insert((uint32_t)fd + 0x3000);
        return (uint32_t)fd + 0x3000;
    });
    add("SetEndOfFile", [](uint32_t* a, int) -> uint32_t {
        const int fd = (int)(a[0] - 0x3000);
        return ftruncate(fd, lseek(fd, 0, SEEK_CUR)) == 0;
    });
    // Times are in 100 ns units since 1601
    add("CompareFileTime", [this](uint32_t* a, int) -> uint32_t {
        uint64_t x, y;
        memcpy(&x, GPTR(a[0]), 8); memcpy(&y, GPTR(a[1]), 8);
        return x < y ? -1 : x > y;
    });
    add("GetFileInformationByHandle", [this](uint32_t* a, int) -> uint32_t {
        struct stat st;
        if (!a[1] || fstat((int)(a[0] - 0x3000), &st) != 0) return 0;
        uint32_t info[13] = {0x80 /*FILE_ATTRIBUTE_NORMAL*/};
        const uint64_t t = ((uint64_t)st.st_mtime + 11644473600ull) * 10000000;
        for (int i : {1, 3, 5}) memcpy(info + i, &t, 8);
        info[8] = (uint32_t)((uint64_t)st.st_size >> 32);
        info[9] = (uint32_t)st.st_size;
        info[10] = 1;
        info[12] = (uint32_t)st.st_ino;
        memcpy(GPTR(a[1]), info, sizeof info);
        return 1;
    });
    // SYSTEMTIME: year, month, day of week, day, hour, minute, second, ms
    add("SystemTimeToFileTime", [this](uint32_t* a, int) -> uint32_t {
        uint16_t s[8];
        memcpy(s, GPTR(a[0]), 16);
        tm t{};
        t.tm_year = s[0] - 1900; t.tm_mon = s[1] - 1; t.tm_mday = s[3];
        t.tm_hour = s[4]; t.tm_min = s[5]; t.tm_sec = s[6];
        const uint64_t f = (uint64_t)((int64_t)timegm(&t) + 11644473600ll) * 10000000 + s[7] * 10000ull;
        memcpy(GPTR(a[1]), &f, 8);
        return 1;
    });
    add("FileTimeToSystemTime", [this](uint32_t* a, int) -> uint32_t {
        uint64_t f;
        memcpy(&f, GPTR(a[0]), 8);
        const time_t seconds = (time_t)((int64_t)(f / 10000000) - 11644473600ll);
        tm t{};
        gmtime_r(&seconds, &t);
        const uint16_t s[8] = {(uint16_t)(t.tm_year + 1900), (uint16_t)(t.tm_mon + 1), (uint16_t)t.tm_wday, (uint16_t)t.tm_mday,
                               (uint16_t)t.tm_hour, (uint16_t)t.tm_min, (uint16_t)t.tm_sec, (uint16_t)(f / 10000 % 1000)};
        memcpy(GPTR(a[1]), s, 16);
        return 1;
    });
    // GetTimeZoneInformation reports no offset, so local time is the same
    for (const char* n : {"FileTimeToLocalFileTime", "LocalFileTimeToFileTime"}) add(n, [this](uint32_t* a, int) -> uint32_t {
        memmove(GPTR(a[1]), GPTR(a[0]), 8);
        return 1;
    });
    add("GetFileTime", [this](uint32_t* a, int) -> uint32_t {
        struct stat st;
        if (fstat((int)(a[0] - 0x3000), &st) != 0) return 0;
        const uint64_t t = ((uint64_t)st.st_mtime + 11644473600ull) * 10000000;
        for (int i = 1; i < 4; i++) if (a[i]) memcpy(GPTR(a[i]), &t, 8);
        return 1;
    });
    add("fputs", [=](uint32_t* a, int) -> uint32_t { FILE* f = hostFile(a[1]); return f && a[0] ? fputs(str(a[0]), f) : -1; });
    add("fputc", [](uint32_t* a, int) -> uint32_t { FILE* f = hostFile(a[1]); return f ? fputc((int)a[0], f) : -1; });
    add("fgetc", [](uint32_t* a, int) -> uint32_t { FILE* f = hostFile(a[0]); return f ? fgetc(f) : -1; });
    add("ungetc", [](uint32_t* a, int) -> uint32_t { FILE* f = hostFile(a[1]); return f ? ungetc((int)a[0], f) : -1; });
    add("ferror", [](uint32_t* a, int) -> uint32_t { FILE* f = hostFile(a[0]); return f ? ferror(f) : 1; });
    add("clearerr", [](uint32_t* a, int) -> uint32_t { if (FILE* f = hostFile(a[0])) clearerr(f); return 0; });
    add("setvbuf", [](uint32_t*, int) -> uint32_t { return 0; });
}
