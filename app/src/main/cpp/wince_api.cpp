#include "wince_api.h"
#include "vfs.h"
#include "gps_bridge.h"
#include <android/log.h>
#include <unordered_map>
#include <cstring>
#include <ctime>
#include <chrono>
#include <sys/mman.h>

#define TAG "WinCEApi"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

WinCEApi::WinCEApi(PELoader& loader, VirtualFS& vfs, GpsBridge& gps)
    : loader_(loader), vfs_(vfs), gps_(gps), next_handle_(0x1000) {}

HANDLE WinCEApi::allocHandle() {
    return next_handle_++;
}

void WinCEApi::registerAll() {
    registerKernel();
    registerFile();
    registerGdi();
    registerWindow();
    registerComm();
    registerMisc();
}

void WinCEApi::registerKernel() {
    auto& L = loader_;

    L.registerApi("coredll.dll", "GetLastError", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "SetLastError", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "GetTickCount", [](uint32_t* a, int n) -> uint32_t {
        auto now = std::chrono::steady_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch());
        return (uint32_t)ms.count();
    });

    L.registerApi("coredll.dll", "QueryPerformanceCounter", [](uint32_t* a, int n) -> uint32_t {
        auto now = std::chrono::high_resolution_clock::now();
        auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch());
        if (a[0]) {
            *(int64_t*)(uintptr_t)a[0] = ns.count();
        }
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "QueryPerformanceFrequency", [](uint32_t* a, int n) -> uint32_t {
        if (a[0]) {
            *(int64_t*)(uintptr_t)a[0] = 1000000000LL; // nanoseconds
        }
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "Sleep", [](uint32_t* a, int n) -> uint32_t {
        usleep(a[0] * 1000);
        return 0;
    });

    L.registerApi("coredll.dll", "GetCurrentThreadId", [](uint32_t* a, int n) -> uint32_t {
        return 1;
    });

    L.registerApi("coredll.dll", "GetCurrentProcessId", [](uint32_t* a, int n) -> uint32_t {
        return 100;
    });

    L.registerApi("coredll.dll", "CreateThread", [this](uint32_t* a, int n) -> uint32_t {
        // a[0]=lpSA, a[1]=stackSize, a[2]=lpStartAddress, a[3]=lpParameter, a[4]=flags, a[5]=lpThreadId
        uint32_t startAddr = a[2];
        uint32_t param = a[3];
        LOGI("CreateThread: start=0x%08X param=0x%08X", startAddr, param);

        if (!startAddr) return 0;

        struct ThreadArgs {
            uint32_t startAddr;
            uint32_t param;
        };
        auto* args = new ThreadArgs{startAddr, param};

        pthread_t thread;
        int ret = pthread_create(&thread, nullptr, [](void* arg) -> void* {
            auto* ta = (struct ThreadArgs*)arg; // redeclare struct for lambda
            typedef uint32_t (*ThreadStartFn)(uint32_t);
            ThreadStartFn fn = (ThreadStartFn)(uintptr_t)ta->startAddr;
            uint32_t p = ta->param;
            delete (struct ThreadArgs*)arg;
            __android_log_print(ANDROID_LOG_INFO, "WinCEApi",
                "Thread started: fn=0x%08X param=0x%08X", (uint32_t)(uintptr_t)fn, p);
            fn(p);
            return nullptr;
        }, args);

        if (ret != 0) {
            LOGW("CreateThread: pthread_create failed: %d", ret);
            delete args;
            return 0;
        }
        pthread_detach(thread);
        uint32_t handle = allocHandle();
        if (a[5]) *(uint32_t*)(uintptr_t)a[5] = (uint32_t)thread;
        return handle;
    });

    L.registerApi("coredll.dll", "CreateEventW", [this](uint32_t* a, int n) -> uint32_t {
        return allocHandle();
    });

    L.registerApi("coredll.dll", "SetEvent", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "ResetEvent", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "WaitForSingleObject", [](uint32_t* a, int n) -> uint32_t {
        return 0; // WAIT_OBJECT_0
    });

    L.registerApi("coredll.dll", "WaitForMultipleObjects", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "CloseHandle", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "CreateMutexW", [this](uint32_t* a, int n) -> uint32_t {
        return allocHandle();
    });

    L.registerApi("coredll.dll", "ReleaseMutex", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "InitializeCriticalSection", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "EnterCriticalSection", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "LeaveCriticalSection", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "DeleteCriticalSection", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "VirtualAlloc", [](uint32_t* a, int n) -> uint32_t {
        void* ptr = mmap(nullptr, a[1], PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        return (uint32_t)(uintptr_t)ptr;
    });

    L.registerApi("coredll.dll", "VirtualFree", [](uint32_t* a, int n) -> uint32_t {
        if (a[0] && a[1]) munmap((void*)(uintptr_t)a[0], a[1]);
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "LocalAlloc", [](uint32_t* a, int n) -> uint32_t {
        void* ptr = calloc(1, a[1]);
        return (uint32_t)(uintptr_t)ptr;
    });

    L.registerApi("coredll.dll", "LocalFree", [](uint32_t* a, int n) -> uint32_t {
        if (a[0]) free((void*)(uintptr_t)a[0]);
        return 0;
    });

    L.registerApi("coredll.dll", "GetModuleHandleW", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0] == 0) return (uint32_t)(uintptr_t)loader_.getImageBase();
        return 0;
    });

    L.registerApi("coredll.dll", "LoadLibraryW", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        const char16_t* wname = (const char16_t*)(uintptr_t)a[0];
        std::string name;
        while (*wname && *wname < 128) { name += (char)*wname; wname++; }
        LOGI("LoadLibraryW: %s", name.c_str());

        std::string path = vfs_.resolve(name);
        if (loader_.loadDll(path, name)) {
            auto* mod = loader_.getModule(name);
            return mod ? (uint32_t)(uintptr_t)mod->base : 0;
        }
        return 0;
    });

    L.registerApi("coredll.dll", "GetProcAddressW", [](uint32_t* a, int n) -> uint32_t {
        LOGI("GetProcAddressW stub: module=0x%08X", a[0]);
        return 0;
    });

    L.registerApi("coredll.dll", "FreeLibrary", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "GetSystemInfo", [](uint32_t* a, int n) -> uint32_t {
        if (a[0]) {
            memset((void*)(uintptr_t)a[0], 0, 36);
            // wProcessorArchitecture = ARM (5)
            *(uint16_t*)(uintptr_t)a[0] = 5;
            // dwPageSize = 4096
            *(uint32_t*)(uintptr_t)(a[0] + 4) = 4096;
        }
        return 0;
    });

    L.registerApi("coredll.dll", "GetVersionExW", [](uint32_t* a, int n) -> uint32_t {
        if (a[0]) {
            // WinCE 6.0
            *(uint32_t*)(uintptr_t)(a[0] + 4) = 6; // dwMajorVersion
            *(uint32_t*)(uintptr_t)(a[0] + 8) = 0; // dwMinorVersion
            *(uint32_t*)(uintptr_t)(a[0] + 16) = 3; // VER_PLATFORM_WIN32_CE
        }
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "OutputDebugStringW", [](uint32_t* a, int n) -> uint32_t {
        if (a[0]) {
            const char16_t* ws = (const char16_t*)(uintptr_t)a[0];
            std::string s;
            while (*ws && s.length() < 256) { s += (char)*ws; ws++; }
            LOGI("WinCE Debug: %s", s.c_str());
        }
        return 0;
    });
}

