// Formatted text, code page conversion, zlib and critical sections
#include "wince_api.h"
#include "dynarmic_emu.h"
#include "guest_format.h"
#include "pe_loader.h"
#include <android/log.h>
#include <algorithm>
#include <memory>
#include <zlib.h>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "WinCEApi", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "WinCEApi", __VA_ARGS__)
#define GPTR(addr) (emu_.getMemPtr((uint32_t)(addr)))

void WinCEApi::registerText() {
    auto& L = loader_;
    const guestfmt::Mem mem = [this](uint32_t p) { return p ? emu_.getMemPtr(p) : nullptr; };
    // Arguments of a variadic call, starting with parameter number `first`
    auto variadic = [this](int first) -> guestfmt::NextArg {
        return [this, i = first]() mutable { return emu_.svcArg(i++); };
    };
    // Arguments behind a va_list, which is a plain pointer on Windows CE
    auto list = [this](uint32_t p) -> guestfmt::NextArg {
        return [this, p]() mutable { p += 4; return emu_.read32(p - 4); };
    };

    // Copies to a buffer of `cap` characters. The _sn functions return -1 when text is cut off.
    auto put = [](auto* dst, const auto& s, size_t cap) -> uint32_t {
        const size_t n = std::min(s.size(), cap);
        std::copy_n(s.data(), n, dst);
        if (n < cap) dst[n] = 0;
        return s.size() > cap ? (uint32_t)-1 : (uint32_t)s.size();
    };
    constexpr size_t kNoLimit = 1 << 20;

    auto wide = [=, this, &L](const char* name, int fmt, bool va, int size, bool safe = false) {
        L.registerApi("coredll.dll", name, [=, this](uint32_t* a, int) -> uint32_t {
            auto* dst = (char16_t*)GPTR(a[0]);
            auto* f = (const char16_t*)GPTR(a[fmt]);
            if (!a[0] || !a[fmt] || !dst || !f) return 0;
            size_t cap = size ? a[size] : kNoLimit;
            auto s = guestfmt::format<char16_t>(f, va ? list(a[fmt + 1]) : variadic(fmt + 1), mem);
            if (safe && s.size() >= cap) s.resize(cap ? cap - 1 : 0);
            return put(dst, s, cap);
        });
    };
    auto narrow = [=, this, &L](const char* name, int fmt, bool va, int size) {
        L.registerApi("coredll.dll", name, [=, this](uint32_t* a, int) -> uint32_t {
            auto* dst = (char*)GPTR(a[0]);
            auto* f = (const char*)GPTR(a[fmt]);
            if (!a[0] || !a[fmt] || !dst || !f) return 0;
            return put(dst, guestfmt::format<char>(f, va ? list(a[fmt + 1]) : variadic(fmt + 1), mem),
                       size ? a[size] : kNoLimit);
        });
    };
    wide("wsprintfW", 1, false, 0);
    wide("wvsprintfW", 1, true, 0);
    wide("swprintf", 1, false, 0);
    wide("vswprintf", 1, true, 0);
    wide("swprintf_s", 2, false, 1, true);
    wide("_vsnwprintf", 2, true, 1);
    narrow("sprintf", 1, false, 0);
    narrow("vsprintf", 1, true, 0);
    wide("_snwprintf", 2, false, 1);
    narrow("_snprintf", 2, false, 1);
    narrow("_vsnprintf", 2, true, 1);
    narrow("sprintf_s", 2, false, 1);
    L.registerApi("coredll.dll", "fprintf", [=, this](uint32_t* a, int) -> uint32_t {
        FILE* f = hostFile(a[0]);
        if (!f || !a[1]) return (uint32_t)-1;
        const std::string s = guestfmt::format<char>((const char*)GPTR(a[1]), variadic(2), mem);
        return (uint32_t)fwrite(s.data(), 1, s.size(), f);
    });

    L.registerApi("coredll.dll", "NKDbgPrintfW", [=, this](uint32_t* a, int) -> uint32_t {
        static int logged = 0;
        if (!a[0] || !GPTR(a[0]) || logged >= 1000) return 0;
        auto s = guestfmt::format<char16_t>((const char16_t*)GPTR(a[0]), variadic(1), mem);
        std::string text;
        for (char16_t c : s) text += c >= 0x20 && c < 0x7F ? (char)c : ' ';
        if (text.find_first_not_of(' ') != std::string::npos && ++logged)
            LOGI("NKDbg: %.300s", text.c_str());
        return 0;
    });

    L.registerApi("coredll.dll", "sscanf", [=, this](uint32_t* a, int) -> uint32_t {
        auto* s = (const char*)GPTR(a[0]);
        auto* f = (const char*)GPTR(a[1]);
        if (!a[0] || !a[1] || !s || !f) return (uint32_t)-1;
        guestfmt::Source src{[&s] { return *s ? (int)(uint8_t)*s++ : -1; }, [&s](int) { s--; }};
        return (uint32_t)guestfmt::scan(src, f, variadic(2), mem);
    });
    L.registerApi("coredll.dll", "fscanf", [=, this](uint32_t* a, int) -> uint32_t {
        FILE* fp = hostFile(a[0]);
        auto* f = (const char*)GPTR(a[1]);
        if (!fp || !a[1] || !f) return (uint32_t)-1;
        guestfmt::Source src{[fp] { return getc(fp); }, [fp](int c) { ungetc(c, fp); }};
        return (uint32_t)guestfmt::scan(src, f, variadic(2), mem);
    });

    // --- Code page 949 (Korean) ---
    L.registerApi("coredll.dll", "MultiByteToWideChar", [this](uint32_t* a, int) -> uint32_t {
        auto* src = (const char*)GPTR(a[2]);
        auto* dst = (char16_t*)GPTR(a[4]);
        if (!a[2] || !src) return 0;
        const size_t len = (int32_t)a[3] < 0 ? strlen(src) + 1 : a[3];
        auto w = cp949::toWide(src, len);
        if (!a[4] || !dst || !a[5]) return (uint32_t)w.size();
        std::copy_n(w.data(), std::min<size_t>(w.size(), a[5]), dst);
        return w.size() > a[5] ? 0 : (uint32_t)w.size(); // 0: ERROR_INSUFFICIENT_BUFFER
    });
    L.registerApi("coredll.dll", "WideCharToMultiByte", [this](uint32_t* a, int) -> uint32_t {
        auto* src = (const char16_t*)GPTR(a[2]);
        auto* dst = (char*)GPTR(a[4]);
        if (!a[2] || !src) return 0;
        const size_t len = (int32_t)a[3] < 0 ? guestfmt::wlen(src) + 1 : a[3];
        auto s = cp949::fromWide(src, len);
        if (!a[4] || !dst || !a[5]) return (uint32_t)s.size();
        std::copy_n(s.data(), std::min<size_t>(s.size(), a[5]), dst);
        return s.size() > a[5] ? 0 : (uint32_t)s.size();
    });
    L.registerApi("coredll.dll", "mbstowcs", [this, put](uint32_t* a, int) -> uint32_t {
        auto* src = (const char*)GPTR(a[1]);
        if (!a[1] || !src) return 0;
        auto w = cp949::toWide(src, strlen(src));
        if (!a[0]) return (uint32_t)w.size();
        put((char16_t*)GPTR(a[0]), w, a[2]);
        return std::min<uint32_t>((uint32_t)w.size(), a[2]);
    });
    L.registerApi("coredll.dll", "wcstombs", [this, put](uint32_t* a, int) -> uint32_t {
        auto* src = (const char16_t*)GPTR(a[1]);
        if (!a[1] || !src) return 0;
        auto s = cp949::fromWide(src, guestfmt::wlen(src));
        if (!a[0]) return (uint32_t)s.size();
        put((char*)GPTR(a[0]), s, a[2]);
        return std::min<uint32_t>((uint32_t)s.size(), a[2]);
    });

    // --- zlib ---
    L.registerApi("zlibce600.dll", "crc32", [this](uint32_t* a, int) -> uint32_t {
        return a[1] ? (uint32_t)::crc32(a[0], GPTR(a[1]), a[2]) : 0;
    });
    L.registerApi("zlibce600.dll", "uncompress", [this](uint32_t* a, int) -> uint32_t {
        if (!a[0] || !a[1] || !a[2]) return (uint32_t)Z_BUF_ERROR;
        uLongf len = emu_.read32(a[1]);
        const int r = ::uncompress(GPTR(a[0]), &len, GPTR(a[2]), a[3]);
        emu_.write32(a[1], (uint32_t)len);
        return (uint32_t)r;
    });
    // Guest z_stream words: next_in, avail_in, total_in, next_out, avail_out, total_out, msg, ...
    using Stream = std::shared_ptr<z_stream>;
    auto streams = std::make_shared<std::unordered_map<uint32_t, Stream>>();
    L.registerApi("zlibce600.dll", "inflateInit_", [this, streams](uint32_t* a, int) -> uint32_t {
        if (!a[0]) return (uint32_t)Z_STREAM_ERROR;
        Stream z(new z_stream{}, [](z_stream* s) { ::inflateEnd(s); delete s; });
        const int r = ::inflateInit(z.get());
        if (r == Z_OK) {
            (*streams)[a[0]] = z;
            emu_.write32(a[0] + 8, 0);
            emu_.write32(a[0] + 20, 0);
            emu_.write32(a[0] + 24, 0);
        }
        return (uint32_t)r;
    });
    L.registerApi("zlibce600.dll", "inflate", [this, streams](uint32_t* a, int) -> uint32_t {
        auto it = streams->find(a[0]);
        if (it == streams->end()) return (uint32_t)Z_STREAM_ERROR;
        z_stream& z = *it->second;
        auto* g = (uint32_t*)GPTR(a[0]);
        z.next_in = GPTR(g[0]);
        z.avail_in = g[1];
        z.next_out = GPTR(g[3]);
        z.avail_out = g[4];
        const int r = ::inflate(&z, (int)a[1]);
        g[0] += g[1] - z.avail_in;
        g[1] = z.avail_in;
        g[2] = (uint32_t)z.total_in;
        g[3] += g[4] - z.avail_out;
        g[4] = z.avail_out;
        g[5] = (uint32_t)z.total_out;
        return (uint32_t)r;
    });
    L.registerApi("zlibce600.dll", "inflateEnd", [streams](uint32_t* a, int) -> uint32_t {
        return streams->erase(a[0]) ? Z_OK : (uint32_t)Z_STREAM_ERROR;
    });

    // --- Critical sections ---
    struct Section { uint32_t owner = 0, depth = 0; };
    auto sections = std::make_shared<std::unordered_map<uint32_t, Section>>();
    auto reset = [sections](uint32_t* a, int) -> uint32_t { sections->erase(a[0]); return 0; };
    L.registerApi("coredll.dll", "InitializeCriticalSection", reset);
    L.registerApi("coredll.dll", "DeleteCriticalSection", reset);
    L.registerApi("coredll.dll", "EnterCriticalSection", [this, sections](uint32_t* a, int) -> uint32_t {
        Section& s = (*sections)[a[0]];
        const uint32_t tid = emu_.currentThread();
        if (s.depth && s.owner != tid) {
            if (emu_.waitBlock(DynarmicEmu::kInfinite)) return 0;
            LOGW("Critical section 0x%X taken over from tid=0x%X", a[0], s.owner);
            s.depth = 0;
        }
        emu_.waitDone();
        s.owner = tid;
        s.depth++;
        return 0;
    });
    L.registerApi("coredll.dll", "LeaveCriticalSection", [this, sections](uint32_t* a, int) -> uint32_t {
        auto it = sections->find(a[0]);
        if (it != sections->end() && it->second.owner == emu_.currentThread() && it->second.depth) it->second.depth--;
        return 0;
    });
}
