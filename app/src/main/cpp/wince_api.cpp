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

    L.registerApi("coredll.dll", "CreateThread", [](uint32_t* a, int n) -> uint32_t {
        LOGI("CreateThread stub: start=0x%08X", a[2]);
        // TODO: implement actual thread creation with pthread
        return 0x2000;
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

    L.registerApi("coredll.dll", "RegisterClassW", [](uint32_t* a, int n) -> uint32_t {
        return 0xC001;
    });

    L.registerApi("coredll.dll", "CreateWindowExW", [this](uint32_t* a, int n) -> uint32_t {
        LOGI("CreateWindowExW stub");
        return allocHandle();
    });

    L.registerApi("coredll.dll", "ShowWindow", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "UpdateWindow", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "GetMessageW", [](uint32_t* a, int n) -> uint32_t {
        usleep(16000); // ~60fps message loop
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "TranslateMessage", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "DispatchMessageW", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "PostMessageW", [](uint32_t* a, int n) -> uint32_t {
        LOGI("PostMessageW: hwnd=0x%X msg=0x%X", a[0], a[1]);
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "SendMessageW", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "DefWindowProcW", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "SetTimer", [](uint32_t* a, int n) -> uint32_t {
        LOGI("SetTimer: hwnd=0x%X id=%u ms=%u", a[0], a[1], a[2]);
        return a[1];
    });

    L.registerApi("coredll.dll", "KillTimer", [](uint32_t* a, int n) -> uint32_t {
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
}