void WinCEApi::registerFile() {
    auto& L = loader_;

    L.registerApi("coredll.dll", "CreateFileW", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return INVALID_HANDLE_VALUE;
        const char16_t* wpath = (const char16_t*)(uintptr_t)a[0];
        std::string path;
        while (*wpath && *wpath < 256) { path += (char)*wpath; wpath++; }

        LOGI("CreateFileW: %s", path.c_str());

        // Check if this is a COM port (GPS serial)
        if (path.find("COM") == 0) {
            return gps_.openPort(path);
        }

        std::string real_path = vfs_.resolve(path);
        int fd = vfs_.openFile(real_path, a[1], a[4]);
        if (fd < 0) return INVALID_HANDLE_VALUE;
        return (uint32_t)fd + 0x3000;
    });

    L.registerApi("coredll.dll", "ReadFile", [this](uint32_t* a, int n) -> uint32_t {
        HANDLE h = a[0];

        if (gps_.isGpsHandle(h)) {
            uint32_t read = gps_.read((uint8_t*)(uintptr_t)a[1], a[2]);
            if (a[3]) *(uint32_t*)(uintptr_t)a[3] = read;
            return read > 0 ? TRUE_VAL : FALSE_VAL;
        }

        int fd = (int)(h - 0x3000);
        ssize_t r = ::read(fd, (void*)(uintptr_t)a[1], a[2]);
        if (a[3]) *(uint32_t*)(uintptr_t)a[3] = (r > 0) ? r : 0;
        return r >= 0 ? TRUE_VAL : FALSE_VAL;
    });

    L.registerApi("coredll.dll", "WriteFile", [this](uint32_t* a, int n) -> uint32_t {
        HANDLE h = a[0];
        if (gps_.isGpsHandle(h)) {
            if (a[3]) *(uint32_t*)(uintptr_t)a[3] = a[2];
            return TRUE_VAL;
        }

        int fd = (int)(h - 0x3000);
        ssize_t w = ::write(fd, (void*)(uintptr_t)a[1], a[2]);
        if (a[3]) *(uint32_t*)(uintptr_t)a[3] = (w > 0) ? w : 0;
        return w >= 0 ? TRUE_VAL : FALSE_VAL;
    });

    L.registerApi("coredll.dll", "SetFilePointer", [](uint32_t* a, int n) -> uint32_t {
        int fd = (int)(a[0] - 0x3000);
        off_t pos = lseek(fd, (int32_t)a[1], a[3]);
        return (uint32_t)pos;
    });

    L.registerApi("coredll.dll", "GetFileSize", [](uint32_t* a, int n) -> uint32_t {
        int fd = (int)(a[0] - 0x3000);
        off_t cur = lseek(fd, 0, SEEK_CUR);
        off_t size = lseek(fd, 0, SEEK_END);
        lseek(fd, cur, SEEK_SET);
        return (uint32_t)size;
    });

    L.registerApi("coredll.dll", "FindFirstFileW", [this](uint32_t* a, int n) -> uint32_t {
        LOGI("FindFirstFileW stub");
        return INVALID_HANDLE_VALUE;
    });

    L.registerApi("coredll.dll", "GetFileAttributesW", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return INVALID_HANDLE_VALUE;
        const char16_t* wpath = (const char16_t*)(uintptr_t)a[0];
        std::string path;
        while (*wpath && *wpath < 256) { path += (char)*wpath; wpath++; }
        std::string real = vfs_.resolve(path);
        return vfs_.getAttributes(real);
    });

    L.registerApi("coredll.dll", "CreateDirectoryW", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });
}

