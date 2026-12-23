// Windows, messages and timers
#include "wince_api.h"
#include "dynarmic_emu.h"
#include "guest_native.h"
#include "pe_loader.h"
#include <android/log.h>
#include <algorithm>
#include <cstring>
#include <utility>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "WinCEApi", __VA_ARGS__)
#define GPTR(addr) (emu_.getMemPtr((uint32_t)(addr)))

static constexpr uint32_t kScreenW = 800, kScreenH = 480;
static constexpr uint32_t WS_CHILD_ = 0x40000000, WS_VISIBLE_ = 0x10000000, WS_DISABLED_ = 0x08000000;
static constexpr uint32_t kHeadUnit = 0xF0C0; // window of the car's main program, see headUnitReceive
static constexpr uint32_t kVoicePlayer = 0xF0C8; // window of SAFPlayer.exe, see voiceReceive
static constexpr uint32_t kCallOutSvc = 0xF00000, kCallOutDone = 0xF00001; // see guest_native.c

using Clock = std::chrono::steady_clock;

static uint32_t tickMs() {
    return (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

static std::string readName(const uint8_t* p) {
    std::string s;
    if (p) for (auto* w = (const char16_t*)p; *w && s.size() < 255; w++) s += (char)(*w & 0x7F);
    return s;
}

static uint32_t packPoint(int32_t x, int32_t y) { return ((uint32_t)y << 16) | (x & 0xFFFF); }

WinCEApi::Window* WinCEApi::window(uint32_t hwnd) {
    auto it = windows_.find(hwnd);
    return it != windows_.end() ? &it->second : nullptr;
}

void WinCEApi::windowOrigin(uint32_t hwnd, int32_t& x, int32_t& y) {
    x = y = 0;
    for (Window* w = window(hwnd); w; w = window(w->parent)) { x += w->x; y += w->y; }
}

bool WinCEApi::windowShown(uint32_t hwnd) {
    Window* w = window(hwnd);
    if (!w) return false;
    for (; w; w = window(w->parent))
        if (!(w->style & WS_VISIBLE_)) return false;
    return true;
}

void WinCEApi::invalidate(uint32_t hwnd) {
    for (auto& [h, w] : windows_)
        if (!hwnd || h == hwnd) w.dirty = true;
}

// Queue a guest call to be made before the current API returns
void WinCEApi::callGuest(uint32_t func, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    out_calls_.push_back({func, a0, a1, a2, a3});
}

void WinCEApi::callWindow(uint32_t hwnd, uint32_t msg, uint32_t wparam, uint32_t lparam) {
    Window* w = window(hwnd);
    if (!w || !w->proc) return;
    static std::unordered_map<uint64_t, int> seen;
    if (++seen[((uint64_t)hwnd << 32) | msg] <= 2)
        LOGI("WndProc: hwnd=0x%X msg=0x%X w=0x%X l=0x%X proc=0x%08X", hwnd, msg, wparam, lparam, w->proc);
    // Record how the first few paints are carried out. 0xA003 is the program's own redraw message.
    if (msg == 0xA003 || (msg == WM_PAINT && hwnd == main_hwnd_)) {
        static std::unordered_map<uint32_t, int> traced;
        if (++traced[hwnd] <= 3) loader_.traceCalls(250);
    }
    callGuest(w->proc, hwnd, msg, wparam, lparam);
}

// Sets r1 to the list of queued guest calls, or 0
void WinCEApi::flushGuestCalls(uint32_t* a) {
    a[1] = 0;
    auto calls = std::move(out_calls_);
    auto then = std::move(out_then_);
    out_calls_.clear();
    out_then_ = nullptr;
    if (calls.empty()) return;
    const uint32_t list = emu_.guestAlloc((uint32_t)calls.size() * 20 + 4);
    if (!list) return;
    memcpy(GPTR(list), calls.data(), calls.size() * 20);
    out_lists_[list] = std::move(then);
    a[1] = list;
}

// Register an API whose handler may use callGuest. out_then_ receives the last call's result
// and returns the API's result; without it the handler's own return value is used.
void WinCEApi::registerCallOut(const char* name, std::function<uint32_t(uint32_t*)> handler, const char* dll) {
    static uint32_t next_svc = kCallOutDone + 1;
    const uint32_t svc = next_svc++;
    emu_.registerSvc(svc, [this, handler](uint32_t* a, int) -> uint32_t {
        const uint32_t ret = handler(a);
        flushGuestCalls(a);
        return ret;
    }, name);
    auto code = k_call_out;
    code[0] = 0xEF000000 | svc;
    loader_.registerNative(dll, name, code);
}

void WinCEApi::setWindowPos(uint32_t hwnd, int32_t x, int32_t y, int32_t w, int32_t h) {
    Window* win = window(hwnd);
    if (!win) return;
    const bool moved = x != win->x || y != win->y, sized = w != win->w || h != win->h;
    win->x = x; win->y = y; win->w = w; win->h = h;
    if (moved) callWindow(hwnd, 0x0003 /*WM_MOVE*/, 0, packPoint(x, y));
    if (sized) { win->dirty = true; callWindow(hwnd, WM_SIZE, 0, packPoint(w, h)); }
}

// Take a window that is about to disappear off the screen
void WinCEApi::eraseWindow(uint32_t hwnd) {
    int32_t x, y;
    for (const GdiRect& r : windowRegion(hwnd, x, y)) gdi_->clearScreen(r);
}

void WinCEApi::showWindow(uint32_t hwnd, bool show) {
    Window* w = window(hwnd);
    if (!w || !!(w->style & WS_VISIBLE_) == show) return;
    if (!show) eraseWindow(hwnd);
    w->style ^= WS_VISIBLE_;
    callWindow(hwnd, 0x0018 /*WM_SHOWWINDOW*/, show, 0);
    invalidate(0);
    if (!show) return;
    if (!w->parent && !active_hwnd_) {
        active_hwnd_ = hwnd;
        callWindow(hwnd, 0x0006 /*WM_ACTIVATE*/, 1, 0);
        if (!focus_hwnd_) { focus_hwnd_ = hwnd; callWindow(hwnd, 0x0007 /*WM_SETFOCUS*/, 0, 0); }
    }
}

uint32_t WinCEApi::hitTest(int32_t x, int32_t y) {
    uint32_t found = 0;
    for (;;) {
        uint32_t best = 0, best_z = 0;
        for (auto& [h, w] : windows_) {
            if (w.parent != found || !(w.style & WS_VISIBLE_) || (w.style & WS_DISABLED_) || w.z < best_z) continue;
            int32_t ox, oy;
            windowOrigin(h, ox, oy);
            if (x >= ox && y >= oy && x < ox + w.w && y < oy + w.h) { best = h; best_z = w.z; }
        }
        if (!best) return found ? found : main_hwnd_;
        found = best;
    }
}

// --- Head unit ---
// The program runs behind the car's main program and stays hidden until that tells it to come up.
// They exchange WM_COPYDATA messages: device, number of bytes after this one, function, data...

void WinCEApi::headUnitSend(std::vector<uint8_t> bytes) {
    std::lock_guard<std::mutex> lock(msg_mutex_);
    head_unit_out_.push_back(std::move(bytes));
}

// A message from the program. Its reply is sent later, as the car does.
uint32_t WinCEApi::headUnitReceive(uint32_t msg, uint32_t copydata) {
    if (msg != 0x004A /*WM_COPYDATA*/ || !copydata) return 0;
    const auto* cds = (const uint32_t*)GPTR(copydata); // dwData, cbData, lpData
    if (!cds[2] || cds[1] < 3) return TRUE_VAL;
    const uint8_t* p = GPTR(cds[2]);
    const uint32_t n = std::min(cds[1], 16u);
    std::string hex;
    char b[4];
    for (uint32_t i = 0; i < n; i++) { snprintf(b, sizeof b, "%02X ", p[i]); hex += b; }
    static std::unordered_map<std::string, int> seen;
    if (++seen[hex] <= 3) LOGI("Head unit <- %s(%u bytes)", hex.c_str(), cds[1]);
    if (p[0] == 0xD0 && p[2] == 0xC2) headUnitSend({0xD0, 2, 0xD2, volume_}); // get volume
    if (p[0] == 0xD0 && p[2] == 0xC1 && n > 3) { // set volume
        volume_ = p[3];
        headUnitSend({0xD0, 2, 0xD1, volume_});
    }
    return TRUE_VAL;
}

// --- Voice ---
// The program has no sound output of its own. It sends the ids of recorded phrases to SAFPlayer.exe:
// D1, number of bytes after this one, command, data. Command 2 plays a list: a 16-bit header
// with the priority in bits 0-2, the number of phrases in bits 3-7 and bit 8 set for a repeating
// speeding alert, then a 16-bit archive number and a 32-bit id for each. See VoicePlayer.java.

uint32_t WinCEApi::voiceReceive(uint32_t msg, uint32_t copydata) {
    if (msg != 0x004A /*WM_COPYDATA*/ || !copydata) return 0;
    const auto* cds = (const uint32_t*)GPTR(copydata); // dwData, cbData, lpData
    const uint8_t* p = cds[2] ? GPTR(cds[2]) : nullptr;
    if (!p || cds[1] < 3 || p[0] != 0xD1) return 0;
    std::lock_guard<std::mutex> lock(msg_mutex_);
    if (p[2] == 2 && cds[1] >= 5) {
        const uint32_t header = p[3] | p[4] << 8, count = std::min((header >> 3) & 0x1F, (cds[1] - 5) / 6);
        std::string ids;
        if (voice_.size() > 512) voice_.clear(); // nobody listens
        voice_.insert(voice_.end(), {1, (int32_t)header, (int32_t)count});
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t* phrase = p + 5 + i * 6;
            int32_t id;
            memcpy(&id, phrase + 2, 4);
            voice_.push_back(phrase[0] | phrase[1] << 8);
            voice_.push_back(id);
            char b[16];
            snprintf(b, sizeof b, " %s%08X", phrase[0] & 1 ? "u:" : "", id);
            ids += b;
        }
        LOGI("Voice: play %04X%s", header, ids.c_str());
    } else {
        LOGI("Voice: command %d", p[2]); // 3: stop, 4: mute
        voice_.assign(1, 0);
    }
    return TRUE_VAL;
}

std::vector<int32_t> WinCEApi::takeVoice() {
    std::lock_guard<std::mutex> lock(msg_mutex_);
    return std::exchange(voice_, {});
}

// Turn pending head unit messages into window messages
void WinCEApi::headUnitDeliver() {
    uint32_t target = 0;
    for (auto& [h, w] : windows_) if (w.title == "IDC_SHOT_MAP") target = h;
    if (!target) return;
    if (!head_unit_started_) {
        head_unit_started_ = true;
        headUnitSend({0xE0, 2, 0x1B, 2}); // show the navigation screen
    }
    std::lock_guard<std::mutex> lock(msg_mutex_);
    for (auto& m : head_unit_out_) {
        // The receiver copies the data while handling the message, so old blocks can be reused
        static constexpr uint32_t kSlots = 32, kSlotSize = 32;
        if (!head_unit_mem_) head_unit_mem_ = emu_.guestAlloc(kSlots * kSlotSize);
        const uint32_t at = head_unit_mem_ + head_unit_slot_++ % kSlots * kSlotSize;
        auto* cds = (uint32_t*)GPTR(at);
        cds[0] = 0; cds[1] = (uint32_t)m.size(); cds[2] = at + 12;
        memcpy(cds + 3, m.data(), std::min<size_t>(m.size(), kSlotSize - 12));
        LOGI("Head unit -> %02X %02X %02X %02X", m[0], m[1], m[2], m[3]);
        msg_queue_.push_back({target, 0x004A, 0, at});
    }
    head_unit_out_.clear();
}

void WinCEApi::postTouch(int action, float x, float y) {
    std::lock_guard<std::mutex> lock(msg_mutex_);
    // A drag only needs its latest position
    if (action == 2 && !touches_.empty() && touches_.back().action == 2) touches_.pop_back();
    touches_.push_back({action, (int32_t)x, (int32_t)y, tickMs()});
}

void WinCEApi::translateTouches() {
    std::vector<Touch> touches;
    {
        std::lock_guard<std::mutex> lock(msg_mutex_);
        touches.swap(touches_);
    }
    for (auto& t : touches) {
        if (t.action < 0 || t.action > 3) continue;
        // Ignore taps made while the program was busy loading, but never lose the end of a touch
        if (tickMs() - t.time > 1500 && (t.action == 0 || !touch_down_)) { touch_down_ = false; continue; }
        if (t.action != 0 && !touch_down_) continue;
        touch_down_ = t.action == 0 || t.action == 2;
        if (t.action == 0) touch_hwnd_ = hitTest(t.x, t.y);
        const uint32_t target = capture_hwnd_ ? capture_hwnd_ : touch_hwnd_;
        int32_t ox, oy;
        windowOrigin(target, ox, oy);
        const uint32_t msg = t.action == 0 ? 0x0201 : t.action == 2 ? 0x0200 : 0x0202; // down, move, up
        std::lock_guard<std::mutex> lock(msg_mutex_);
        msg_queue_.push_back({target, msg, msg == 0x0202 ? 0u : 1u, packPoint(t.x - ox, t.y - oy)});
    }
}

bool WinCEApi::nextMessage(uint32_t* msg, uint32_t hwnd, uint32_t min, uint32_t max, bool remove) {
    const uint32_t tid = emu_.currentThread();
    const bool any = !min && !max;
    auto wanted = [&](uint32_t h, uint32_t m) {
        if (hwnd && h != hwnd) return false;
        if (!any && (m < min || m > max)) return false;
        Window* w = window(h);
        return (w ? w->tid : DynarmicEmu::kMainThread) == tid;
    };
    auto fill = [&](uint32_t h, uint32_t m, uint32_t wp, uint32_t lp) {
        msg[0] = h; msg[1] = m; msg[2] = wp; msg[3] = lp;
        msg[4] = tickMs(); msg[5] = 0; msg[6] = 0;
        return true;
    };
    if (tid == DynarmicEmu::kMainThread) { headUnitDeliver(); translateTouches(); }
    {
        std::lock_guard<std::mutex> lock(msg_mutex_);
        for (auto it = msg_queue_.begin(); it != msg_queue_.end(); ++it) {
            if (!wanted(it->hwnd, it->message)) continue;
            fill(it->hwnd, it->message, it->wParam, it->lParam);
            if (remove) msg_queue_.erase(it);
            return true;
        }
    }
    {
        std::lock_guard<std::mutex> lock(timer_mutex_);
        const auto now = Clock::now();
        for (auto& t : timers_) {
            if (now < t.next_fire || !wanted(t.hwnd, WM_TIMER)) continue;
            if (remove) t.next_fire = now + std::chrono::milliseconds(t.interval_ms);
            return fill(t.hwnd, WM_TIMER, t.id, t.proc);
        }
    }
    for (auto& [h, w] : windows_) {
        if (!w.dirty || !w.proc || !wanted(h, WM_PAINT) || !windowShown(h)) continue;
        // Cleared here because not every procedure validates its window
        if (remove) w.dirty = false;
        return fill(h, WM_PAINT, 0, 0);
    }
    return false;
}

void WinCEApi::registerWindow() {
    auto& L = loader_;

    emu_.registerSvc(kCallOutDone, [this](uint32_t* a, int) -> uint32_t {
        const uint32_t last = a[0], list = a[1];
        uint32_t ret = a[2];
        auto it = out_lists_.find(list);
        if (it != out_lists_.end()) {
            auto then = std::move(it->second);
            out_lists_.erase(it);
            if (then) ret = then(last);
        }
        emu_.guestFree(list);
        flushGuestCalls(a);
        return ret;
    }, "call_out_done");

    auto lastResult = [](uint32_t r) { return r; };

    // --- Classes and lifetime ---

    L.registerApi("coredll.dll", "RegisterClassW", [this](uint32_t* a, int) -> uint32_t {
        if (!a[0]) return 0;
        auto* wc = (uint32_t*)GPTR(a[0]);
        const std::string name = wc[9] ? readName(GPTR(wc[9])) : "";
        wndclass_procs_[name] = wc[1];
        const uint32_t atom = 0xC000 + (uint32_t)wndclass_procs_.size();
        class_atoms_[atom] = name;
        LOGI("RegisterClassW: class='%s' wndproc=0x%08X", name.c_str(), wc[1]);
        return atom;
    });

    // dwExStyle, lpClassName, lpWindowName, dwStyle, x, y, w, h, hParent, hMenu, hInst, lpParam
    registerCallOut("CreateWindowExW", [this](uint32_t* a) -> uint32_t {
        const std::string cls = a[1] < 0x10000 ? class_atoms_[a[1]] : readName(GPTR(a[1]));
        const uint32_t hwnd = allocHandle();
        Window w;
        auto it = wndclass_procs_.find(cls);
        w.proc = it != wndclass_procs_.end() ? it->second : loader_.getApiAddress("coredll.dll", "DefWindowProcW");
        w.cls = cls;
        w.title = a[2] ? readName(GPTR(a[2])) : "";
        w.style = a[3];
        w.ex_style = a[0];
        w.tid = emu_.currentThread();
        constexpr uint32_t kUseDefault = 0x80000000;
        w.x = a[4] == kUseDefault ? 0 : (int32_t)a[4];
        w.y = a[5] == kUseDefault || a[4] == kUseDefault ? 0 : (int32_t)a[5];
        w.w = a[6] == kUseDefault ? kScreenW : (int32_t)a[6];
        w.h = a[7] == kUseDefault || a[6] == kUseDefault ? kScreenH : (int32_t)a[7];
        if (a[3] & WS_CHILD_) w.parent = a[8];
        else w.owner = a[8];
        w.id = a[9];
        w.z = ++next_z_;
        w.dirty = true;
        windows_[hwnd] = w;
        if (!main_hwnd_) main_hwnd_ = hwnd;
        LOGI("CreateWindowExW: hwnd=0x%X class='%s' title='%s' style=0x%X parent=0x%X rect=%d,%d %dx%d proc=0x%08X",
             hwnd, cls.c_str(), w.title.c_str(), w.style, a[8], w.x, w.y, w.w, w.h, w.proc);

        const uint32_t cs = emu_.guestAlloc(48);
        const uint32_t create[12] = {a[11], a[10], a[9], a[8], (uint32_t)w.h, (uint32_t)w.w,
                                     (uint32_t)w.y, (uint32_t)w.x, a[3], a[2], a[1], a[0]};
        if (cs) memcpy(GPTR(cs), create, sizeof(create));
        callWindow(hwnd, WM_CREATE, 0, cs);
        out_then_ = [this, hwnd, cs](uint32_t result) -> uint32_t {
            emu_.guestFree(cs);
            Window* w = window(hwnd);
            if (!w || result == 0xFFFFFFFF) {
                LOGI("CreateWindowExW: hwnd=0x%X refused by WM_CREATE", hwnd);
                windows_.erase(hwnd);
                if (main_hwnd_ == hwnd) main_hwnd_ = 0;
                return 0;
            }
            callWindow(hwnd, WM_SIZE, 0, packPoint(w->w, w->h));
            if (w->style & WS_VISIBLE_) {
                w->style &= ~WS_VISIBLE_;
                showWindow(hwnd, true);
            }
            return hwnd;
        };
        return hwnd;
    });

    registerCallOut("DestroyWindow", [this](uint32_t* a) -> uint32_t {
        if (!window(a[0])) return FALSE_VAL;
        std::vector<uint32_t> doomed{a[0]};
        for (size_t i = 0; i < doomed.size(); i++)
            for (auto& [h, w] : windows_)
                if (w.parent == doomed[i] || w.owner == doomed[i]) doomed.push_back(h);
        for (uint32_t h : doomed) callWindow(h, WM_DESTROY, 0, 0);
        out_then_ = [this, doomed](uint32_t) -> uint32_t {
            for (uint32_t h : doomed) {
                eraseWindow(h);
                windows_.erase(h);
                for (uint32_t* p : {&main_hwnd_, &focus_hwnd_, &active_hwnd_, &capture_hwnd_, &touch_hwnd_})
                    if (*p == h) *p = 0;
                std::lock_guard<std::mutex> lock(timer_mutex_);
                timers_.erase(std::remove_if(timers_.begin(), timers_.end(),
                                             [h](const WinTimer& t) { return t.hwnd == h; }), timers_.end());
            }
            invalidate(0);
            return TRUE_VAL;
        };
        return TRUE_VAL;
    });

    // --- State ---

    registerCallOut("ShowWindow", [this](uint32_t* a) -> uint32_t {
        Window* w = window(a[0]);
        if (!w) return FALSE_VAL;
        const bool was = w->style & WS_VISIBLE_;
        showWindow(a[0], a[1] != 0);
        out_then_ = [was](uint32_t) -> uint32_t { return was; };
        return was;
    });

    registerCallOut("UpdateWindow", [this](uint32_t* a) -> uint32_t {
        Window* w = window(a[0]);
        if (w && w->dirty && windowShown(a[0])) {
            w->dirty = false;
            callWindow(a[0], WM_PAINT, 0, 0);
        }
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "InvalidateRect", [this](uint32_t* a, int) -> uint32_t {
        invalidate(a[0]);
        return TRUE_VAL;
    });

    registerCallOut("RedrawWindow", [this](uint32_t* a) -> uint32_t {
        const uint32_t hwnd = a[0], flags = a[3];
        if (flags & 1) invalidate(hwnd); // RDW_INVALIDATE
        Window* w = window(hwnd);
        if (w && (flags & 0x100) && w->dirty && windowShown(hwnd)) { // RDW_UPDATENOW
            w->dirty = false;
            callWindow(hwnd, WM_PAINT, 0, 0);
        }
        return TRUE_VAL;
    });

    registerCallOut("MoveWindow", [this](uint32_t* a) -> uint32_t {
        setWindowPos(a[0], (int32_t)a[1], (int32_t)a[2], (int32_t)a[3], (int32_t)a[4]);
        return TRUE_VAL;
    });

    // hwnd, insertAfter, x, y, w, h, flags
    registerCallOut("SetWindowPos", [this](uint32_t* a) -> uint32_t {
        Window* w = window(a[0]);
        if (!w) return FALSE_VAL;
        const uint32_t flags = a[6];
        const bool nosize = flags & 1, nomove = flags & 2;
        if (!(flags & 4)) w->z = a[1] == 1 ? 0 : ++next_z_; // HWND_BOTTOM
        setWindowPos(a[0], nomove ? w->x : (int32_t)a[2], nomove ? w->y : (int32_t)a[3],
                     nosize ? w->w : (int32_t)a[4], nosize ? w->h : (int32_t)a[5]);
        if (flags & 0x40) showWindow(a[0], true);
        if (flags & 0x80) showWindow(a[0], false);
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "BringWindowToTop", [this](uint32_t* a, int) -> uint32_t {
        if (Window* w = window(a[0])) w->z = ++next_z_;
        return TRUE_VAL;
    });

    registerCallOut("SetForegroundWindow", [this](uint32_t* a) -> uint32_t {
        Window* w = window(a[0]);
        if (!w) return FALSE_VAL;
        w->z = ++next_z_;
        if (active_hwnd_ != a[0]) {
            callWindow(active_hwnd_, 0x0006, 0, a[0]);
            callWindow(a[0], 0x0006, 1, active_hwnd_);
            active_hwnd_ = a[0];
        }
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "GetWindowRect", [this](uint32_t* a, int) -> uint32_t {
        if (!a[1]) return FALSE_VAL;
        auto* r = (int32_t*)GPTR(a[1]);
        int32_t x = 0, y = 0, w = kScreenW, h = kScreenH;
        if (Window* win = window(a[0])) { windowOrigin(a[0], x, y); w = win->w; h = win->h; }
        r[0] = x; r[1] = y; r[2] = x + w; r[3] = y + h;
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "GetClientRect", [this](uint32_t* a, int) -> uint32_t {
        if (!a[1]) return FALSE_VAL;
        auto* r = (int32_t*)GPTR(a[1]);
        Window* w = window(a[0]);
        r[0] = 0; r[1] = 0; r[2] = w ? w->w : kScreenW; r[3] = w ? w->h : kScreenH;
        return TRUE_VAL;
    });

    for (int sign : {-1, 1}) {
        L.registerApi("coredll.dll", sign < 0 ? "ScreenToClient" : "ClientToScreen",
                      [this, sign](uint32_t* a, int) -> uint32_t {
            if (!a[1]) return FALSE_VAL;
            int32_t x, y;
            windowOrigin(a[0], x, y);
            auto* p = (int32_t*)GPTR(a[1]);
            p[0] += sign * x;
            p[1] += sign * y;
            return TRUE_VAL;
        });
    }

    // Window data. Negative offsets are predefined, others are the class's extra bytes.
    auto longSlot = [this](uint32_t hwnd, int32_t index) -> uint32_t* {
        Window* w = window(hwnd);
        if (!w) return nullptr;
        switch (index) {
            case -4: return &w->proc;
            case -12: return &w->id;
            case -16: return &w->style;
            case -20: return &w->ex_style;
            default: return &w->longs[index];
        }
    };
    L.registerApi("coredll.dll", "GetWindowLongW", [this, longSlot](uint32_t* a, int) -> uint32_t {
        if ((int32_t)a[1] == -8) { Window* w = window(a[0]); return w ? w->parent | w->owner : 0; }
        if ((int32_t)a[1] == -6) return loader_.getImageBase();
        uint32_t* slot = longSlot(a[0], (int32_t)a[1]);
        return slot ? *slot : 0;
    });
    L.registerApi("coredll.dll", "SetWindowLongW", [longSlot](uint32_t* a, int) -> uint32_t {
        uint32_t* slot = longSlot(a[0], (int32_t)a[1]);
        if (!slot) return 0;
        const uint32_t old = *slot;
        *slot = a[2];
        return old;
    });

    L.registerApi("coredll.dll", "GetParent", [this](uint32_t* a, int) -> uint32_t {
        Window* w = window(a[0]);
        return w ? w->parent | w->owner : 0; // only one of them is set
    });
    L.registerApi("coredll.dll", "FindWindowW", [this](uint32_t* a, int) -> uint32_t {
        const std::string cls = a[0] >= 0x10000 ? readName(GPTR(a[0])) : class_atoms_[a[0]];
        const std::string title = a[1] ? readName(GPTR(a[1])) : "";
        for (auto& [h, w] : windows_)
            if (!w.parent && (!a[0] || w.cls == cls) && (!a[1] || w.title == title)) return h;
        if (!a[0]) return 0;
        return cls == "UcomH" ? kHeadUnit : cls == "SAFPlayer" ? kVoicePlayer : 0;
    });
    L.registerApi("coredll.dll", "GetClassNameW", [this](uint32_t* a, int) -> uint32_t {
        Window* w = window(a[0]);
        if (!w || !a[1] || !a[2]) return 0;
        auto* dst = (char16_t*)GPTR(a[1]);
        const size_t n = std::min<size_t>(w->cls.size(), a[2] - 1);
        std::copy_n(w->cls.data(), n, dst);
        dst[n] = 0;
        return (uint32_t)n;
    });
    L.registerApi("coredll.dll", "IsWindow", [this](uint32_t* a, int) -> uint32_t {
        return window(a[0]) != nullptr;
    });
    L.registerApi("coredll.dll", "IsWindowVisible", [this](uint32_t* a, int) -> uint32_t {
        return windowShown(a[0]);
    });
    registerCallOut("EnableWindow", [this](uint32_t* a) -> uint32_t {
        Window* w = window(a[0]);
        if (!w) return FALSE_VAL;
        const bool was_disabled = w->style & WS_DISABLED_, disable = !a[1];
        if (was_disabled != disable) {
            w->style ^= WS_DISABLED_;
            callWindow(a[0], 0x000A /*WM_ENABLE*/, !disable, 0);
        }
        return was_disabled;
    });

    registerCallOut("SetFocus", [this](uint32_t* a) -> uint32_t {
        const uint32_t old = focus_hwnd_;
        if (old == a[0]) return old;
        focus_hwnd_ = a[0];
        callWindow(old, 0x0008 /*WM_KILLFOCUS*/, a[0], 0);
        callWindow(a[0], 0x0007 /*WM_SETFOCUS*/, old, 0);
        return old;
    });
    L.registerApi("coredll.dll", "GetFocus", [this](uint32_t*, int) -> uint32_t { return focus_hwnd_; });
    L.registerApi("coredll.dll", "SetCapture", [this](uint32_t* a, int) -> uint32_t {
        const uint32_t old = capture_hwnd_;
        capture_hwnd_ = a[0];
        return old;
    });
    L.registerApi("coredll.dll", "ReleaseCapture", [this](uint32_t*, int) -> uint32_t {
        capture_hwnd_ = 0;
        return TRUE_VAL;
    });

    // --- Messages ---

    // MSG: hwnd, message, wParam, lParam, time, pt.x, pt.y
    L.registerApi("coredll.dll", "GetMessageW", [this](uint32_t* a, int) -> uint32_t {
        runPendingThreads();
        auto* msg = (uint32_t*)GPTR(a[0]);
        if (!a[0] || !msg) return 0xFFFFFFFF;
        const bool main = emu_.currentThread() == DynarmicEmu::kMainThread;
        if (main && repaint_start_ != Clock::time_point{}) {
            // Spend at most a fifth of the time on the repaints below
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - repaint_start_).count();
            repaint_ms_ = (uint32_t)std::clamp<int64_t>(ms * 4, 33, 250);
            repaint_start_ = {};
        }
        if (nextMessage(msg, a[1], a[2], a[3], true)) {
            emu_.waitDone();
            return TRUE_VAL;
        }
        if (main && quit_posted_.load()) { emu_.waitDone(); msg[1] = WM_QUIT; return 0; }
        if (emu_.waitBlock(main ? repaint_ms_ : DynarmicEmu::kInfinite)) return 0;

        // Keep an idle main window repainting: it draws its children from WM_PAINT, and
        // whatever invalidates it on the real device may not be emulated
        repaint_start_ = Clock::now();
        msg[0] = main_hwnd_;
        msg[1] = WM_PAINT;
        msg[2] = msg[3] = 0;
        msg[4] = tickMs();
        msg[5] = msg[6] = 0;
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "PeekMessageW", [this](uint32_t* a, int) -> uint32_t {
        auto* msg = (uint32_t*)GPTR(a[0]);
        return a[0] && msg && nextMessage(msg, a[1], a[2], a[3], a[4] & 1);
    });

    registerCallOut("DispatchMessageW", [this, lastResult](uint32_t* a) -> uint32_t {
        if (!a[0]) return 0;
        auto* msg = (uint32_t*)GPTR(a[0]);
        if (msg[1] == WM_TIMER && msg[3]) callGuest(msg[3], msg[0], WM_TIMER, msg[2], tickMs());
        else callWindow(msg[0], msg[1], msg[2], msg[3]);
        out_then_ = lastResult;
        return 0;
    });

    registerCallOut("SendMessageW", [this, lastResult](uint32_t* a) -> uint32_t {
        if (a[0] == kHeadUnit) return headUnitReceive(a[1], a[3]);
        if (a[0] == kVoicePlayer) return voiceReceive(a[1], a[3]);
        callWindow(a[0], a[1], a[2], a[3]);
        out_then_ = lastResult;
        return 0;
    });

    registerCallOut("CallWindowProcW", [this, lastResult](uint32_t* a) -> uint32_t {
        if (a[0]) callGuest(a[0], a[1], a[2], a[3], a[4]);
        out_then_ = lastResult;
        return 0;
    });

    L.registerApi("coredll.dll", "PostMessageW", [this](uint32_t* a, int) -> uint32_t {
        std::lock_guard<std::mutex> lock(msg_mutex_);
        if (msg_queue_.size() < 10000) msg_queue_.push_back({a[0], a[1], a[2], a[3]});
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "DefWindowProcW", [](uint32_t* a, int) -> uint32_t {
        return a[1] == WM_ERASEBKGND;
    });

    // --- Timers ---

    L.registerApi("coredll.dll", "SetTimer", [this](uint32_t* a, int) -> uint32_t {
        LOGI("SetTimer: hwnd=0x%X id=%u ms=%u proc=0x%X", a[0], a[1], a[2], a[3]);
        std::lock_guard<std::mutex> lock(timer_mutex_);
        const uint32_t id = a[0] ? a[1] : 0x8000 + ++next_timer_;
        const uint32_t ms = std::max(a[2], 10u);
        timers_.erase(std::remove_if(timers_.begin(), timers_.end(),
            [&](const WinTimer& t) { return t.hwnd == a[0] && t.id == id; }), timers_.end());
        WinTimer t{};
        t.hwnd = a[0];
        t.id = id;
        t.interval_ms = ms;
        t.next_fire = Clock::now() + std::chrono::milliseconds(ms);
        t.proc = a[3];
        timers_.push_back(t);
        return id ? id : 1;
    });
}
