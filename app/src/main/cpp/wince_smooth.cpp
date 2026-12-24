// Smooth map. HGdNavi.exe was made for a slow head unit: it draws the map at most ten times a second
// and moves it a fixed distance per picture. The instructions replaced here let it draw as often as
// the display can show, while everything still moves at the original speed.
#include "wince_api.h"
#include "dynarmic_emu.h"
#include "pe_loader.h"
#include <android/log.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#define TAG "Smooth"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

using Clock = std::chrono::steady_clock;

static double msSince(Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}
static float asFloat(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
static uint32_t asBits(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }

namespace {

// The map follows the car's position, which arrives about five times a second. Between two positions
// it is shown on the way from the one to the other, so the picture is that much behind.
struct CarMotion {
    int32_t from_x = 0, from_y = 0, to_x = 0, to_y = 0, x = 0, y = 0;
    float from_a = 0, turn = 0, a = 0;
    double duration = 200;
    Clock::time_point start{}, shown{};
    bool known = false, moving = false, arrived = false;

    void target(int32_t nx, int32_t ny, float na) {
        const double interval = msSince(start);
        start = Clock::now();
        // Farther than a car gets in that time (1/1000 arc second is 3 cm): a new place, not a movement
        const bool jump = !known || interval > 1500 || !std::isfinite(na) ||
                          std::abs((double)nx - x) > 3000 || std::abs((double)ny - y) > 3000;
        if (jump) { x = nx; y = ny; a = na; }
        from_x = x; from_y = y; from_a = a;
        to_x = nx; to_y = ny;
        turn = jump ? 0 : std::remainder(na - a, 360.0f);
        duration = std::clamp(interval, 100.0, 400.0);
        known = true;
        moving = from_x != to_x || from_y != to_y || turn != 0;
    }
    void step() {
        const double t = moving ? std::min(1.0, msSince(start) / duration) : 1.0;
        x = from_x + (int32_t)std::lround(((double)to_x - from_x) * t);
        y = from_y + (int32_t)std::lround(((double)to_y - from_y) * t);
        a = from_a + turn * (float)t;
        if (a < 0) a += 360;
        if (a >= 360) a -= 360;
        if (t >= 1) moving = false;
        shown = Clock::now();
    }
};

// Scrolling while a finger is held on the map
struct Scroll {
    Clock::time_point last{}, counted{};
    float rest_x = 0, rest_y = 0;

    // Part of the original 100 ms that this picture stands for
    float share() {
        const double ms = msSince(last);
        last = Clock::now();
        if (ms > 250) { rest_x = rest_y = 0; return 0.16f; } // the first one
        return (float)std::clamp(ms / 100, 0.02, 1.0);
    }
    // The program drops fractions of a pixel, which would bend slow movements
    static float whole(float v, float& rest) {
        v += rest;
        const float w = std::floor(v);
        rest = v - w;
        return w;
    }
};

} // namespace

void WinCEApi::smoothMap() {
    struct Patch { uint32_t addr, expected, replacement; ApiFunction run; };
    auto car = std::make_shared<CarMotion>();
    auto scroll = std::make_shared<Scroll>();
    auto reg = [this](int i) -> uint32_t& { return emu_.guestReg(i); };
    auto literal = [this](uint32_t pc, uint32_t insn) { return emu_.read32(pc + 8 + (insn & 0xFFF)); };

    std::vector<Patch> patches = {
        // Drawing the map ends with a pause until 100 ms have passed. r3: ms used so far.
        // Kept while a zoom button is held, where each picture is one of 45 zoom levels.
        {0x145284, 0xD2630064, 0, [=, this](uint32_t* a, int) -> uint32_t {
            const bool zooming = emu_.read32(reg(13) + 0x38) == 0x143944; // return address
            return zooming && a[3] < 100 ? 100 - a[3] : 0;
        }},

        // Thread that moves the map with the car. It waited for the next position here ...
        {0x1219F0, 0xEB058C02, 0, [=, this](uint32_t* a, int) -> uint32_t {
            const uint32_t event = emu_.read32(a[0]);
            // Leave half of the time to the rest of the program if drawing is slow
            const uint32_t pause = car->moving ? (uint32_t)std::clamp(msSince(car->shown) / 2, 4.0, 60.0)
                                               : DynarmicEmu::kInfinite;
            if (isSignaled(event)) car->arrived = true;
            return waitObjects(&event, 1, false, pause);
        }},
        // ... and passes it to the map here: r1 = x, r2 = y, r6 = angle
        {0x121A38, 0xE1A03006, 0, [=](uint32_t* a, int) -> uint32_t {
            if (car->arrived) car->target((int32_t)a[1], (int32_t)a[2], asFloat(reg(6)));
            car->arrived = false;
            car->step();
            a[1] = (uint32_t)car->x;
            reg(2) = (uint32_t)car->y;
            reg(3) = asBits(car->a);
            return a[0];
        }},

        // Held finger: r0 = pixels per picture
        {0x142BB4, 0xE1A05000, 0, [=](uint32_t* a, int) -> uint32_t {
            return reg(5) = asBits(asFloat(a[0]) * scroll->share());
        }},
        // ... the new middle of the map, before it is cut to whole pixels
        {0x142BF0, 0xE59F3520, 0, [=](uint32_t* a, int) -> uint32_t {
            reg(3) = literal(0x142BF0, 0xE59F3520);
            return asBits(Scroll::whole(asFloat(a[0]), scroll->rest_x));
        }},
        {0x142C44, 0xE59F34CC, 0, [=](uint32_t* a, int) -> uint32_t {
            reg(3) = literal(0x142C44, 0xE59F34CC);
            return asBits(Scroll::whole(asFloat(a[0]), scroll->rest_y));
        }},
        // ... counting pictures to tell how long it is held
        {0x143AB4, 0xE2833001, 0, [=](uint32_t* a, int) -> uint32_t {
            if (msSince(scroll->counted) >= 100) { scroll->counted = Clock::now(); reg(3)++; }
            return a[0];
        }},

        // Tap: the map glides to that place in 10 pictures instead of 3
        {0x142E38, 0xE3A01003, 0xE3A0100A, nullptr},
        {0x142E40, 0xE3A00003, 0xE3A0000A, nullptr},
        {0x143114, 0x55555556, 0x1999999A, nullptr}, // 2^32 / pictures
    };

    for (auto& p : patches) {
        if (emu_.read32(p.addr) == p.expected) continue;
        LOGW("Not the known HGdNavi.exe (at %08X): map speed left as it is", p.addr);
        return;
    }
    uint32_t svc = 0xE00000; // 0xF00000 and up belong to wince_window.cpp
    for (auto& p : patches) {
        if (p.run) {
            emu_.registerSvc(svc, std::move(p.run), "smooth map");
            p.replacement = 0xEF000000 | svc++;
        }
        emu_.write32(p.addr, p.replacement);
    }
    LOGI("Map drawing is no longer limited to 10 pictures a second");
}
