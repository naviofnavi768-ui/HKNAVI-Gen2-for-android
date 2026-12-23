// MNSearch_DLL.dll: destination search. The real DLL from the car is used when the data folder
// has it. The typed text is also composed here, so the keyboard works even without the DLL.
#include "wince_api.h"
#include "dynarmic_emu.h"
#include "keyword_input.h"
#include "pe_loader.h"
#include <android/log.h>
#include <algorithm>
#include <cstring>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "Search", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "Search", __VA_ARGS__)
#define GPTR(addr) (emu_.getMemPtr((uint32_t)(addr)))

static constexpr const char* kDll = "MNSearch_DLL.dll";

static std::string hex(const std::u16string& s) {
    std::string out;
    char b[8];
    for (char16_t c : s) { snprintf(b, sizeof b, " %04X", c); out += b; }
    return out;
}

// Start-up functions of DLLs loaded since the last call; they must run before anything else in them
void WinCEApi::callDllMains() {
    for (auto& [base, entry] : loader_.takeDllEntries()) {
        LOGI("DllMain %08X (base %08X)", entry, base);
        callGuest(entry, base, 1 /*DLL_PROCESS_ATTACH*/, 0, 0);
    }
}

void WinCEApi::registerSearch() {
    auto& L = loader_;
    L.useRealDll(kDll);

    registerCallOut("LoadLibraryW", [this](uint32_t* a) -> uint32_t {
        std::string name;
        if (a[0]) for (auto* w = (const char16_t*)GPTR(a[0]); *w && name.size() < 255; w++) name += (char)(*w < 0x80 ? *w : '?');
        const uint32_t base = loader_.loadDll(name);
        LOGI("LoadLibraryW: %s = %08X", name.c_str(), base);
        callDllMains();
        if (!out_calls_.empty()) out_then_ = [base](uint32_t) { return base; };
        return base;
    });
    for (const char* n : {"GetProcAddressW", "GetProcAddressA"}) {
        const bool wide = n[14] == 'W';
        L.registerApi("coredll.dll", n, [this, wide](uint32_t* a, int) -> uint32_t {
            std::string name;
            if (a[1] >> 16) {
                const uint8_t* p = GPTR(a[1]);
                for (; p && *p && name.size() < 255; p += wide ? 2 : 1) name += (char)*p;
            }
            const uint32_t addr = loader_.getExport(a[0], name, a[1]);
            LOGI("GetProcAddress(%08X, %s #%u) = %08X", a[0], name.c_str(), a[1] >> 16 ? 0 : a[1], addr);
            return addr;
        });
    }

    // A function of the real DLL, followed by `then`, which sees its result (0 without the DLL)
    // and returns the one for the program
    auto wrap = [this](const char* name, std::function<uint32_t(uint32_t*)> before,
                       std::function<uint32_t(const uint32_t*, uint32_t)> then) {
        registerCallOut(name, [=, this, logged = 0](uint32_t* a) mutable -> uint32_t {
            if (before) before(a);
            const std::array<uint32_t, 4> in{a[0], a[1], a[2], a[3]};
            const uint32_t real = loader_.getExport(loader_.getModuleBase(kDll), name, 0);
            const bool log = ++logged <= 30;
            if (!real) {
                const uint32_t r = then(in.data(), 0);
                if (log) LOGI("%s = %u (no DLL)", name, r);
                return r;
            }
            callDllMains();
            callGuest(real, a[0], a[1], a[2], a[3]);
            out_then_ = [=](uint32_t result) {
                const uint32_t r = then(in.data(), result);
                if (log) LOGI("%s(%X, %X, %X) = %X -> %X", name, in[0], in[1], in[2], result, r);
                return r;
            };
            return 0;
        }, kDll);
    };
    auto pass = [](const uint32_t*, uint32_t r) { return r; };
    auto done = [](const uint32_t*, uint32_t) { return 1u; };
    auto readText = [this](uint32_t addr) {
        std::u16string s;
        if (auto* w = addr ? (const char16_t*)GPTR(addr) : nullptr)
            while (*w && s.size() < 64) s += *w++;
        return s;
    };

    wrap("IS_Create", nullptr, pass);
    wrap("IS_InitEngine", [this](uint32_t* a) {
        LOGI("IS_InitEngine path %.200s", a[0] ? (const char*)GPTR(a[0]) : "");
        return 0;
    }, pass);
    wrap("IS_ExecuteQuery", nullptr, pass);
    wrap("IS_GetListInfo", nullptr, pass);

    // The program clears its own copy of the text whenever it changes the mode
    wrap("IS_SetMode", [this](uint32_t* a) {
        const uint32_t mode = a[0] ? emu_.read32(a[0]) : 0;
        if (mode != search_mode_) { LOGI("Search mode %X", mode); keyword_.set({}); }
        search_mode_ = mode;
        return 0;
    }, done);
    wrap("IS_SetOption", nullptr, done);

    // An empty text field after text was typed means that the program started over
    auto store = [this](uint32_t out, uint32_t result, size_t zero) -> uint32_t {
        auto* dst = out ? (char16_t*)GPTR(out) : nullptr;
        if (!dst) return result;
        if (keyword_key_ && keyword_was_empty_ && !keyword_.before().empty()) keyword_.keepLastKey();
        keyword_key_ = false;
        const std::u16string text = keyword_.text();
        if (result == 1 && (*dst || text.empty())) return result; // the DLL did it
        if (zero) memset(dst, 0, zero);
        memcpy(dst, text.c_str(), (text.size() + 1) * 2);
        LOGI("Keyword:%s", hex(text).c_str());
        return 1;
    };
    auto key = [this](uint32_t* a) {
        const char16_t c = a[0] ? emu_.read16(a[0]) : 0;
        LOGI("Key %04X", c);
        if (c >= 0x20) keyword_.key(c);
        keyword_key_ = true;
        return 0;
    };
    auto fieldState = [this](uint32_t* a) {
        keyword_was_empty_ = a[0] && emu_.read16(a[0]) == 0;
        if (keyword_was_empty_ || !a[0]) return 0;
        emu_.write16(a[0], 0); // so that `store` can tell whether the DLL wrote something
        return 0;
    };
    auto setText = [=, this](uint32_t* a) {
        keyword_.set(readText(a[0]));
        keyword_key_ = false;
        return 0;
    };
    auto erase = [this](uint32_t*) { keyword_.erase(); keyword_key_ = false; return 0; };
    wrap("IS_SetKey", key, done);
    wrap("IS_DeleteKey", erase, done);
    wrap("IS_SetKeyword", setText, done);
    wrap("IS_GetKeyword", fieldState, [=](const uint32_t* a, uint32_t r) { return store(a[0], r, 0); });
    // House numbers: the text is the start of a 0x8C byte record. The program clears the record
    // before each call, so an empty field says nothing here.
    wrap("IS_SetJibunKey", key, done);
    wrap("IS_SetJibunKeyword", setText, done);
    wrap("IS_GetJibunKeyword", [this](uint32_t*) { keyword_key_ = false; return 0; },
         [=](const uint32_t* a, uint32_t r) { return store(a[0], r, 0x8C); });

    // The rest goes straight to the DLL. Without it there is nothing to find.
    for (const char* n : {"IS_GetList", "IS_GetDetail", "IS_SetFilter", "IS_SetFilterList", "IS_GetFilter",
             "IS_SelectionCriteria", "IS_GetFacilityList", "IS_GetFacilityListScroll", "IS_GetFacilityGasList",
             "IS_SetFacilityGasList", "IS_GetSubList", "IS_GetJmp", "IS_SetAdminCode", "IS_SetRouteLink",
             "IS_SetUserPoiList", "IS_Voice_Name_ExecuteQuery", "IS_Voice_Jibun_ExecuteQuery", "IS_Voice_GetList",
             "IS_Voice_GetListInfo", "IS_Voice_Name_GetDetail", "IS_Voice_Jibun_GetDetail"})
        L.registerApi(kDll, n, [](uint32_t*, int) -> uint32_t { return 0; });
}