void WinCEApi::registerGdi() {
    auto& L = loader_;

    L.registerApi("coredll.dll", "GetDC", [this](uint32_t* a, int n) -> uint32_t {
        return allocHandle();
    });

    L.registerApi("coredll.dll", "ReleaseDC", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "CreateCompatibleDC", [this](uint32_t* a, int n) -> uint32_t {
        return allocHandle();
    });

    L.registerApi("coredll.dll", "DeleteDC", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "BitBlt", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "SelectObject", [](uint32_t* a, int n) -> uint32_t {
        return a[1];
    });

    L.registerApi("coredll.dll", "GetSystemMetrics", [](uint32_t* a, int n) -> uint32_t {
        switch (a[0]) {
            case 0: return 800;  // SM_CXSCREEN
            case 1: return 480;  // SM_CYSCREEN
            default: return 0;
        }
    });
}

void WinCEApi::registerWindow() {
    auto& L = loader_;

    // RegisterClassW: WNDCLASS* → save WndProc (offset 4) keyed by className (offset 36)
    L.registerApi("coredll.dll", "RegisterClassW", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        uint32_t* wc = (uint32_t*)(uintptr_t)a[0];
        uint32_t wndproc = wc[1]; // lpfnWndProc at offset 4
        uint32_t classNamePtr = wc[9]; // lpszClassName at offset 36
        std::string clsName;
        if (classNamePtr) {
            const char16_t* wn = (const char16_t*)(uintptr_t)classNamePtr;
            for (const char16_t* p = wn; *p; p++) clsName += (char)(*p & 0x7F);
        }
        if (clsName.empty()) clsName = "_default_";
        wndclass_procs_[clsName] = wndproc;
        LOGI("RegisterClassW: class='%s' wndproc=0x%08X", clsName.c_str(), wndproc);
        return 0xC001;
    });

    // CreateWindowExW: dwExStyle, lpClassName, lpWindowName, dwStyle, x, y, w, h, hParent, hMenu, hInst, lpParam
    L.registerApi("coredll.dll", "CreateWindowExW", [this](uint32_t* a, int n) -> uint32_t {
        uint32_t hwnd = allocHandle();
        // a[1] = lpClassName
        std::string clsName;
        if (a[1]) {
            if (a[1] < 0x10000) {
                clsName = "atom_" + std::to_string(a[1]);
            } else {
                const char16_t* wn = (const char16_t*)(uintptr_t)a[1];
                clsName.clear();
                for (const char16_t* p = wn; *p; p++) clsName += (char)(*p & 0x7F);
            }
        }
        auto it = wndclass_procs_.find(clsName);
        if (it != wndclass_procs_.end()) {
            hwnd_procs_[hwnd] = it->second;
            LOGI("CreateWindowExW: hwnd=0x%X class='%s' wndproc=0x%08X", hwnd, clsName.c_str(), it->second);
        } else {
            LOGI("CreateWindowExW: hwnd=0x%X class='%s' (no wndproc found)", hwnd, clsName.c_str());
        }
        if (main_hwnd_ == 0) main_hwnd_ = hwnd;
        return hwnd;
    });

    L.registerApi("coredll.dll", "ShowWindow", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "UpdateWindow", [this](uint32_t* a, int n) -> uint32_t {
        // Queue a WM_PAINT for this window
        if (a[0]) {
            std::lock_guard<std::mutex> lock(msg_mutex_);
            msg_queue_.push_back({a[0], WM_PAINT, 0, 0});
        }
        return TRUE_VAL;
    });

    // GetMessageW: fills MSG struct at a[0], filtered by hwnd a[1]
    // MSG: hwnd(0), message(4), wParam(8), lParam(12), time(16), pt.x(20), pt.y(24)
    L.registerApi("coredll.dll", "GetMessageW", [this](uint32_t* a, int n) -> uint32_t {
        if (quit_posted_.load()) return 0; // WM_QUIT

        uint32_t* msg = (uint32_t*)(uintptr_t)a[0];
        if (!msg) { usleep(16000); return TRUE_VAL; }

        // Check for queued messages
        {
            std::lock_guard<std::mutex> lock(msg_mutex_);
            if (!msg_queue_.empty()) {
                auto& m = msg_queue_.front();
                msg[0] = m.hwnd;
                msg[1] = m.message;
                msg[2] = m.wParam;
                msg[3] = m.lParam;
                msg[4] = (uint32_t)(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
                msg[5] = 0; msg[6] = 0;
                msg_queue_.erase(msg_queue_.begin());
                return TRUE_VAL;
            }
        }

        // Check timers
        {
            std::lock_guard<std::mutex> lock(timer_mutex_);
            auto now = std::chrono::steady_clock::now();
            for (auto& t : timers_) {
                if (now >= t.next_fire) {
                    msg[0] = t.hwnd;
                    msg[1] = WM_TIMER;
                    msg[2] = t.id;
                    msg[3] = 0;
                    msg[4] = (uint32_t)(std::chrono::duration_cast<std::chrono::milliseconds>(
                        now.time_since_epoch()).count());
                    msg[5] = 0; msg[6] = 0;
                    t.next_fire = now + std::chrono::milliseconds(t.interval_ms);
                    return TRUE_VAL;
                }
            }
        }

        // Generate periodic WM_PAINT (~30fps)
        paint_counter_++;
        if (paint_counter_ >= 2) {
            paint_counter_ = 0;
            uint32_t hwnd = main_hwnd_ ? main_hwnd_ : 0x1000;
            msg[0] = hwnd;
            msg[1] = WM_PAINT;
            msg[2] = 0;
            msg[3] = 0;
            msg[4] = (uint32_t)(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
            msg[5] = 0; msg[6] = 0;
            usleep(16000);
            return TRUE_VAL;
        }

        // Sleep and return a null message (WM_NULL = 0)
        usleep(16000);
        msg[0] = main_hwnd_ ? main_hwnd_ : 0x1000;
        msg[1] = 0; // WM_NULL
        msg[2] = 0;
        msg[3] = 0;
        msg[4] = (uint32_t)(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
        msg[5] = 0; msg[6] = 0;
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "PeekMessageW", [this](uint32_t* a, int n) -> uint32_t {
        // a[0]=lpMsg, a[1]=hwnd, a[2]=wMsgFilterMin, a[3]=wMsgFilterMax, a[4]=wRemoveMsg
        uint32_t* msg = (uint32_t*)(uintptr_t)a[0];
        if (!msg) return 0;
        std::lock_guard<std::mutex> lock(msg_mutex_);
        if (!msg_queue_.empty()) {
            auto& m = msg_queue_.front();
            msg[0] = m.hwnd; msg[1] = m.message; msg[2] = m.wParam; msg[3] = m.lParam;
            msg[4] = 0; msg[5] = 0; msg[6] = 0;
            if (a[4] & 1) msg_queue_.erase(msg_queue_.begin()); // PM_REMOVE
            return TRUE_VAL;
        }
        return 0;
    });

    L.registerApi("coredll.dll", "TranslateMessage", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    // DispatchMessageW: call WndProc(hwnd, msg, wParam, lParam) directly
    L.registerApi("coredll.dll", "DispatchMessageW", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        uint32_t* msg = (uint32_t*)(uintptr_t)a[0];
        uint32_t hwnd = msg[0];
        uint32_t message = msg[1];
        uint32_t wParam = msg[2];
        uint32_t lParam = msg[3];

        auto it = hwnd_procs_.find(hwnd);
        if (it != hwnd_procs_.end() && it->second) {
            WndProcFn proc = (WndProcFn)(uintptr_t)it->second;
            return proc(hwnd, message, wParam, lParam);
        }
        return 0;
    });

    L.registerApi("coredll.dll", "PostMessageW", [this](uint32_t* a, int n) -> uint32_t {
        std::lock_guard<std::mutex> lock(msg_mutex_);
        msg_queue_.push_back({a[0], a[1], a[2], a[3]});
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "SendMessageW", [this](uint32_t* a, int n) -> uint32_t {
        // Synchronous: call WndProc directly
        auto it = hwnd_procs_.find(a[0]);
        if (it != hwnd_procs_.end() && it->second) {
            WndProcFn proc = (WndProcFn)(uintptr_t)it->second;
            return proc(a[0], a[1], a[2], a[3]);
        }
        return 0;
    });

    L.registerApi("coredll.dll", "DefWindowProcW", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "PostQuitMessage", [this](uint32_t* a, int n) -> uint32_t {
        quit_posted_.store(true);
        return 0;
    });

    L.registerApi("coredll.dll", "SetTimer", [this](uint32_t* a, int n) -> uint32_t {
        uint32_t hwnd = a[0], id = a[1], ms = a[2];
        LOGI("SetTimer: hwnd=0x%X id=%u ms=%u", hwnd, id, ms);
        if (ms < 10) ms = 10;
        std::lock_guard<std::mutex> lock(timer_mutex_);
        // Replace existing timer with same hwnd+id
        for (auto& t : timers_) {
            if (t.hwnd == hwnd && t.id == id) {
                t.interval_ms = ms;
                t.next_fire = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
                return id ? id : 1;
            }
        }
        timers_.push_back({hwnd, id, ms,
            std::chrono::steady_clock::now() + std::chrono::milliseconds(ms)});
        return id ? id : 1;
    });

    L.registerApi("coredll.dll", "KillTimer", [this](uint32_t* a, int n) -> uint32_t {
        std::lock_guard<std::mutex> lock(timer_mutex_);
        for (auto it = timers_.begin(); it != timers_.end(); ++it) {
            if (it->hwnd == a[0] && it->id == a[1]) {
                timers_.erase(it);
                return TRUE_VAL;
            }
        }
        return TRUE_VAL;
    });
}

void WinCEApi::registerComm() {
    auto& L = loader_;

    L.registerApi("coredll.dll", "SetCommState", [](uint32_t* a, int n) -> uint32_t {
        LOGI("SetCommState: handle=0x%X (GPS serial config)", a[0]);
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "GetCommState", [](uint32_t* a, int n) -> uint32_t {
        if (a[1]) {
            // DCB struct: set baud rate 4800 (Trimble Bison default)
            *(uint32_t*)(uintptr_t)(a[1] + 4) = 4800;
        }
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "SetCommTimeouts", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "EscapeCommFunction", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "PurgeComm", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });
}

void WinCEApi::registerMisc() {
    auto& L = loader_;

    L.registerApi("coredll.dll", "MultiByteToWideChar", [](uint32_t* a, int n) -> uint32_t {
        const char* src = (const char*)(uintptr_t)a[2];
        char16_t* dst = (char16_t*)(uintptr_t)a[4];
        int srclen = (int)a[3];
        int dstlen = (int)a[5];
        if (srclen < 0) srclen = strlen(src) + 1;
        if (!dst || !dstlen) return srclen;
        int i = 0;
        for (; i < srclen && i < dstlen; i++) {
            dst[i] = (uint8_t)src[i];
        }
        return i;
    });

    L.registerApi("coredll.dll", "WideCharToMultiByte", [](uint32_t* a, int n) -> uint32_t {
        const char16_t* src = (const char16_t*)(uintptr_t)a[2];
        char* dst = (char*)(uintptr_t)a[4];
        int srclen = (int)a[3];
        int dstlen = (int)a[5];
        if (srclen < 0) {
            srclen = 0;
            const char16_t* p = src;
            while (*p++) srclen++;
            srclen++;
        }
        if (!dst || !dstlen) return srclen;
        int i = 0;
        for (; i < srclen && i < dstlen; i++) {
            dst[i] = (char)(src[i] & 0xFF);
        }
        return i;
    });

    L.registerApi("coredll.dll", "GetSystemTime", [](uint32_t* a, int n) -> uint32_t {
        time_t t = time(nullptr);
        struct tm* tm = gmtime(&t);
        if (a[0] && tm) {
            uint16_t* st = (uint16_t*)(uintptr_t)a[0];
            st[0] = tm->tm_year + 1900;
            st[1] = tm->tm_mon + 1;
            st[2] = tm->tm_wday;
            st[3] = tm->tm_mday;
            st[4] = tm->tm_hour;
            st[5] = tm->tm_min;
            st[6] = tm->tm_sec;
            st[7] = 0;
        }
        return 0;
    });

    L.registerApi("coredll.dll", "GetLocalTime", [](uint32_t* a, int n) -> uint32_t {
        time_t t = time(nullptr);
        struct tm* tm = localtime(&t);
        if (a[0] && tm) {
            uint16_t* st = (uint16_t*)(uintptr_t)a[0];
            st[0] = tm->tm_year + 1900;
            st[1] = tm->tm_mon + 1;
            st[2] = tm->tm_wday;
            st[3] = tm->tm_mday;
            st[4] = tm->tm_hour;
            st[5] = tm->tm_min;
            st[6] = tm->tm_sec;
            st[7] = 0;
        }
        return 0;
    });

    // Registry stubs
    L.registerApi("coredll.dll", "RegOpenKeyExW", [](uint32_t* a, int n) -> uint32_t {
        return 2; // ERROR_FILE_NOT_FOUND
    });

    L.registerApi("coredll.dll", "RegQueryValueExW", [](uint32_t* a, int n) -> uint32_t {
        return 2;
    });

    L.registerApi("coredll.dll", "RegCloseKey", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "RegSetValueExW", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "RegCreateKeyExW", [](uint32_t* a, int n) -> uint32_t {
        // a[8] = phkResult
        if (n > 8 && a[8]) *(uint32_t*)(uintptr_t)a[8] = 0xBEEF;
        return 0;
    });

    // --- Additional kernel APIs ---

    L.registerApi("coredll.dll", "wsprintfW", [](uint32_t* a, int n) -> uint32_t {
        // Can't really implement varargs through thunk; just write empty string
        if (a[0]) *(uint16_t*)(uintptr_t)a[0] = 0;
        return 0;
    });

    L.registerApi("coredll.dll", "wvsprintfW", [](uint32_t* a, int n) -> uint32_t {
        if (a[0]) *(uint16_t*)(uintptr_t)a[0] = 0;
        return 0;
    });

    L.registerApi("coredll.dll", "SetThreadPriority", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "GetThreadPriority", [](uint32_t* a, int n) -> uint32_t {
        return 0; // THREAD_PRIORITY_NORMAL
    });

    L.registerApi("coredll.dll", "CeSetThreadPriority", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "CeGetThreadPriority", [](uint32_t* a, int n) -> uint32_t {
        return 251;
    });

    L.registerApi("coredll.dll", "CreateProcessW", [](uint32_t* a, int n) -> uint32_t {
        LOGW("CreateProcessW called - stubbed");
        return 0; // fail
    });

    L.registerApi("coredll.dll", "DeviceIoControl", [](uint32_t* a, int n) -> uint32_t {
        LOGW("DeviceIoControl code=0x%X", a[1]);
        return 0;
    });

    L.registerApi("coredll.dll", "DeleteFileW", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        const char16_t* wpath = (const char16_t*)(uintptr_t)a[0];
        // Convert char16_t to narrow string for VFS
        std::string narrow;
        for (const char16_t* p = wpath; *p; p++) narrow += (char)(*p & 0x7F);
        std::string resolved = vfs_.resolve(narrow);
        return (remove(resolved.c_str()) == 0) ? TRUE_VAL : 0;
    });

    L.registerApi("coredll.dll", "CopyFileW", [this](uint32_t* a, int n) -> uint32_t {
        LOGW("CopyFileW - stubbed");
        return 0;
    });

    L.registerApi("coredll.dll", "MoveFileW", [this](uint32_t* a, int n) -> uint32_t {
        LOGW("MoveFileW - stubbed");
        return 0;
    });

    L.registerApi("coredll.dll", "RemoveDirectoryW", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "GetModuleHandleW", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return (uint32_t)(uintptr_t)loader_.getImageBase();
        return (uint32_t)(uintptr_t)loader_.getImageBase();
    });

    L.registerApi("coredll.dll", "GetModuleFileNameW", [](uint32_t* a, int n) -> uint32_t {
        if (a[1] && a[2] > 0) {
            const char16_t path[] = u"\\DiskA\\Application\\Navi\\HGdNavi.exe";
            uint32_t len = sizeof(path) / 2;
            if (len > a[2]) len = a[2];
            memcpy((void*)(uintptr_t)a[1], path, len * 2);
            return len - 1;
        }
        return 0;
    });

    L.registerApi("coredll.dll", "LoadLibraryW", [](uint32_t* a, int n) -> uint32_t {
        LOGW("LoadLibraryW - stubbed");
        return 0;
    });

    L.registerApi("coredll.dll", "FreeLibrary", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "GetProcAddressW", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "GetCommandLineW", [](uint32_t* a, int n) -> uint32_t {
        static char16_t cmd[] = u"";
        return (uint32_t)(uintptr_t)cmd;
    });

    L.registerApi("coredll.dll", "GetSystemPowerStatusEx2", [](uint32_t* a, int n) -> uint32_t {
        if (a[0] && a[1] >= 4) memset((void*)(uintptr_t)a[0], 0, a[1]);
        return a[1];
    });

    L.registerApi("coredll.dll", "SystemParametersInfoW", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "KernelIoControl", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    // --- GDI APIs ---

    L.registerApi("coredll.dll", "CreateDCW", [this](uint32_t* a, int n) -> uint32_t {
        return allocHandle();
    });

    L.registerApi("coredll.dll", "CreateCompatibleDC", [this](uint32_t* a, int n) -> uint32_t {
        return allocHandle();
    });

    L.registerApi("coredll.dll", "DeleteDC", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "CreateCompatibleBitmap", [this](uint32_t* a, int n) -> uint32_t {
        return allocHandle();
    });

    L.registerApi("coredll.dll", "CreateDIBSection", [this](uint32_t* a, int n) -> uint32_t {
        // a[0]=hdc, a[1]=pbmi, a[2]=usage, a[3]=ppvBits, a[4]=hSection, a[5]=offset
        uint32_t w = 800, h = 480;
        if (a[1]) {
            uint32_t* bmi = (uint32_t*)(uintptr_t)a[1];
            w = bmi[1]; h = bmi[2];
            if ((int32_t)h < 0) h = -(int32_t)h;
        }
        uint32_t sz = w * h * 4;
        void* bits = calloc(1, sz);
        if (a[3]) *(uint32_t*)(uintptr_t)a[3] = (uint32_t)(uintptr_t)bits;
        LOGI("CreateDIBSection %ux%u → bits=%p", w, h, bits);
        return allocHandle();
    });

    L.registerApi("coredll.dll", "SelectObject", [](uint32_t* a, int n) -> uint32_t {
        return a[1]; // return previous (fake)
    });

    L.registerApi("coredll.dll", "DeleteObject", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "GetStockObject", [](uint32_t* a, int n) -> uint32_t {
        return 0x80000000 | a[0]; // fake handle
    });

    L.registerApi("coredll.dll", "CreatePen", [this](uint32_t* a, int n) -> uint32_t {
        return allocHandle();
    });

    L.registerApi("coredll.dll", "CreateSolidBrush", [this](uint32_t* a, int n) -> uint32_t {
        return allocHandle();
    });

    L.registerApi("coredll.dll", "CreateFontIndirectW", [this](uint32_t* a, int n) -> uint32_t {
        return allocHandle();
    });

    L.registerApi("coredll.dll", "SetBkMode", [](uint32_t* a, int n) -> uint32_t {
        return 1; // previous mode
    });

    L.registerApi("coredll.dll", "SetBkColor", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "SetTextColor", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "GetTextExtentExPointW", [](uint32_t* a, int n) -> uint32_t {
        // a[4]=lpSize (POINT: cx, cy)
        if (a[4]) {
            uint32_t* sz = (uint32_t*)(uintptr_t)a[4];
            sz[0] = a[2] * 8; // cx rough estimate
            sz[1] = 16;       // cy
        }
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "GetObjectW", [](uint32_t* a, int n) -> uint32_t {
        if (a[2] && a[1] > 0) memset((void*)(uintptr_t)a[2], 0, a[1]);
        return a[1];
    });

    L.registerApi("coredll.dll", "Rectangle", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "Ellipse", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "Polyline", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "Polygon", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "MoveToEx", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "LineTo", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "FillRect", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "DrawTextW", [](uint32_t* a, int n) -> uint32_t {
        return 16; // height
    });

    L.registerApi("coredll.dll", "ExtTextOutW", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "SetPixel", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "GetPixel", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "StretchBlt", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "AlphaBlend", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "TransparentImage", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "SetDIBitsToDevice", [](uint32_t* a, int n) -> uint32_t {
        return 1;
    });

    L.registerApi("coredll.dll", "GetDeviceCaps", [](uint32_t* a, int n) -> uint32_t {
        // Common device caps
        switch (a[1]) {
            case 8:  return 800;  // HORZRES
            case 10: return 480;  // VERTRES
            case 12: return 24;   // BITSPIXEL
            case 88: return 96;   // LOGPIXELSX
            case 90: return 96;   // LOGPIXELSY
            default: return 0;
        }
    });

    L.registerApi("coredll.dll", "SetStretchBltMode", [](uint32_t* a, int n) -> uint32_t {
        return 1;
    });

    L.registerApi("coredll.dll", "SetROP2", [](uint32_t* a, int n) -> uint32_t {
        return 1;
    });

    L.registerApi("coredll.dll", "GetClipBox", [](uint32_t* a, int n) -> uint32_t {
        if (a[1]) {
            uint32_t* r = (uint32_t*)(uintptr_t)a[1];
            r[0] = 0; r[1] = 0; r[2] = 800; r[3] = 480;
        }
        return 1; // SIMPLEREGION
    });

    L.registerApi("coredll.dll", "CreateRectRgnIndirect", [this](uint32_t* a, int n) -> uint32_t {
        return allocHandle();
    });

    L.registerApi("coredll.dll", "SelectClipRgn", [](uint32_t* a, int n) -> uint32_t {
        return 1;
    });

    L.registerApi("coredll.dll", "SetViewportOrgEx", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "LoadImageW", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "LoadBitmapW", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "LoadIconW", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "LoadCursorW", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    // --- Window APIs ---

    L.registerApi("coredll.dll", "FindWindowW", [](uint32_t* a, int n) -> uint32_t {
        return 0; // not found
    });

    L.registerApi("coredll.dll", "SetWindowPos", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "MoveWindow", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "InvalidateRect", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "GetWindowRect", [](uint32_t* a, int n) -> uint32_t {
        if (a[1]) {
            uint32_t* r = (uint32_t*)(uintptr_t)a[1];
            r[0] = 0; r[1] = 0; r[2] = 800; r[3] = 480;
        }
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "GetClientRect", [](uint32_t* a, int n) -> uint32_t {
        if (a[1]) {
            uint32_t* r = (uint32_t*)(uintptr_t)a[1];
            r[0] = 0; r[1] = 0; r[2] = 800; r[3] = 480;
        }
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "SetCapture", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "ReleaseCapture", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "SetForegroundWindow", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "SetFocus", [](uint32_t* a, int n) -> uint32_t {
        return a[0];
    });

    L.registerApi("coredll.dll", "GetFocus", [](uint32_t* a, int n) -> uint32_t {
        return 0x100;
    });

    L.registerApi("coredll.dll", "SetWindowLongW", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "GetWindowLongW", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "IsWindow", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "IsWindowVisible", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "EnableWindow", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "DestroyWindow", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "PtInRect", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        int32_t* r = (int32_t*)(uintptr_t)a[0];
        int32_t x = (int32_t)a[1], y = (int32_t)a[2];
        return (x >= r[0] && x < r[2] && y >= r[1] && y < r[3]) ? TRUE_VAL : 0;
    });

    L.registerApi("coredll.dll", "ScreenToClient", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "ClientToScreen", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "SetRect", [](uint32_t* a, int n) -> uint32_t {
        if (a[0]) {
            int32_t* r = (int32_t*)(uintptr_t)a[0];
            r[0] = a[1]; r[1] = a[2]; r[2] = a[3]; r[3] = a[4];
        }
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "OffsetRect", [](uint32_t* a, int n) -> uint32_t {
        if (a[0]) {
            int32_t* r = (int32_t*)(uintptr_t)a[0];
            r[0] += (int32_t)a[1]; r[2] += (int32_t)a[1];
            r[1] += (int32_t)a[2]; r[3] += (int32_t)a[2];
        }
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "BeginPaint", [](uint32_t* a, int n) -> uint32_t {
        return 0xDC01; // fake DC
    });

    L.registerApi("coredll.dll", "EndPaint", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "GetWindowDC", [](uint32_t* a, int n) -> uint32_t {
        return 0xDC01;
    });

    L.registerApi("coredll.dll", "ReleaseDC", [](uint32_t* a, int n) -> uint32_t {
        return 1;
    });

    // --- String / Memory ---

    L.registerApi("coredll.dll", "lstrlenW", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        const char16_t* s = (const char16_t*)(uintptr_t)a[0];
        uint32_t len = 0;
        while (s[len]) len++;
        return len;
    });

    L.registerApi("coredll.dll", "lstrcpyW", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        char16_t* d = (char16_t*)(uintptr_t)a[0];
        const char16_t* s = (const char16_t*)(uintptr_t)a[1];
        while (*s) *d++ = *s++;
        *d = 0;
        return a[0];
    });

    L.registerApi("coredll.dll", "lstrcmpW", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        const char16_t* s1 = (const char16_t*)(uintptr_t)a[0];
        const char16_t* s2 = (const char16_t*)(uintptr_t)a[1];
        while (*s1 && *s1 == *s2) { s1++; s2++; }
        return (int32_t)(*s1 - *s2);
    });

    L.registerApi("coredll.dll", "lstrcmpiW", [](uint32_t* a, int n) -> uint32_t {
        return 0; // equal
    });

    L.registerApi("coredll.dll", "LocalAlloc", [](uint32_t* a, int n) -> uint32_t {
        void* p = calloc(1, a[1] ? a[1] : 1);
        return (uint32_t)(uintptr_t)p;
    });

    L.registerApi("coredll.dll", "LocalFree", [](uint32_t* a, int n) -> uint32_t {
        if (a[0]) free((void*)(uintptr_t)a[0]);
        return 0;
    });

    L.registerApi("coredll.dll", "LocalReAlloc", [](uint32_t* a, int n) -> uint32_t {
        void* p = realloc((void*)(uintptr_t)a[0], a[1]);
        return (uint32_t)(uintptr_t)p;
    });

    L.registerApi("coredll.dll", "GetProcessHeap", [](uint32_t* a, int n) -> uint32_t {
        return 0xBEEF0000;
    });

    L.registerApi("coredll.dll", "HeapAlloc", [](uint32_t* a, int n) -> uint32_t {
        void* p = calloc(1, a[2] ? a[2] : 1);
        return (uint32_t)(uintptr_t)p;
    });

    L.registerApi("coredll.dll", "HeapFree", [](uint32_t* a, int n) -> uint32_t {
        if (a[2]) free((void*)(uintptr_t)a[2]);
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "HeapReAlloc", [](uint32_t* a, int n) -> uint32_t {
        void* p = realloc((void*)(uintptr_t)a[2], a[3]);
        return (uint32_t)(uintptr_t)p;
    });

    // --- Socket stubs (WS2.dll) ---

    L.registerApi("ws2.dll", "WSAStartup", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("ws2.dll", "WSACleanup", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("ws2.dll", "socket", [](uint32_t* a, int n) -> uint32_t { return 0xFFFFFFFF; });
    L.registerApi("ws2.dll", "closesocket", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("ws2.dll", "connect", [](uint32_t* a, int n) -> uint32_t { return 0xFFFFFFFF; });
    L.registerApi("ws2.dll", "send", [](uint32_t* a, int n) -> uint32_t { return 0xFFFFFFFF; });
    L.registerApi("ws2.dll", "recv", [](uint32_t* a, int n) -> uint32_t { return 0xFFFFFFFF; });
    L.registerApi("ws2.dll", "bind", [](uint32_t* a, int n) -> uint32_t { return 0xFFFFFFFF; });
    L.registerApi("ws2.dll", "listen", [](uint32_t* a, int n) -> uint32_t { return 0xFFFFFFFF; });
    L.registerApi("ws2.dll", "accept", [](uint32_t* a, int n) -> uint32_t { return 0xFFFFFFFF; });
    L.registerApi("ws2.dll", "select", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("ws2.dll", "gethostbyname", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("ws2.dll", "inet_addr", [](uint32_t* a, int n) -> uint32_t { return 0xFFFFFFFF; });
    L.registerApi("ws2.dll", "htons", [](uint32_t* a, int n) -> uint32_t { return ((a[0]&0xFF)<<8)|((a[0]>>8)&0xFF); });
    L.registerApi("ws2.dll", "ntohs", [](uint32_t* a, int n) -> uint32_t { return ((a[0]&0xFF)<<8)|((a[0]>>8)&0xFF); });
}
