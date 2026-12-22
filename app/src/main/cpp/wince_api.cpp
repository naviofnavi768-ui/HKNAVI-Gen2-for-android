#include "wince_api.h"
#include "dynarmic_emu.h"
#include "vfs.h"
#include "gps_bridge.h"
#include "pvrtc.h"
#include <dlfcn.h>
#include <EGL/egl.h>
#include <android/log.h>
#include <unordered_map>
#include <cstring>
#include <ctime>
#include <chrono>
#include <sys/mman.h>
#include <cmath>
#include <cstdlib>
#include <cstdarg>
#include <setjmp.h>
#include <pthread.h>
#include <dirent.h>
#include <sys/stat.h>

#define TAG "WinCEApi"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

// Guest memory access helpers
#define GPTR(addr) (emu_.getMemPtr((uint32_t)(addr)))
#define GU32(addr) (*(uint32_t*)GPTR(addr))
#define GU16(addr) (*(uint16_t*)GPTR(addr))
#define GU8(addr)  (*GPTR(addr))

// FILE* handle table: guest can't hold host FILE* pointers
static std::unordered_map<uint32_t, FILE*> g_file_handles;
static uint32_t g_next_file_handle = 0xF0000001;
static uint32_t wrapFile(FILE* f) {
    if (!f) return 0;
    uint32_t h = g_next_file_handle++;
    g_file_handles[h] = f;
    return h;
}
static FILE* unwrapFile(uint32_t h) {
    auto it = g_file_handles.find(h);
    return it != g_file_handles.end() ? it->second : nullptr;
}
static void closeFileHandle(uint32_t h) {
    g_file_handles.erase(h);
}

WinCEApi::WinCEApi(PELoader& loader, VirtualFS& vfs, GpsBridge& gps, DynarmicEmu& emu)
    : loader_(loader), vfs_(vfs), gps_(gps), emu_(emu), next_handle_(0x1000) {}

HANDLE WinCEApi::allocHandle() {
    return next_handle_++;
}

std::shared_ptr<WinCEApi::SyncObject> WinCEApi::getSyncObject(uint32_t handle) {
    std::lock_guard<std::mutex> lk(sync_map_mutex_);
    auto it = sync_objects_.find(handle);
    if (it != sync_objects_.end()) return it->second;
    return nullptr;
}

void WinCEApi::registerAll() {
    registerKernel();
    registerFile();
    registerGdi();
    registerWindow();
    registerComm();
    registerMisc();
    registerOpenGL();
}

void WinCEApi::registerKernel() {
    auto& L = loader_;

    L.registerApi("coredll.dll", "GetLastError", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "SetLastError", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "GetTickCount", [this](uint32_t* a, int n) -> uint32_t {
        auto now = std::chrono::steady_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch());
        return (uint32_t)ms.count();
    });

    L.registerApi("coredll.dll", "QueryPerformanceCounter", [this](uint32_t* a, int n) -> uint32_t {
        auto now = std::chrono::high_resolution_clock::now();
        auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch());
        if (a[0]) {
            *(int64_t*)GPTR(a[0]) = ns.count();
        }
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "QueryPerformanceFrequency", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0]) {
            *(int64_t*)GPTR(a[0]) = 1000000000LL; // nanoseconds
        }
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "Sleep", [this](uint32_t* a, int n) -> uint32_t {
        runPendingThreads();
        emu_.requestYield();
        if (a[0] > 0) usleep(std::min(a[0], (uint32_t)50) * 1000);
        return 0;
    });

    L.registerApi("coredll.dll", "GetCurrentThreadId", [this](uint32_t* a, int n) -> uint32_t {
        return 1;
    });

    L.registerApi("coredll.dll", "GetCurrentProcessId", [this](uint32_t* a, int n) -> uint32_t {
        return 100;
    });

    L.registerApi("coredll.dll", "CreateThread", [this](uint32_t* a, int n) -> uint32_t {
        uint32_t startAddr = a[2];
        uint32_t param = a[3];
        HANDLE h = allocHandle();
        if (a[5]) *(uint32_t*)GPTR(a[5]) = h;
        LOGI("CreateThread: start=0x%08X param=0x%08X handle=0x%X (queued)", startAddr, param, h);
        pending_threads_.push_back({startAddr, param, h});
        return h;
    });

    L.registerApi("coredll.dll", "CreateEventW", [this](uint32_t* a, int n) -> uint32_t {
        // a[1] = bManualReset, a[2] = bInitialState
        uint32_t handle = allocHandle();
        auto obj = std::make_shared<SyncObject>();
        obj->type = SyncObject::EVENT;
        obj->manual_reset = (a[1] != 0);
        obj->signaled = (a[2] != 0);
        obj->mutex_owned = false;
        obj->owner_tid = 0;
        {
            std::lock_guard<std::mutex> lk(sync_map_mutex_);
            sync_objects_[handle] = obj;
        }
        LOGI("CreateEventW: handle=0x%X manual=%d initial=%d", handle, a[1], a[2]);
        return handle;
    });

    L.registerApi("coredll.dll", "SetEvent", [this](uint32_t* a, int n) -> uint32_t {
        auto obj = getSyncObject(a[0]);
        if (!obj || obj->type != SyncObject::EVENT) return TRUE_VAL;
        {
            std::lock_guard<std::mutex> lk(obj->mtx);
            obj->signaled = true;
        }
        if (obj->manual_reset)
            obj->cv.notify_all();
        else
            obj->cv.notify_one();
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "ResetEvent", [this](uint32_t* a, int n) -> uint32_t {
        auto obj = getSyncObject(a[0]);
        if (!obj || obj->type != SyncObject::EVENT) return TRUE_VAL;
        std::lock_guard<std::mutex> lk(obj->mtx);
        obj->signaled = false;
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "WaitForSingleObject", [this](uint32_t* a, int n) -> uint32_t {
        uint32_t handle = a[0];
        uint32_t timeout_ms = a[1];
        runPendingThreads();
        emu_.requestYield();
        auto obj = getSyncObject(handle);
        if (!obj) return 0;
        if (obj->type == SyncObject::EVENT) {
            std::unique_lock<std::mutex> lk(obj->mtx);
            if (obj->signaled) {
                if (!obj->manual_reset) obj->signaled = false;
                return 0;
            }
            if (!obj->manual_reset) obj->signaled = false;
            return 0;
        } else if (obj->type == SyncObject::MUTEX) {
            std::unique_lock<std::mutex> lk(obj->mtx);
            uint32_t tid = (uint32_t)pthread_self();
            obj->mutex_owned = true;
            obj->owner_tid = tid;
            return 0;
        }
        return 0;
    });

    L.registerApi("coredll.dll", "WaitForMultipleObjects", [this](uint32_t* a, int n) -> uint32_t {
        // Simplified: wait for first object only
        uint32_t count = a[0];
        uint32_t* handles = (uint32_t*)GPTR(a[1]);
        uint32_t waitAll = a[2];
        uint32_t timeout_ms = a[3];
        if (count > 0 && handles) {
            uint32_t args[2] = {handles[0], timeout_ms};
            // Just wait on the first handle for now
            auto obj = getSyncObject(handles[0]);
            if (obj) {
                uint32_t wArgs[2] = {handles[0], timeout_ms};
                // Inline wait logic for first object
                if (obj->type == SyncObject::EVENT) {
                    std::unique_lock<std::mutex> lk(obj->mtx);
                    if (timeout_ms == 0xFFFFFFFF) {
                        bool ok = obj->cv.wait_for(lk, std::chrono::milliseconds(50),
                            [&]{ return obj->signaled; });
                        (void)ok;
                    } else {
                        bool ok = obj->cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                            [&]{ return obj->signaled; });
                        if (!ok) return 0x00000102;
                    }
                    if (!obj->manual_reset) obj->signaled = false;
                }
            }
        }
        return 0;
    });

    L.registerApi("coredll.dll", "CloseHandle", [this](uint32_t* a, int n) -> uint32_t {
        std::lock_guard<std::mutex> lk(sync_map_mutex_);
        sync_objects_.erase(a[0]);
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "CreateMutexW", [this](uint32_t* a, int n) -> uint32_t {
        uint32_t handle = allocHandle();
        auto obj = std::make_shared<SyncObject>();
        obj->type = SyncObject::MUTEX;
        obj->signaled = false;
        obj->manual_reset = false;
        obj->mutex_owned = (a[1] != 0); // bInitialOwner
        obj->owner_tid = obj->mutex_owned ? (uint32_t)pthread_self() : 0;
        {
            std::lock_guard<std::mutex> lk(sync_map_mutex_);
            sync_objects_[handle] = obj;
        }
        return handle;
    });

    L.registerApi("coredll.dll", "ReleaseMutex", [this](uint32_t* a, int n) -> uint32_t {
        auto obj = getSyncObject(a[0]);
        if (!obj || obj->type != SyncObject::MUTEX) return TRUE_VAL;
        {
            std::lock_guard<std::mutex> lk(obj->mtx);
            obj->mutex_owned = false;
            obj->owner_tid = 0;
        }
        obj->cv.notify_one();
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "InitializeCriticalSection", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "EnterCriticalSection", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "LeaveCriticalSection", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "DeleteCriticalSection", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "VirtualAlloc", [this](uint32_t* a, int n) -> uint32_t {
        return emu_.guestAlloc(a[1]);
    });

    L.registerApi("coredll.dll", "VirtualFree", [this](uint32_t* a, int n) -> uint32_t {
        emu_.guestFree(a[0]);
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "LocalAlloc", [this](uint32_t* a, int n) -> uint32_t {
        return emu_.guestAlloc(a[1]);
    });

    L.registerApi("coredll.dll", "LocalFree", [this](uint32_t* a, int n) -> uint32_t {
        emu_.guestFree(a[0]);
        return 0;
    });

    L.registerApi("coredll.dll", "GetModuleHandleW", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0] == 0) return loader_.getImageBase();
        return 0;
    });

    L.registerApi("coredll.dll", "LoadLibraryW", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        const char16_t* wname = (const char16_t*)GPTR(a[0]);
        std::string name;
        while (*wname && *wname < 128) { name += (char)*wname; wname++; }
        LOGI("LoadLibraryW: %s", name.c_str());

        std::string path = vfs_.resolve(name);
        if (loader_.loadDll(path, name)) {
            return loader_.getImageBase(); // return main module base as handle
        }
        return 0;
    });

    L.registerApi("coredll.dll", "GetProcAddressW", [this](uint32_t* a, int n) -> uint32_t {
        LOGI("GetProcAddressW stub: module=0x%08X", a[0]);
        return 0;
    });

    L.registerApi("coredll.dll", "FreeLibrary", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "GetSystemInfo", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0]) {
            memset((void*)GPTR(a[0]), 0, 36);
            // wProcessorArchitecture = ARM (5)
            *(uint16_t*)GPTR(a[0]) = 5;
            // dwPageSize = 4096
            *(uint32_t*)GPTR(a[0] + 4) = 4096;
        }
        return 0;
    });

    L.registerApi("coredll.dll", "GetVersionExW", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0]) {
            // WinCE 6.0
            *(uint32_t*)GPTR(a[0] + 4) = 6; // dwMajorVersion
            *(uint32_t*)GPTR(a[0] + 8) = 0; // dwMinorVersion
            *(uint32_t*)GPTR(a[0] + 16) = 3; // VER_PLATFORM_WIN32_CE
        }
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "OutputDebugStringW", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0]) {
            const char16_t* ws = (const char16_t*)GPTR(a[0]);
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
        const char16_t* wpath = (const char16_t*)GPTR(a[0]);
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
            uint32_t read = gps_.read((uint8_t*)GPTR(a[1]), a[2]);
            if (a[3]) *(uint32_t*)GPTR(a[3]) = read;
            return read > 0 ? TRUE_VAL : FALSE_VAL;
        }

        int fd = (int)(h - 0x3000);
        ssize_t r = ::read(fd, (void*)GPTR(a[1]), a[2]);
        if (a[3]) *(uint32_t*)GPTR(a[3]) = (r > 0) ? r : 0;
        return r >= 0 ? TRUE_VAL : FALSE_VAL;
    });

    L.registerApi("coredll.dll", "WriteFile", [this](uint32_t* a, int n) -> uint32_t {
        HANDLE h = a[0];
        if (gps_.isGpsHandle(h)) {
            if (a[3]) *(uint32_t*)GPTR(a[3]) = a[2];
            return TRUE_VAL;
        }

        int fd = (int)(h - 0x3000);
        ssize_t w = ::write(fd, (void*)GPTR(a[1]), a[2]);
        if (a[3]) *(uint32_t*)GPTR(a[3]) = (w > 0) ? w : 0;
        return w >= 0 ? TRUE_VAL : FALSE_VAL;
    });

    L.registerApi("coredll.dll", "SetFilePointer", [this](uint32_t* a, int n) -> uint32_t {
        int fd = (int)(a[0] - 0x3000);
        off_t pos = lseek(fd, (int32_t)a[1], a[3]);
        return (uint32_t)pos;
    });

    L.registerApi("coredll.dll", "GetFileSize", [this](uint32_t* a, int n) -> uint32_t {
        int fd = (int)(a[0] - 0x3000);
        off_t cur = lseek(fd, 0, SEEK_CUR);
        off_t size = lseek(fd, 0, SEEK_END);
        lseek(fd, cur, SEEK_SET);
        return (uint32_t)size;
    });

    L.registerApi("coredll.dll", "FindFirstFileW", [this](uint32_t* a, int n) -> uint32_t {
        // a[0]=lpFileName (wide), a[1]=lpFindFileData
        if (!a[0] || !a[1]) return INVALID_HANDLE_VALUE;
        const char16_t* wpath = (const char16_t*)GPTR(a[0]);
        std::string pattern;
        for (const char16_t* p = wpath; *p; p++) pattern += (char)(*p & 0x7F);

        // Resolve the directory part and extract the wildcard pattern
        std::string dir_part, file_pattern;
        size_t last_sep = pattern.find_last_of("\\/");
        if (last_sep != std::string::npos) {
            dir_part = pattern.substr(0, last_sep);
            file_pattern = pattern.substr(last_sep + 1);
        } else {
            dir_part = ".";
            file_pattern = pattern;
        }
        std::string real_dir = vfs_.resolve(dir_part);
        LOGI("FindFirstFileW: '%s' → dir='%s' pattern='%s'", pattern.c_str(), real_dir.c_str(), file_pattern.c_str());

        DIR* dp = opendir(real_dir.c_str());
        if (!dp) {
            LOGI("FindFirstFileW: opendir failed for '%s'", real_dir.c_str());
            return INVALID_HANDLE_VALUE;
        }

        // Collect matching entries
        auto ctx = std::make_shared<FindContext>();
        ctx->dir_path = real_dir;
        ctx->index = 0;
        struct dirent* ent;
        while ((ent = readdir(dp)) != nullptr) {
            std::string name = ent->d_name;
            if (name == "." || name == "..") continue;
            // Simple wildcard matching: *.ext or *.*
            bool match = false;
            if (file_pattern == "*.*" || file_pattern == "*") {
                match = true;
            } else if (file_pattern.length() > 1 && file_pattern[0] == '*' && file_pattern[1] == '.') {
                std::string ext = file_pattern.substr(1); // ".ext"
                std::string name_lower = name;
                std::string ext_lower = ext;
                std::transform(name_lower.begin(), name_lower.end(), name_lower.begin(), ::tolower);
                std::transform(ext_lower.begin(), ext_lower.end(), ext_lower.begin(), ::tolower);
                if (name_lower.length() >= ext_lower.length() &&
                    name_lower.substr(name_lower.length() - ext_lower.length()) == ext_lower) {
                    match = true;
                }
            } else {
                // Exact match (case-insensitive)
                std::string name_lower = name, pat_lower = file_pattern;
                std::transform(name_lower.begin(), name_lower.end(), name_lower.begin(), ::tolower);
                std::transform(pat_lower.begin(), pat_lower.end(), pat_lower.begin(), ::tolower);
                match = (name_lower == pat_lower);
            }
            if (match) ctx->entries.push_back(name);
        }
        closedir(dp);

        if (ctx->entries.empty()) {
            LOGI("FindFirstFileW: no matches");
            return INVALID_HANDLE_VALUE;
        }

        LOGI("FindFirstFileW: %zu matches", ctx->entries.size());

        // Fill WIN32_FIND_DATAW at a[1]
        // Layout: DWORD attrs(+0), FILETIME x3(+4,+12,+20), DWORD sizeHi(+28), DWORD sizeLo(+32), DWORD oid(+36), WCHAR name[260](+40)
        uint8_t* fd = (uint8_t*)GPTR(a[1]);
        memset(fd, 0, 560);
        const std::string& first = ctx->entries[0];
        // Get file attributes
        std::string full = real_dir + "/" + first;
        struct stat st;
        if (stat(full.c_str(), &st) == 0) {
            *(uint32_t*)(fd + 0) = S_ISDIR(st.st_mode) ? 0x10 : 0x80;
            *(uint32_t*)(fd + 32) = (uint32_t)(st.st_size & 0xFFFFFFFF);
            *(uint32_t*)(fd + 28) = (uint32_t)(st.st_size >> 32);
        } else {
            *(uint32_t*)(fd + 0) = 0x80; // FILE_ATTRIBUTE_NORMAL
        }
        // Write filename as wide chars at offset 40
        char16_t* wname = (char16_t*)(fd + 40);
        for (size_t i = 0; i < first.length() && i < 259; i++) wname[i] = (char16_t)(unsigned char)first[i];
        ctx->index = 1;

        uint32_t handle = allocHandle();
        {
            std::lock_guard<std::mutex> lock(find_mutex_);
            find_handles_[handle] = ctx;
        }
        return handle;
    });

    L.registerApi("coredll.dll", "GetFileAttributesW", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return INVALID_HANDLE_VALUE;
        const char16_t* wpath = (const char16_t*)GPTR(a[0]);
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

    L.registerApi("coredll.dll", "ReleaseDC", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "CreateCompatibleDC", [this](uint32_t* a, int n) -> uint32_t {
        return allocHandle();
    });

    L.registerApi("coredll.dll", "DeleteDC", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "BitBlt", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "SelectObject", [this](uint32_t* a, int n) -> uint32_t {
        return a[1];
    });

    L.registerApi("coredll.dll", "GetSystemMetrics", [this](uint32_t* a, int n) -> uint32_t {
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
        uint32_t* wc = (uint32_t*)GPTR(a[0]);
        uint32_t wndproc = wc[1]; // lpfnWndProc at offset 4
        uint32_t classNamePtr = wc[9]; // lpszClassName at offset 36
        std::string clsName;
        if (classNamePtr) {
            const char16_t* wn = (const char16_t*)GPTR(classNamePtr);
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
                const char16_t* wn = (const char16_t*)GPTR(a[1]);
                clsName.clear();
                for (const char16_t* p = wn; *p; p++) clsName += (char)(*p & 0x7F);
            }
        }
        auto it = wndclass_procs_.find(clsName);
        if (it != wndclass_procs_.end()) {
            hwnd_procs_[hwnd] = it->second;
            LOGI("CreateWindowExW: hwnd=0x%X class='%s' wndproc=0x%08X", hwnd, clsName.c_str(), it->second);
            // Queue WM_CREATE as message — dispatched by message loop via DispatchMessageW
            {
                std::lock_guard<std::mutex> lock(msg_mutex_);
                msg_queue_.push_back({hwnd, 0x0001/*WM_CREATE*/, 0, 0});
            }
        } else {
            LOGI("CreateWindowExW: hwnd=0x%X class='%s' (no wndproc found)", hwnd, clsName.c_str());
        }
        if (main_hwnd_ == 0) main_hwnd_ = hwnd;
        return hwnd;
    });

    L.registerApi("coredll.dll", "ShowWindow", [this](uint32_t* a, int n) -> uint32_t {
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
        static int gm_count = 0;
        gm_count++;
        if (gm_count <= 5) LOGI("GetMessageW called (#%d), queue size=%zu", gm_count, msg_queue_.size());
        runPendingThreads();
        if (quit_posted_.load()) return 0; // WM_QUIT

        uint32_t* msg = (uint32_t*)GPTR(a[0]);
        if (!msg) { usleep(16000); return TRUE_VAL; }

        // Check for queued messages
        {
            std::lock_guard<std::mutex> lock(msg_mutex_);
            if (!msg_queue_.empty()) {
                auto& m = msg_queue_.front();
                LOGI("GetMessageW: dequeue hwnd=0x%X msg=0x%X", m.hwnd, m.message);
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
        uint32_t* msg = (uint32_t*)GPTR(a[0]);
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

    L.registerApi("coredll.dll", "TranslateMessage", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    // DispatchMessageW: queue WndProc call (Dynarmic Jit is not reentrant)
    L.registerApi("coredll.dll", "DispatchMessageW", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        uint32_t* msg = (uint32_t*)GPTR(a[0]);
        uint32_t hwnd = msg[0];
        uint32_t message = msg[1];
        uint32_t wParam = msg[2];
        uint32_t lParam = msg[3];

        auto it = hwnd_procs_.find(hwnd);
        if (it != hwnd_procs_.end() && it->second) {
            LOGI("DispatchMessageW: hwnd=0x%X msg=0x%X wndproc=0x%08X", hwnd, message, it->second);
            emu_.requestGuestCall(it->second, hwnd, message, wParam, lParam);
        } else {
            LOGI("DispatchMessageW: hwnd=0x%X msg=0x%X (no wndproc)", hwnd, message);
        }
        return 0;
    });

    L.registerApi("coredll.dll", "PostMessageW", [this](uint32_t* a, int n) -> uint32_t {
        std::lock_guard<std::mutex> lock(msg_mutex_);
        msg_queue_.push_back({a[0], a[1], a[2], a[3]});
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "SendMessageW", [this](uint32_t* a, int n) -> uint32_t {
        // Queue the message instead of calling WndProc directly (Dynarmic Jit is not reentrant)
        auto it = hwnd_procs_.find(a[0]);
        if (it != hwnd_procs_.end() && it->second) {
            std::lock_guard<std::mutex> lock(msg_mutex_);
            msg_queue_.push_back({a[0], a[1], a[2], a[3]});
        }
        return 0;
    });

    L.registerApi("coredll.dll", "DefWindowProcW", [this](uint32_t* a, int n) -> uint32_t {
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

    L.registerApi("coredll.dll", "SetCommState", [this](uint32_t* a, int n) -> uint32_t {
        LOGI("SetCommState: handle=0x%X (GPS serial config)", a[0]);
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "GetCommState", [this](uint32_t* a, int n) -> uint32_t {
        if (a[1]) {
            // DCB struct: set baud rate 4800 (Trimble Bison default)
            *(uint32_t*)GPTR(a[1] + 4) = 4800;
        }
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "SetCommTimeouts", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "EscapeCommFunction", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "PurgeComm", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });
}

void WinCEApi::registerMisc() {
    auto& L = loader_;

    L.registerApi("coredll.dll", "MultiByteToWideChar", [this](uint32_t* a, int n) -> uint32_t {
        const char* src = (const char*)GPTR(a[2]);
        char16_t* dst = (char16_t*)GPTR(a[4]);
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

    L.registerApi("coredll.dll", "WideCharToMultiByte", [this](uint32_t* a, int n) -> uint32_t {
        const char16_t* src = (const char16_t*)GPTR(a[2]);
        char* dst = (char*)GPTR(a[4]);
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

    L.registerApi("coredll.dll", "GetSystemTime", [this](uint32_t* a, int n) -> uint32_t {
        time_t t = time(nullptr);
        struct tm* tm = gmtime(&t);
        if (a[0] && tm) {
            uint16_t* st = (uint16_t*)GPTR(a[0]);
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

    L.registerApi("coredll.dll", "GetLocalTime", [this](uint32_t* a, int n) -> uint32_t {
        time_t t = time(nullptr);
        struct tm* tm = localtime(&t);
        if (a[0] && tm) {
            uint16_t* st = (uint16_t*)GPTR(a[0]);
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
    L.registerApi("coredll.dll", "RegOpenKeyExW", [this](uint32_t* a, int n) -> uint32_t {
        // a[0]=hKey, a[1]=lpSubKey, a[2]=ulOptions, a[3]=samDesired, a[4]=phkResult
        std::string subkey;
        if (a[1]) {
            const char16_t* w = (const char16_t*)GPTR(a[1]);
            for (const char16_t* p = w; *p; p++) subkey += (char)(*p & 0x7F);
        }
        uint32_t handle = allocHandle();
        if (a[4]) *(uint32_t*)GPTR(a[4]) = handle;
        static int reg_log_count = 0;
        if (++reg_log_count <= 50) LOGI("RegOpenKeyExW: '%s' → handle=0x%X", subkey.c_str(), handle);
        return 0; // ERROR_SUCCESS
    });

    L.registerApi("coredll.dll", "RegQueryValueExW", [this](uint32_t* a, int n) -> uint32_t {
        // a[0]=hKey, a[1]=lpValueName, a[2]=reserved, a[3]=lpType, a[4]=lpData, a[5]=lpcbData
        std::string valname;
        if (a[1]) {
            const char16_t* w = (const char16_t*)GPTR(a[1]);
            for (const char16_t* p = w; *p; p++) valname += (char)(*p & 0x7F);
        }
        static int rq_log_count = 0;
        if (++rq_log_count <= 50) LOGI("RegQueryValueExW: name='%s'", valname.c_str());
        return 2; // ERROR_FILE_NOT_FOUND - value not found but key opened OK
    });

    L.registerApi("coredll.dll", "RegCloseKey", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "RegSetValueExW", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "RegCreateKeyExW", [this](uint32_t* a, int n) -> uint32_t {
        // a[0]=hKey, a[1]=lpSubKey ... a[8]=phkResult, a[9]=lpdwDisposition
        uint32_t handle = allocHandle();
        if (n > 8 && a[8]) *(uint32_t*)GPTR(a[8]) = handle;
        if (n > 9 && a[9]) *(uint32_t*)GPTR(a[9]) = 1; // REG_CREATED_NEW_KEY
        return 0;
    });

    // --- Additional kernel APIs ---

    L.registerApi("coredll.dll", "wsprintfW", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        char16_t* dst = (char16_t*)GPTR(a[0]);
        const char16_t* fmt = (const char16_t*)GPTR(a[1]);
        int di = 0, ai = 2;
        for (int fi = 0; fmt[fi] && di < 1023; fi++) {
            if (fmt[fi] != '%') { dst[di++] = fmt[fi]; continue; }
            fi++;
            // skip flags/width/precision
            while (fmt[fi] == '-' || fmt[fi] == '+' || fmt[fi] == ' ' || fmt[fi] == '0' || fmt[fi] == '#') fi++;
            while (fmt[fi] >= '0' && fmt[fi] <= '9') fi++;
            if (fmt[fi] == '.') { fi++; while (fmt[fi] >= '0' && fmt[fi] <= '9') fi++; }
            // length prefix
            bool is_long = false;
            if (fmt[fi] == 'l') { is_long = true; fi++; }
            char spec = (char)(fmt[fi] & 0x7F);
            if (spec == 'd' || spec == 'i' || spec == 'u' || spec == 'x' || spec == 'X') {
                char tmp[32]; int val = (int)a[ai++];
                if (spec == 'x') snprintf(tmp, sizeof(tmp), "%x", (unsigned)val);
                else if (spec == 'X') snprintf(tmp, sizeof(tmp), "%X", (unsigned)val);
                else if (spec == 'u') snprintf(tmp, sizeof(tmp), "%u", (unsigned)val);
                else snprintf(tmp, sizeof(tmp), "%d", val);
                for (int k = 0; tmp[k] && di < 1023; k++) dst[di++] = tmp[k];
            } else if (spec == 's') {
                if (is_long || spec == 'S') {
                    const char16_t* ws = (const char16_t*)GPTR(a[ai++]);
                    if (ws) for (int k = 0; ws[k] && di < 1023; k++) dst[di++] = ws[k];
                } else {
                    const char* s = (const char*)GPTR(a[ai++]);
                    if (s) for (int k = 0; s[k] && di < 1023; k++) dst[di++] = (char16_t)s[k];
                }
            } else if (spec == 'S') {
                // %S in WinCE wsprintfW = narrow string
                const char* s = (const char*)GPTR(a[ai++]);
                if (s) for (int k = 0; s[k] && di < 1023; k++) dst[di++] = (char16_t)s[k];
            } else if (spec == 'c') {
                dst[di++] = (char16_t)(a[ai++] & 0xFFFF);
            } else if (spec == '%') {
                dst[di++] = '%';
            } else {
                dst[di++] = '%'; dst[di++] = fmt[fi]; ai++;
            }
        }
        dst[di] = 0;
        return di;
    });

    L.registerApi("coredll.dll", "wvsprintfW", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0]) *(uint16_t*)GPTR(a[0]) = 0;
        return 0;
    });

    L.registerApi("coredll.dll", "SetThreadPriority", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "GetThreadPriority", [this](uint32_t* a, int n) -> uint32_t {
        return 0; // THREAD_PRIORITY_NORMAL
    });

    L.registerApi("coredll.dll", "CeSetThreadPriority", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "CeGetThreadPriority", [this](uint32_t* a, int n) -> uint32_t {
        return 251;
    });

    L.registerApi("coredll.dll", "CreateProcessW", [this](uint32_t* a, int n) -> uint32_t {
        LOGW("CreateProcessW called - stubbed");
        return 0; // fail
    });

    L.registerApi("coredll.dll", "DeviceIoControl", [this](uint32_t* a, int n) -> uint32_t {
        LOGW("DeviceIoControl code=0x%X", a[1]);
        return 0;
    });

    L.registerApi("coredll.dll", "DeleteFileW", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        const char16_t* wpath = (const char16_t*)GPTR(a[0]);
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

    L.registerApi("coredll.dll", "RemoveDirectoryW", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "GetModuleHandleW", [this](uint32_t* a, int n) -> uint32_t {
        return loader_.getImageBase();
    });

    L.registerApi("coredll.dll", "GetModuleFileNameW", [this](uint32_t* a, int n) -> uint32_t {
        if (a[1] && a[2] > 0) {
            const char16_t path[] = u"\\DiskA\\Application\\Navi\\HGdNavi.exe";
            uint32_t len = sizeof(path) / 2;
            if (len > a[2]) len = a[2];
            memcpy((void*)GPTR(a[1]), path, len * 2);
            return len - 1;
        }
        return 0;
    });

    L.registerApi("coredll.dll", "LoadLibraryW", [this](uint32_t* a, int n) -> uint32_t {
        LOGW("LoadLibraryW - stubbed");
        return 0;
    });

    L.registerApi("coredll.dll", "FreeLibrary", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "GetProcAddressW", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "GetCommandLineW", [this](uint32_t* a, int n) -> uint32_t {
        static uint32_t cmd_addr = 0;
        if (!cmd_addr) {
            cmd_addr = emu_.guestAlloc(4);
            emu_.write16(cmd_addr, 0); // empty wstring
        }
        return cmd_addr;
    });

    L.registerApi("coredll.dll", "GetSystemPowerStatusEx2", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0] && a[1] >= 4) memset((void*)GPTR(a[0]), 0, a[1]);
        return a[1];
    });

    L.registerApi("coredll.dll", "SystemParametersInfoW", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "KernelIoControl", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    // --- GDI APIs ---

    L.registerApi("coredll.dll", "CreateDCW", [this](uint32_t* a, int n) -> uint32_t {
        return allocHandle();
    });

    L.registerApi("coredll.dll", "CreateCompatibleDC", [this](uint32_t* a, int n) -> uint32_t {
        return allocHandle();
    });

    L.registerApi("coredll.dll", "DeleteDC", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "CreateCompatibleBitmap", [this](uint32_t* a, int n) -> uint32_t {
        return allocHandle();
    });

    L.registerApi("coredll.dll", "CreateDIBSection", [this](uint32_t* a, int n) -> uint32_t {
        // a[0]=hdc, a[1]=pbmi, a[2]=usage, a[3]=ppvBits, a[4]=hSection, a[5]=offset
        uint32_t w = 800, h = 480;
        if (a[1]) {
            uint32_t* bmi = (uint32_t*)GPTR(a[1]);
            w = bmi[1]; h = bmi[2];
            if ((int32_t)h < 0) h = -(int32_t)h;
        }
        uint32_t sz = w * h * 4;
        uint32_t bits_addr = emu_.guestAlloc(sz);
        if (a[3]) *(uint32_t*)GPTR(a[3]) = bits_addr;
        LOGI("CreateDIBSection %ux%u → bits=%08x", w, h, bits_addr);
        return allocHandle();
    });

    L.registerApi("coredll.dll", "SelectObject", [this](uint32_t* a, int n) -> uint32_t {
        return a[1]; // return previous (fake)
    });

    L.registerApi("coredll.dll", "DeleteObject", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "GetStockObject", [this](uint32_t* a, int n) -> uint32_t {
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

    L.registerApi("coredll.dll", "SetBkMode", [this](uint32_t* a, int n) -> uint32_t {
        return 1; // previous mode
    });

    L.registerApi("coredll.dll", "SetBkColor", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "SetTextColor", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "GetTextExtentExPointW", [this](uint32_t* a, int n) -> uint32_t {
        // a[4]=lpSize (POINT: cx, cy)
        if (a[4]) {
            uint32_t* sz = (uint32_t*)GPTR(a[4]);
            sz[0] = a[2] * 8; // cx rough estimate
            sz[1] = 16;       // cy
        }
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "GetObjectW", [this](uint32_t* a, int n) -> uint32_t {
        if (a[2] && a[1] > 0) memset((void*)GPTR(a[2]), 0, a[1]);
        return a[1];
    });

    L.registerApi("coredll.dll", "Rectangle", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "Ellipse", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "Polyline", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "Polygon", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "MoveToEx", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "LineTo", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "FillRect", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "DrawTextW", [this](uint32_t* a, int n) -> uint32_t {
        return 16; // height
    });

    L.registerApi("coredll.dll", "ExtTextOutW", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "SetPixel", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "GetPixel", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "StretchBlt", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "AlphaBlend", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "TransparentImage", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "SetDIBitsToDevice", [this](uint32_t* a, int n) -> uint32_t {
        return 1;
    });

    L.registerApi("coredll.dll", "GetDeviceCaps", [this](uint32_t* a, int n) -> uint32_t {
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

    L.registerApi("coredll.dll", "SetStretchBltMode", [this](uint32_t* a, int n) -> uint32_t {
        return 1;
    });

    L.registerApi("coredll.dll", "SetROP2", [this](uint32_t* a, int n) -> uint32_t {
        return 1;
    });

    L.registerApi("coredll.dll", "GetClipBox", [this](uint32_t* a, int n) -> uint32_t {
        if (a[1]) {
            uint32_t* r = (uint32_t*)GPTR(a[1]);
            r[0] = 0; r[1] = 0; r[2] = 800; r[3] = 480;
        }
        return 1; // SIMPLEREGION
    });

    L.registerApi("coredll.dll", "CreateRectRgnIndirect", [this](uint32_t* a, int n) -> uint32_t {
        return allocHandle();
    });

    L.registerApi("coredll.dll", "SelectClipRgn", [this](uint32_t* a, int n) -> uint32_t {
        return 1;
    });

    L.registerApi("coredll.dll", "SetViewportOrgEx", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "LoadImageW", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "LoadBitmapW", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "LoadIconW", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "LoadCursorW", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    // --- Window APIs ---

    L.registerApi("coredll.dll", "FindWindowW", [this](uint32_t* a, int n) -> uint32_t {
        return 0; // not found
    });

    L.registerApi("coredll.dll", "SetWindowPos", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "MoveWindow", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "InvalidateRect", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "GetWindowRect", [this](uint32_t* a, int n) -> uint32_t {
        if (a[1]) {
            uint32_t* r = (uint32_t*)GPTR(a[1]);
            r[0] = 0; r[1] = 0; r[2] = 800; r[3] = 480;
        }
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "GetClientRect", [this](uint32_t* a, int n) -> uint32_t {
        if (a[1]) {
            uint32_t* r = (uint32_t*)GPTR(a[1]);
            r[0] = 0; r[1] = 0; r[2] = 800; r[3] = 480;
        }
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "SetCapture", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "ReleaseCapture", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "SetForegroundWindow", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "SetFocus", [this](uint32_t* a, int n) -> uint32_t {
        return a[0];
    });

    L.registerApi("coredll.dll", "GetFocus", [this](uint32_t* a, int n) -> uint32_t {
        return 0x100;
    });

    L.registerApi("coredll.dll", "SetWindowLongW", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "GetWindowLongW", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "IsWindow", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "IsWindowVisible", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "EnableWindow", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "DestroyWindow", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "PtInRect", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        int32_t* r = (int32_t*)GPTR(a[0]);
        int32_t x = (int32_t)a[1], y = (int32_t)a[2];
        return (x >= r[0] && x < r[2] && y >= r[1] && y < r[3]) ? TRUE_VAL : 0;
    });

    L.registerApi("coredll.dll", "ScreenToClient", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "ClientToScreen", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "SetRect", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0]) {
            int32_t* r = (int32_t*)GPTR(a[0]);
            r[0] = a[1]; r[1] = a[2]; r[2] = a[3]; r[3] = a[4];
        }
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "OffsetRect", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0]) {
            int32_t* r = (int32_t*)GPTR(a[0]);
            r[0] += (int32_t)a[1]; r[2] += (int32_t)a[1];
            r[1] += (int32_t)a[2]; r[3] += (int32_t)a[2];
        }
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "BeginPaint", [this](uint32_t* a, int n) -> uint32_t {
        return 0xDC01; // fake DC
    });

    L.registerApi("coredll.dll", "EndPaint", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "GetWindowDC", [this](uint32_t* a, int n) -> uint32_t {
        return 0xDC01;
    });

    L.registerApi("coredll.dll", "ReleaseDC", [this](uint32_t* a, int n) -> uint32_t {
        return 1;
    });

    // --- String / Memory ---

    L.registerApi("coredll.dll", "lstrlenW", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        const char16_t* s = (const char16_t*)GPTR(a[0]);
        uint32_t len = 0;
        while (s[len]) len++;
        return len;
    });

    L.registerApi("coredll.dll", "lstrcpyW", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        char16_t* d = (char16_t*)GPTR(a[0]);
        const char16_t* s = (const char16_t*)GPTR(a[1]);
        while (*s) *d++ = *s++;
        *d = 0;
        return a[0];
    });

    L.registerApi("coredll.dll", "lstrcmpW", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        const char16_t* s1 = (const char16_t*)GPTR(a[0]);
        const char16_t* s2 = (const char16_t*)GPTR(a[1]);
        while (*s1 && *s1 == *s2) { s1++; s2++; }
        return (int32_t)(*s1 - *s2);
    });

    L.registerApi("coredll.dll", "lstrcmpiW", [this](uint32_t* a, int n) -> uint32_t {
        return 0; // equal
    });

    L.registerApi("coredll.dll", "LocalAlloc", [this](uint32_t* a, int n) -> uint32_t {
        return emu_.guestAlloc(a[1] ? a[1] : 1);
    });

    L.registerApi("coredll.dll", "LocalFree", [this](uint32_t* a, int n) -> uint32_t {
        emu_.guestFree(a[0]);
        return 0;
    });

    L.registerApi("coredll.dll", "LocalReAlloc", [this](uint32_t* a, int n) -> uint32_t {
        // bump allocator: allocate new, copy old data
        uint32_t newAddr = emu_.guestAlloc(a[1]);
        if (newAddr && a[0]) {
            uint8_t* src = GPTR(a[0]);
            uint8_t* dst = GPTR(newAddr);
            if (src && dst) memcpy(dst, src, a[1]); // best-effort copy
        }
        return newAddr;
    });

    L.registerApi("coredll.dll", "GetProcessHeap", [this](uint32_t* a, int n) -> uint32_t {
        return 0xBEEF0000;
    });

    L.registerApi("coredll.dll", "HeapAlloc", [this](uint32_t* a, int n) -> uint32_t {
        return emu_.guestAlloc(a[2] ? a[2] : 1);
    });

    L.registerApi("coredll.dll", "HeapFree", [this](uint32_t* a, int n) -> uint32_t {
        emu_.guestFree(a[2]);
        return TRUE_VAL;
    });

    L.registerApi("coredll.dll", "HeapReAlloc", [this](uint32_t* a, int n) -> uint32_t {
        uint32_t newAddr = emu_.guestAlloc(a[3]);
        if (newAddr && a[2]) {
            uint8_t* src = GPTR(a[2]);
            uint8_t* dst = GPTR(newAddr);
            if (src && dst) memcpy(dst, src, a[3]);
        }
        return newAddr;
    });

    // --- Socket stubs (WS2.dll) ---

    L.registerApi("ws2.dll", "WSAStartup", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("ws2.dll", "WSACleanup", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("ws2.dll", "socket", [this](uint32_t* a, int n) -> uint32_t { return 0xFFFFFFFF; });
    L.registerApi("ws2.dll", "closesocket", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("ws2.dll", "connect", [this](uint32_t* a, int n) -> uint32_t { return 0xFFFFFFFF; });
    L.registerApi("ws2.dll", "send", [this](uint32_t* a, int n) -> uint32_t { return 0xFFFFFFFF; });
    L.registerApi("ws2.dll", "recv", [this](uint32_t* a, int n) -> uint32_t { return 0xFFFFFFFF; });
    L.registerApi("ws2.dll", "bind", [this](uint32_t* a, int n) -> uint32_t { return 0xFFFFFFFF; });
    L.registerApi("ws2.dll", "listen", [this](uint32_t* a, int n) -> uint32_t { return 0xFFFFFFFF; });
    L.registerApi("ws2.dll", "accept", [this](uint32_t* a, int n) -> uint32_t { return 0xFFFFFFFF; });
    L.registerApi("ws2.dll", "select", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("ws2.dll", "gethostbyname", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("ws2.dll", "inet_addr", [this](uint32_t* a, int n) -> uint32_t { return 0xFFFFFFFF; });
    L.registerApi("ws2.dll", "htons", [this](uint32_t* a, int n) -> uint32_t { return ((a[0]&0xFF)<<8)|((a[0]>>8)&0xFF); });
    L.registerApi("ws2.dll", "ntohs", [this](uint32_t* a, int n) -> uint32_t { return ((a[0]&0xFF)<<8)|((a[0]>>8)&0xFF); });

    // --- C Runtime Library functions (imported by name from COREDLL.dll) ---

    L.registerApi("coredll.dll", "malloc", [this](uint32_t* a, int n) -> uint32_t {
        return emu_.guestAlloc(a[0]);
    });
    L.registerApi("coredll.dll", "free", [this](uint32_t* a, int n) -> uint32_t {
        emu_.guestFree(a[0]);
        return 0;
    });
    L.registerApi("coredll.dll", "realloc", [this](uint32_t* a, int n) -> uint32_t {
        uint32_t newAddr = emu_.guestAlloc(a[1]);
        if (newAddr && a[0]) {
            uint8_t* src = GPTR(a[0]);
            uint8_t* dst = GPTR(newAddr);
            if (src && dst) memcpy(dst, src, a[1]);
        }
        return newAddr;
    });
    L.registerApi("coredll.dll", "calloc", [this](uint32_t* a, int n) -> uint32_t {
        return emu_.guestAlloc(a[0] * a[1]);
    });
    // operator new (??2@YAPAXI@Z)
    L.registerApi("coredll.dll", "??2@YAPAXI@Z", [this](uint32_t* a, int n) -> uint32_t {
        return emu_.guestAlloc(a[0]);
    });
    // operator delete (??3@YAXPAX@Z)
    L.registerApi("coredll.dll", "??3@YAXPAX@Z", [this](uint32_t* a, int n) -> uint32_t {
        emu_.guestFree(a[0]);
        return 0;
    });
    L.registerApi("coredll.dll", "memcpy", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0] && a[1]) memcpy((void*)GPTR(a[0]), (void*)GPTR(a[1]), a[2]);
        return a[0];
    });
    L.registerApi("coredll.dll", "memset", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0]) memset((void*)GPTR(a[0]), a[1], a[2]);
        return a[0];
    });
    L.registerApi("coredll.dll", "memmove", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0] && a[1]) memmove((void*)GPTR(a[0]), (void*)GPTR(a[1]), a[2]);
        return a[0];
    });
    L.registerApi("coredll.dll", "memcmp", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        return (uint32_t)memcmp((void*)GPTR(a[0]), (void*)GPTR(a[1]), a[2]);
    });
    L.registerApi("coredll.dll", "strlen", [this](uint32_t* a, int n) -> uint32_t {
        return a[0] ? (uint32_t)strlen((const char*)GPTR(a[0])) : 0;
    });
    L.registerApi("coredll.dll", "strcpy", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0] && a[1]) strcpy((char*)GPTR(a[0]), (const char*)GPTR(a[1]));
        return a[0];
    });
    L.registerApi("coredll.dll", "strncpy", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0] && a[1]) strncpy((char*)GPTR(a[0]), (const char*)GPTR(a[1]), a[2]);
        return a[0];
    });
    L.registerApi("coredll.dll", "strcat", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0] && a[1]) strcat((char*)GPTR(a[0]), (const char*)GPTR(a[1]));
        return a[0];
    });
    L.registerApi("coredll.dll", "strcmp", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        return (uint32_t)strcmp((const char*)GPTR(a[0]), (const char*)GPTR(a[1]));
    });
    L.registerApi("coredll.dll", "strncmp", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        return (uint32_t)strncmp((const char*)GPTR(a[0]), (const char*)GPTR(a[1]), a[2]);
    });
    L.registerApi("coredll.dll", "strchr", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        const char* r = strchr((const char*)GPTR(a[0]), a[1]);
        return r ? emu_.hostToGuest(r) : 0;
    });
    L.registerApi("coredll.dll", "strrchr", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        const char* r = strrchr((const char*)GPTR(a[0]), a[1]);
        return r ? emu_.hostToGuest(r) : 0;
    });
    L.registerApi("coredll.dll", "strstr", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        const char* r = strstr((const char*)GPTR(a[0]), (const char*)GPTR(a[1]));
        return r ? emu_.hostToGuest(r) : 0;
    });
    L.registerApi("coredll.dll", "strtok", [this](uint32_t* a, int n) -> uint32_t {
        char* r = strtok((char*)GPTR(a[0]), (const char*)GPTR(a[1]));
        return r ? emu_.hostToGuest(r) : 0;
    });
    L.registerApi("coredll.dll", "strtol", [this](uint32_t* a, int n) -> uint32_t {
        char* endptr = nullptr;
        uint32_t result = (uint32_t)strtol((const char*)GPTR(a[0]), a[1] ? &endptr : nullptr, a[2]);
        if (a[1] && endptr) {
            *(uint32_t*)GPTR(a[1]) = emu_.hostToGuest(endptr);
        }
        return result;
    });
    L.registerApi("coredll.dll", "atoi", [this](uint32_t* a, int n) -> uint32_t {
        return a[0] ? (uint32_t)atoi((const char*)GPTR(a[0])) : 0;
    });
    L.registerApi("coredll.dll", "atol", [this](uint32_t* a, int n) -> uint32_t {
        return a[0] ? (uint32_t)atol((const char*)GPTR(a[0])) : 0;
    });

    // Wide string functions
    L.registerApi("coredll.dll", "wcslen", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        const char16_t* s = (const char16_t*)GPTR(a[0]);
        uint32_t len = 0;
        while (s[len]) len++;
        return len;
    });
    L.registerApi("coredll.dll", "wcscpy", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0] && a[1]) {
            char16_t* d = (char16_t*)GPTR(a[0]);
            const char16_t* s = (const char16_t*)GPTR(a[1]);
            while (*s) *d++ = *s++;
            *d = 0;
        }
        return a[0];
    });
    L.registerApi("coredll.dll", "wcsncpy", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0] && a[1]) {
            char16_t* d = (char16_t*)GPTR(a[0]);
            const char16_t* s = (const char16_t*)GPTR(a[1]);
            uint32_t cnt = a[2];
            for (uint32_t i = 0; i < cnt; i++) {
                d[i] = *s ? *s++ : 0;
            }
        }
        return a[0];
    });
    L.registerApi("coredll.dll", "wcsncpy_s", [this](uint32_t* a, int n) -> uint32_t {
        // a[0]=dst, a[1]=dstSize, a[2]=src, a[3]=count
        if (a[0] && a[2]) {
            char16_t* d = (char16_t*)GPTR(a[0]);
            const char16_t* s = (const char16_t*)GPTR(a[2]);
            uint32_t cnt = a[3] < a[1] ? a[3] : a[1] - 1;
            for (uint32_t i = 0; i < cnt && *s; i++) d[i] = *s++;
            d[cnt] = 0;
        }
        return 0;
    });
    L.registerApi("coredll.dll", "wcscat", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0] && a[1]) {
            char16_t* d = (char16_t*)GPTR(a[0]);
            while (*d) d++;
            const char16_t* s = (const char16_t*)GPTR(a[1]);
            while (*s) *d++ = *s++;
            *d = 0;
        }
        return a[0];
    });
    L.registerApi("coredll.dll", "wcscmp", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        const char16_t* s1 = (const char16_t*)GPTR(a[0]);
        const char16_t* s2 = (const char16_t*)GPTR(a[1]);
        while (*s1 && *s1 == *s2) { s1++; s2++; }
        return (uint32_t)((int32_t)*s1 - (int32_t)*s2);
    });
    L.registerApi("coredll.dll", "_wcsicmp", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        const char16_t* s1 = (const char16_t*)GPTR(a[0]);
        const char16_t* s2 = (const char16_t*)GPTR(a[1]);
        while (*s1 && ((*s1 | 0x20) == (*s2 | 0x20))) { s1++; s2++; }
        return (uint32_t)((int32_t)(*s1 | 0x20) - (int32_t)(*s2 | 0x20));
    });
    L.registerApi("coredll.dll", "wcsstr", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        const char16_t* h = (const char16_t*)GPTR(a[0]);
        const char16_t* needle = (const char16_t*)GPTR(a[1]);
        if (!*needle) return a[0];
        for (; *h; h++) {
            const char16_t* p = h, *q = needle;
            while (*p && *q && *p == *q) { p++; q++; }
            if (!*q) return emu_.hostToGuest(h);
        }
        return 0;
    });
    L.registerApi("coredll.dll", "wcschr", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        const char16_t* s = (const char16_t*)GPTR(a[0]);
        char16_t c = (char16_t)a[1];
        while (*s) { if (*s == c) return emu_.hostToGuest(s); s++; }
        return (c == 0) ? emu_.hostToGuest(s) : 0;
    });
    L.registerApi("coredll.dll", "wcsrchr", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        const char16_t* s = (const char16_t*)GPTR(a[0]);
        const char16_t* last = nullptr;
        char16_t c = (char16_t)a[1];
        while (*s) { if (*s == c) last = s; s++; }
        if (c == 0) return emu_.hostToGuest(s);
        return last ? emu_.hostToGuest(last) : 0;
    });
    L.registerApi("coredll.dll", "_wtol", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        const char16_t* s = (const char16_t*)GPTR(a[0]);
        int32_t val = 0, sign = 1;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '-') { sign = -1; s++; } else if (*s == '+') s++;
        while (*s >= '0' && *s <= '9') { val = val * 10 + (*s - '0'); s++; }
        return (uint32_t)(val * sign);
    });
    L.registerApi("coredll.dll", "_wtoi", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        const char16_t* s = (const char16_t*)GPTR(a[0]);
        int32_t val = 0, sign = 1;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '-') { sign = -1; s++; } else if (*s == '+') s++;
        while (*s >= '0' && *s <= '9') { val = val * 10 + (*s - '0'); s++; }
        return (uint32_t)(val * sign);
    });
    L.registerApi("coredll.dll", "mbstowcs", [this](uint32_t* a, int n) -> uint32_t {
        // a[0]=dst, a[1]=src, a[2]=count
        if (!a[1]) return 0;
        const char* s = (const char*)GPTR(a[1]);
        char16_t* d = (char16_t*)GPTR(a[0]);
        uint32_t i = 0, cnt = a[2];
        if (!d) { while (s[i]) i++; return i; }
        for (; i < cnt && s[i]; i++) d[i] = (uint8_t)s[i];
        if (i < cnt) d[i] = 0;
        return i;
    });
    L.registerApi("coredll.dll", "wcstombs", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[1]) return 0;
        const char16_t* s = (const char16_t*)GPTR(a[1]);
        char* d = (char*)GPTR(a[0]);
        uint32_t i = 0, cnt = a[2];
        if (!d) { while (s[i]) i++; return i; }
        for (; i < cnt && s[i]; i++) d[i] = (char)(s[i] & 0xFF);
        if (i < cnt) d[i] = 0;
        return i;
    });
    L.registerApi("coredll.dll", "towlower", [this](uint32_t* a, int n) -> uint32_t {
        char16_t c = (char16_t)a[0];
        return (c >= 'A' && c <= 'Z') ? c + 32 : c;
    });
    L.registerApi("coredll.dll", "towupper", [this](uint32_t* a, int n) -> uint32_t {
        char16_t c = (char16_t)a[0];
        return (c >= 'a' && c <= 'z') ? c - 32 : c;
    });
    L.registerApi("coredll.dll", "iswdigit", [this](uint32_t* a, int n) -> uint32_t {
        return (a[0] >= '0' && a[0] <= '9') ? 1 : 0;
    });
    L.registerApi("coredll.dll", "iswspace", [this](uint32_t* a, int n) -> uint32_t {
        char16_t c = (char16_t)a[0];
        return (c == ' ' || c == '\t' || c == '\n' || c == '\r') ? 1 : 0;
    });
    L.registerApi("coredll.dll", "iswalpha", [this](uint32_t* a, int n) -> uint32_t {
        char16_t c = (char16_t)a[0];
        return ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) ? 1 : 0;
    });

    // sprintf / printf family — format string parsing for narrow strings
    // Helper: parse narrow format string with args from thunk array
    auto narrow_sprintf_impl = [this](char* dst, int max_len, const char* fmt, uint32_t* va, int va_count) -> int {
        int di = 0, ai = 0;
        for (int fi = 0; fmt[fi] && di < max_len - 1; fi++) {
            if (fmt[fi] != '%') { dst[di++] = fmt[fi]; continue; }
            fi++;
            // flags
            while (fmt[fi] == '-' || fmt[fi] == '+' || fmt[fi] == ' ' || fmt[fi] == '0' || fmt[fi] == '#') fi++;
            // width
            int width = 0;
            if (fmt[fi] == '*') { width = (int)va[ai++]; fi++; }
            else while (fmt[fi] >= '0' && fmt[fi] <= '9') { width = width*10 + (fmt[fi]-'0'); fi++; }
            // precision
            int prec = -1;
            if (fmt[fi] == '.') {
                fi++; prec = 0;
                if (fmt[fi] == '*') { prec = (int)va[ai++]; fi++; }
                else while (fmt[fi] >= '0' && fmt[fi] <= '9') { prec = prec*10 + (fmt[fi]-'0'); fi++; }
            }
            // length
            bool is_long = false;
            if (fmt[fi] == 'l') { is_long = true; fi++; if (fmt[fi] == 'l') fi++; }
            else if (fmt[fi] == 'h') { fi++; if (fmt[fi] == 'h') fi++; }

            char spec = fmt[fi];
            if (ai >= va_count && spec != '%') break;
            char tmp[64];
            if (spec == 'd' || spec == 'i') {
                snprintf(tmp, sizeof(tmp), "%d", (int)va[ai++]);
                for (int k = 0; tmp[k] && di < max_len-1; k++) dst[di++] = tmp[k];
            } else if (spec == 'u') {
                snprintf(tmp, sizeof(tmp), "%u", (unsigned)va[ai++]);
                for (int k = 0; tmp[k] && di < max_len-1; k++) dst[di++] = tmp[k];
            } else if (spec == 'x') {
                snprintf(tmp, sizeof(tmp), "%x", (unsigned)va[ai++]);
                for (int k = 0; tmp[k] && di < max_len-1; k++) dst[di++] = tmp[k];
            } else if (spec == 'X') {
                snprintf(tmp, sizeof(tmp), "%X", (unsigned)va[ai++]);
                for (int k = 0; tmp[k] && di < max_len-1; k++) dst[di++] = tmp[k];
            } else if (spec == 'o') {
                snprintf(tmp, sizeof(tmp), "%o", (unsigned)va[ai++]);
                for (int k = 0; tmp[k] && di < max_len-1; k++) dst[di++] = tmp[k];
            } else if (spec == 'f' || spec == 'F' || spec == 'e' || spec == 'E' || spec == 'g' || spec == 'G') {
                // double takes 2 uint32_t slots (ARM soft-float)
                union { double d; uint32_t u[2]; } dv;
                dv.u[0] = va[ai]; dv.u[1] = (ai+1 < va_count) ? va[ai+1] : 0;
                ai += 2;
                if (prec >= 0) snprintf(tmp, sizeof(tmp), "%.*f", prec, dv.d);
                else snprintf(tmp, sizeof(tmp), "%f", dv.d);
                for (int k = 0; tmp[k] && di < max_len-1; k++) dst[di++] = tmp[k];
            } else if (spec == 's') {
                const char* s = (const char*)GPTR(va[ai++]);
                if (s) {
                    int slen = strlen(s);
                    int out = (prec >= 0 && prec < slen) ? prec : slen;
                    for (int k = 0; k < out && di < max_len-1; k++) dst[di++] = s[k];
                }
            } else if (spec == 'c') {
                dst[di++] = (char)(va[ai++] & 0xFF);
            } else if (spec == 'p') {
                snprintf(tmp, sizeof(tmp), "%x", va[ai++]);
                for (int k = 0; tmp[k] && di < max_len-1; k++) dst[di++] = tmp[k];
            } else if (spec == '%') {
                dst[di++] = '%';
            } else {
                dst[di++] = '%'; if (di < max_len-1) dst[di++] = spec; ai++;
            }
        }
        dst[di] = 0;
        return di;
    };

    L.registerApi("coredll.dll", "sprintf", [this, narrow_sprintf_impl](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        return narrow_sprintf_impl((char*)GPTR(a[0]), 4096,
                                   (const char*)GPTR(a[1]), &a[2], 6);
    });
    L.registerApi("coredll.dll", "vsprintf", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        char* buf = (char*)GPTR(a[0]);
        const char* fmt = (const char*)GPTR(a[1]);
#if defined(__arm__)
        // On ARM32 va_list is char*; a[2] is the va_list pointer from WinCE code
        va_list ap;
        __builtin_memcpy(&ap, &a[2], sizeof(va_list));
        int ret = vsnprintf(buf, 4096, fmt, ap);
        return ret >= 0 ? ret : 0;
#else
        buf[0] = 0;
        return 0;
#endif
    });
    L.registerApi("coredll.dll", "swprintf", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0]) *(char16_t*)GPTR(a[0]) = 0;
        return 0;
    });
    L.registerApi("coredll.dll", "swprintf_s", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0]) *(char16_t*)GPTR(a[0]) = 0;
        return 0;
    });
    L.registerApi("coredll.dll", "vswprintf", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0]) *(char16_t*)GPTR(a[0]) = 0;
        return 0;
    });
    L.registerApi("coredll.dll", "sscanf", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        const char* str = (const char*)GPTR(a[0]);
        const char* fmt = (const char*)GPTR(a[1]);
        // Simple sscanf: handle %d and %s only
        int matched = 0, si = 0, fi = 0, ai = 2;
        while (fmt[fi] && ai < 8) {
            if (fmt[fi] == ' ' || fmt[fi] == '\t') { fi++; while (str[si]==' '||str[si]=='\t') si++; continue; }
            if (fmt[fi] != '%') { if (str[si] == fmt[fi]) { si++; fi++; } else break; continue; }
            fi++;
            if (fmt[fi] == 'd' || fmt[fi] == 'i') {
                fi++; int val = 0, neg = 0;
                while (str[si]==' ') si++;
                if (str[si]=='-') { neg=1; si++; } else if (str[si]=='+') si++;
                if (str[si] < '0' || str[si] > '9') break;
                while (str[si] >= '0' && str[si] <= '9') val = val*10 + (str[si++]-'0');
                if (neg) val = -val;
                *(int*)GPTR(a[ai++]) = val;
                matched++;
            } else if (fmt[fi] == 'u') {
                fi++; unsigned val = 0;
                while (str[si]==' ') si++;
                if (str[si] < '0' || str[si] > '9') break;
                while (str[si] >= '0' && str[si] <= '9') val = val*10 + (str[si++]-'0');
                *(unsigned*)GPTR(a[ai++]) = val;
                matched++;
            } else if (fmt[fi] == 'x' || fmt[fi] == 'X') {
                fi++; unsigned val = 0;
                while (str[si]==' ') si++;
                while ((str[si]>='0'&&str[si]<='9')||(str[si]>='a'&&str[si]<='f')||(str[si]>='A'&&str[si]<='F')) {
                    char c = str[si++];
                    val = val*16 + ((c>='a') ? c-'a'+10 : (c>='A') ? c-'A'+10 : c-'0');
                }
                *(unsigned*)GPTR(a[ai++]) = val;
                matched++;
            } else if (fmt[fi] == 'f' || fmt[fi] == 'l') {
                if (fmt[fi] == 'l') fi++; // skip 'l' in %lf
                fi++;
                while (str[si]==' ') si++;
                char* end = nullptr;
                double val = strtod(str + si, &end);
                if (end == str + si) break;
                si = (int)(end - str);
                *(double*)GPTR(a[ai]) = val; ai += 2;
                matched++;
            } else if (fmt[fi] == 's') {
                fi++; char* out = (char*)GPTR(a[ai++]);
                while (str[si]==' '||str[si]=='\t') si++;
                int k = 0;
                while (str[si] && str[si]!=' ' && str[si]!='\t' && str[si]!='\n') out[k++] = str[si++];
                out[k] = 0;
                matched++;
            } else if (fmt[fi] == 'c') {
                fi++; *(char*)GPTR(a[ai++]) = str[si++];
                matched++;
            } else { fi++; ai++; }
        }
        return matched;
    });

    // File I/O (C runtime)
    L.registerApi("coredll.dll", "fopen", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        const char* path = (const char*)GPTR(a[0]);
        const char* mode = (const char*)GPTR(a[1]);
        std::string resolved = vfs_.resolve(path);
        FILE* f = fopen(resolved.c_str(), mode);
        LOGI("fopen('%s' → '%s', '%s') = %p", path, resolved.c_str(), mode, f);
        return wrapFile(f);
    });
    L.registerApi("coredll.dll", "fopen_s", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 22;
        *(uint32_t*)GPTR(a[0]) = 0;
        if (!a[1] || !a[2]) return 22;
        const char* path = (const char*)GPTR(a[1]);
        const char* mode = (const char*)GPTR(a[2]);
        std::string resolved = vfs_.resolve(path);
        FILE* f = fopen(resolved.c_str(), mode);
        if (f) {
            *(uint32_t*)GPTR(a[0]) = wrapFile(f);
            return 0;
        }
        return 2;
    });
    L.registerApi("coredll.dll", "_wfopen", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        const char16_t* wpath = (const char16_t*)GPTR(a[0]);
        const char16_t* wmode = (const char16_t*)GPTR(a[1]);
        std::string path, mode;
        for (const char16_t* p = wpath; *p; p++) path += (char)(*p & 0x7F);
        for (const char16_t* p = wmode; *p; p++) mode += (char)(*p & 0x7F);
        std::string resolved = vfs_.resolve(path);
        FILE* f = fopen(resolved.c_str(), mode.c_str());
        return wrapFile(f);
    });
    L.registerApi("coredll.dll", "fclose", [this](uint32_t* a, int n) -> uint32_t {
        FILE* f = unwrapFile(a[0]);
        if (!f) return -1;
        int r = fclose(f);
        closeFileHandle(a[0]);
        return (uint32_t)r;
    });
    L.registerApi("coredll.dll", "fread", [this](uint32_t* a, int n) -> uint32_t {
        FILE* f = unwrapFile(a[3]);
        if (!a[0] || !f) return 0;
        return (uint32_t)fread((void*)GPTR(a[0]), a[1], a[2], f);
    });
    L.registerApi("coredll.dll", "fwrite", [this](uint32_t* a, int n) -> uint32_t {
        FILE* f = unwrapFile(a[3]);
        if (!a[0] || !f) return 0;
        return (uint32_t)fwrite((void*)GPTR(a[0]), a[1], a[2], f);
    });
    L.registerApi("coredll.dll", "fseek", [this](uint32_t* a, int n) -> uint32_t {
        FILE* f = unwrapFile(a[0]);
        if (!f) return -1;
        return (uint32_t)fseek(f, (long)a[1], a[2]);
    });
    L.registerApi("coredll.dll", "ftell", [this](uint32_t* a, int n) -> uint32_t {
        FILE* f = unwrapFile(a[0]);
        if (!f) return (uint32_t)-1;
        return (uint32_t)ftell(f);
    });
    L.registerApi("coredll.dll", "fflush", [this](uint32_t* a, int n) -> uint32_t {
        FILE* f = unwrapFile(a[0]);
        if (f) return fflush(f);
        return 0;
    });
    L.registerApi("coredll.dll", "feof", [this](uint32_t* a, int n) -> uint32_t {
        FILE* f = unwrapFile(a[0]);
        if (!f) return 1;
        return feof(f) ? 1 : 0;
    });
    L.registerApi("coredll.dll", "fgets", [this](uint32_t* a, int n) -> uint32_t {
        FILE* f = unwrapFile(a[2]);
        if (!a[0] || !f) return 0;
        char* r = fgets((char*)GPTR(a[0]), a[1], f);
        return r ? a[0] : 0;
    });

    // Misc CRT
    L.registerApi("coredll.dll", "abs", [this](uint32_t* a, int n) -> uint32_t {
        return (uint32_t)abs((int32_t)a[0]);
    });
    L.registerApi("coredll.dll", "rand", [this](uint32_t* a, int n) -> uint32_t {
        return (uint32_t)rand();
    });
    L.registerApi("coredll.dll", "srand", [this](uint32_t* a, int n) -> uint32_t {
        srand(a[0]); return 0;
    });
    L.registerApi("coredll.dll", "time", [this](uint32_t* a, int n) -> uint32_t {
        time_t t = time(nullptr);
        if (a[0]) *(uint32_t*)GPTR(a[0]) = (uint32_t)t;
        return (uint32_t)t;
    });
    L.registerApi("coredll.dll", "NKDbgPrintfW", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });
    L.registerApi("coredll.dll", "__GetUserKData", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    // Memory mapping stubs
    L.registerApi("coredll.dll", "CreateFileMappingW", [this](uint32_t* a, int n) -> uint32_t {
        return allocHandle();
    });
    L.registerApi("coredll.dll", "MapViewOfFile", [this](uint32_t* a, int n) -> uint32_t {
        uint32_t sz = a[4] ? a[4] : 4096;
        uint32_t addr = emu_.guestAlloc(sz);
        if (addr) memset(GPTR(addr), 0, sz);
        return addr;
    });
    L.registerApi("coredll.dll", "UnmapViewOfFile", [this](uint32_t* a, int n) -> uint32_t {
        emu_.guestFree(a[0]);
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "FlushFileBuffers", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    // Timezone
    L.registerApi("coredll.dll", "GetTimeZoneInformation", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0]) memset((void*)GPTR(a[0]), 0, 172);
        return 0; // TIME_ZONE_ID_UNKNOWN
    });
    L.registerApi("coredll.dll", "SetTimeZoneInformation", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    // Window extras
    L.registerApi("coredll.dll", "GetParent", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });
    L.registerApi("coredll.dll", "GetClassNameW", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });
    L.registerApi("coredll.dll", "BringWindowToTop", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "CreateRectRgn", [this](uint32_t* a, int n) -> uint32_t {
        return allocHandle();
    });
    L.registerApi("coredll.dll", "RectInRegion", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "ExtEscape", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });
    L.registerApi("coredll.dll", "TerminateProcess", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "TerminateThread", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "GetExitCodeThread", [this](uint32_t* a, int n) -> uint32_t {
        if (a[1]) *(uint32_t*)GPTR(a[1]) = 0;
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "FindClose", [this](uint32_t* a, int n) -> uint32_t {
        std::lock_guard<std::mutex> lock(find_mutex_);
        find_handles_.erase(a[0]);
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "FindNextFileW", [this](uint32_t* a, int n) -> uint32_t {
        // a[0]=hFindFile, a[1]=lpFindFileData
        if (!a[1]) return 0;
        std::shared_ptr<FindContext> ctx;
        {
            std::lock_guard<std::mutex> lock(find_mutex_);
            auto it = find_handles_.find(a[0]);
            if (it == find_handles_.end()) return 0;
            ctx = it->second;
        }
        if (ctx->index >= ctx->entries.size()) return 0;

        const std::string& name = ctx->entries[ctx->index++];
        uint8_t* fd = (uint8_t*)GPTR(a[1]);
        memset(fd, 0, 560);
        std::string full = ctx->dir_path + "/" + name;
        struct stat st;
        if (stat(full.c_str(), &st) == 0) {
            *(uint32_t*)(fd + 0) = S_ISDIR(st.st_mode) ? 0x10 : 0x80;
            *(uint32_t*)(fd + 32) = (uint32_t)(st.st_size & 0xFFFFFFFF);
            *(uint32_t*)(fd + 28) = (uint32_t)(st.st_size >> 32);
        } else {
            *(uint32_t*)(fd + 0) = 0x80;
        }
        char16_t* wname = (char16_t*)(fd + 40);
        for (size_t i = 0; i < name.length() && i < 259; i++) wname[i] = (char16_t)(unsigned char)name[i];
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "ReleaseMutex", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "InterlockedIncrement", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        int32_t* p = (int32_t*)GPTR(a[0]);
        return (uint32_t)__sync_add_and_fetch(p, 1);
    });
    L.registerApi("coredll.dll", "InterlockedDecrement", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        int32_t* p = (int32_t*)GPTR(a[0]);
        return (uint32_t)__sync_sub_and_fetch(p, 1);
    });
    L.registerApi("coredll.dll", "InterlockedExchange", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        int32_t* p = (int32_t*)GPTR(a[0]);
        return (uint32_t)__sync_lock_test_and_set(p, (int32_t)a[1]);
    });

    // --- Math functions ---
    L.registerApi("coredll.dll", "sin", [this](uint32_t* a, int n) -> uint32_t {
        // double in R0:R1, return double in R0:R1
        union { struct { uint32_t lo, hi; } u; double d; } in, out;
        in.u.lo = a[0]; in.u.hi = a[1];
        out.d = ::sin(in.d);
        // Store result back: R0=lo, R1=hi (via thunk return mechanism)
        // For ARM soft-float, doubles return in R0:R1
        // We write R1 to a[1] and return R0
        a[1] = out.u.hi;
        return out.u.lo;
    });
    L.registerApi("coredll.dll", "cos", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in, out;
        in.u.lo = a[0]; in.u.hi = a[1];
        out.d = ::cos(in.d);
        a[1] = out.u.hi;
        return out.u.lo;
    });
    L.registerApi("coredll.dll", "tan", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in, out;
        in.u.lo = a[0]; in.u.hi = a[1];
        out.d = ::tan(in.d);
        a[1] = out.u.hi;
        return out.u.lo;
    });
    L.registerApi("coredll.dll", "acos", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in, out;
        in.u.lo = a[0]; in.u.hi = a[1];
        out.d = ::acos(in.d);
        a[1] = out.u.hi;
        return out.u.lo;
    });
    L.registerApi("coredll.dll", "atan", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in, out;
        in.u.lo = a[0]; in.u.hi = a[1];
        out.d = ::atan(in.d);
        a[1] = out.u.hi;
        return out.u.lo;
    });
    L.registerApi("coredll.dll", "atan2", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } y, x, out;
        y.u.lo = a[0]; y.u.hi = a[1];
        x.u.lo = a[2]; x.u.hi = a[3];
        out.d = ::atan2(y.d, x.d);
        a[1] = out.u.hi;
        return out.u.lo;
    });
    L.registerApi("coredll.dll", "sqrt", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in, out;
        in.u.lo = a[0]; in.u.hi = a[1];
        out.d = ::sqrt(in.d);
        a[1] = out.u.hi;
        return out.u.lo;
    });
    L.registerApi("coredll.dll", "pow", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } b, e, out;
        b.u.lo = a[0]; b.u.hi = a[1];
        e.u.lo = a[2]; e.u.hi = a[3];
        out.d = ::pow(b.d, e.d);
        a[1] = out.u.hi;
        return out.u.lo;
    });
    L.registerApi("coredll.dll", "fabs", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in, out;
        in.u.lo = a[0]; in.u.hi = a[1];
        out.d = ::fabs(in.d);
        a[1] = out.u.hi;
        return out.u.lo;
    });
    L.registerApi("coredll.dll", "floor", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in, out;
        in.u.lo = a[0]; in.u.hi = a[1];
        out.d = ::floor(in.d);
        a[1] = out.u.hi;
        return out.u.lo;
    });

    // --- ARM soft-float single precision helpers ---
    // __adds: float + float, args/return in R0
    L.registerApi("coredll.dll", "__adds", [this](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, y, r;
        x.u = a[0]; y.u = a[1];
        r.f = x.f + y.f;
        return r.u;
    });
    L.registerApi("coredll.dll", "__subs", [this](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, y, r;
        x.u = a[0]; y.u = a[1];
        r.f = x.f - y.f;
        return r.u;
    });
    L.registerApi("coredll.dll", "__muls", [this](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, y, r;
        x.u = a[0]; y.u = a[1];
        r.f = x.f * y.f;
        return r.u;
    });
    L.registerApi("coredll.dll", "__divs", [this](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, y, r;
        x.u = a[0]; y.u = a[1];
        r.f = (y.f != 0.0f) ? x.f / y.f : 0.0f;
        return r.u;
    });
    L.registerApi("coredll.dll", "__negs", [this](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, r;
        x.u = a[0];
        r.f = -x.f;
        return r.u;
    });
    // float comparisons: return 0 (false) or 1 (true)
    L.registerApi("coredll.dll", "__eqs", [this](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, y;
        x.u = a[0]; y.u = a[1];
        return x.f == y.f ? 1 : 0;
    });
    L.registerApi("coredll.dll", "__nes", [this](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, y;
        x.u = a[0]; y.u = a[1];
        return x.f != y.f ? 1 : 0;
    });
    L.registerApi("coredll.dll", "__lts", [this](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, y;
        x.u = a[0]; y.u = a[1];
        return x.f < y.f ? 1 : 0;
    });
    L.registerApi("coredll.dll", "__les", [this](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, y;
        x.u = a[0]; y.u = a[1];
        return x.f <= y.f ? 1 : 0;
    });
    L.registerApi("coredll.dll", "__gts", [this](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, y;
        x.u = a[0]; y.u = a[1];
        return x.f > y.f ? 1 : 0;
    });
    L.registerApi("coredll.dll", "__ges", [this](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, y;
        x.u = a[0]; y.u = a[1];
        return x.f >= y.f ? 1 : 0;
    });
    // float <-> int conversions
    L.registerApi("coredll.dll", "__stoi", [this](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x;
        x.u = a[0];
        return (uint32_t)(int32_t)x.f;
    });
    L.registerApi("coredll.dll", "__stou", [this](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x;
        x.u = a[0];
        return (uint32_t)x.f;
    });
    L.registerApi("coredll.dll", "__itos", [this](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } r;
        r.f = (float)(int32_t)a[0];
        return r.u;
    });
    L.registerApi("coredll.dll", "__utos", [this](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } r;
        r.f = (float)a[0];
        return r.u;
    });
    // float <-> double conversions
    L.registerApi("coredll.dll", "__stod", [this](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } in;
        union { struct { uint32_t lo, hi; } u; double d; } out;
        in.u = a[0];
        out.d = (double)in.f;
        a[1] = out.u.hi;
        return out.u.lo;
    });
    L.registerApi("coredll.dll", "__dtos", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in;
        union { uint32_t u; float f; } out;
        in.u.lo = a[0]; in.u.hi = a[1];
        out.f = (float)in.d;
        return out.u;
    });

    // --- ARM soft-float double precision helpers ---
    L.registerApi("coredll.dll", "__negd", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in, out;
        in.u.lo = a[0]; in.u.hi = a[1];
        out.d = -in.d;
        a[1] = out.u.hi;
        return out.u.lo;
    });
    // double comparisons
    L.registerApi("coredll.dll", "__ged", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } x, y;
        x.u.lo = a[0]; x.u.hi = a[1];
        y.u.lo = a[2]; y.u.hi = a[3];
        return x.d >= y.d ? 1 : 0;
    });
    L.registerApi("coredll.dll", "__led", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } x, y;
        x.u.lo = a[0]; x.u.hi = a[1];
        y.u.lo = a[2]; y.u.hi = a[3];
        return x.d <= y.d ? 1 : 0;
    });
    L.registerApi("coredll.dll", "__ltd", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } x, y;
        x.u.lo = a[0]; x.u.hi = a[1];
        y.u.lo = a[2]; y.u.hi = a[3];
        return x.d < y.d ? 1 : 0;
    });
    // double <-> unsigned int
    L.registerApi("coredll.dll", "__dtou", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in;
        in.u.lo = a[0]; in.u.hi = a[1];
        return (uint32_t)in.d;
    });
    L.registerApi("coredll.dll", "__utod", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } out;
        out.d = (double)a[0];
        a[1] = out.u.hi;
        return out.u.lo;
    });

    // --- ARM runtime division helpers ---
    L.registerApi("coredll.dll", "__rt_udiv", [this](uint32_t* a, int n) -> uint32_t {
        // R0 = divisor, R1 = dividend; returns quotient in R0, remainder in R1
        uint32_t divisor = a[0], dividend = a[1];
        if (divisor == 0) { a[1] = 0; return 0; }
        a[1] = dividend % divisor;
        return dividend / divisor;
    });
    L.registerApi("coredll.dll", "__rt_sdiv64by64", [this](uint32_t* a, int n) -> uint32_t {
        // 64-bit signed division: R0:R1 / R2:R3 → R0:R1
        int64_t dividend = (int64_t)(((uint64_t)a[1] << 32) | a[0]);
        int64_t divisor = (int64_t)(((uint64_t)a[3] << 32) | a[2]);
        if (divisor == 0) { a[1] = 0; return 0; }
        int64_t result = dividend / divisor;
        a[1] = (uint32_t)(result >> 32);
        return (uint32_t)result;
    });
    L.registerApi("coredll.dll", "__rt_srem64by64", [this](uint32_t* a, int n) -> uint32_t {
        int64_t dividend = (int64_t)(((uint64_t)a[1] << 32) | a[0]);
        int64_t divisor = (int64_t)(((uint64_t)a[3] << 32) | a[2]);
        if (divisor == 0) { a[1] = 0; return 0; }
        int64_t result = dividend % divisor;
        a[1] = (uint32_t)(result >> 32);
        return (uint32_t)result;
    });

    // --- Additional CRT functions ---
    L.registerApi("coredll.dll", "qsort", [this](uint32_t* a, int n) -> uint32_t {
        // qsort(base, num, width, compare) - compare is ARM function pointer
        void* base = (void*)GPTR(a[0]);
        size_t num = a[1], width = a[2];
        typedef int (*CmpFunc)(const void*, const void*);
        CmpFunc cmp = (CmpFunc)GPTR(a[3]);
        if (base && cmp) qsort(base, num, width, cmp);
        return 0;
    });
    L.registerApi("coredll.dll", "_itoa", [this](uint32_t* a, int n) -> uint32_t {
        char* buf = (char*)GPTR(a[1]);
        int radix = (int)a[2];
        if (!buf) return 0;
        int val = (int)a[0];
        if (radix == 10) sprintf(buf, "%d", val);
        else if (radix == 16) sprintf(buf, "%x", (unsigned)val);
        else if (radix == 8) sprintf(buf, "%o", (unsigned)val);
        else sprintf(buf, "%d", val);
        return a[1];
    });
    L.registerApi("coredll.dll", "fscanf", [this](uint32_t* a, int n) -> uint32_t {
        FILE* fp = unwrapFile(a[0]);
        const char* fmt = (const char*)GPTR(a[1]);
        if (!fp || !fmt) return 0;
        // Read a line from file, then sscanf-style parse
        char line[1024];
        if (!fgets(line, sizeof(line), fp)) return (uint32_t)EOF;
        // Simple parse: handle %d, %s, %f, %x, %c, %[^...]
        int matched = 0, si = 0, fi = 0, ai = 2;
        while (fmt[fi] && ai < 8) {
            if (fmt[fi] == ' ' || fmt[fi] == '\t' || fmt[fi] == '\n') {
                fi++; while (line[si]==' '||line[si]=='\t'||line[si]=='\n'||line[si]=='\r') si++;
                continue;
            }
            if (fmt[fi] != '%') { if (line[si] == fmt[fi]) { si++; fi++; } else break; continue; }
            fi++;
            // skip width
            while (fmt[fi] >= '0' && fmt[fi] <= '9') fi++;
            if (fmt[fi] == 'd' || fmt[fi] == 'i') {
                fi++; while(line[si]==' ') si++;
                int val = 0, neg = 0;
                if (line[si]=='-') { neg=1; si++; }
                if (line[si] < '0' || line[si] > '9') break;
                while (line[si]>='0'&&line[si]<='9') val = val*10+(line[si++]-'0');
                if (neg) val = -val;
                *(int*)GPTR(a[ai++]) = val;
                matched++;
            } else if (fmt[fi] == 'u') {
                fi++; while(line[si]==' ') si++;
                unsigned val = 0;
                if (line[si] < '0' || line[si] > '9') break;
                while (line[si]>='0'&&line[si]<='9') val = val*10+(line[si++]-'0');
                *(unsigned*)GPTR(a[ai++]) = val;
                matched++;
            } else if (fmt[fi] == 's') {
                fi++; char* out = (char*)GPTR(a[ai++]);
                while (line[si]==' '||line[si]=='\t') si++;
                int k = 0;
                while (line[si]&&line[si]!=' '&&line[si]!='\t'&&line[si]!='\n'&&line[si]!='\r') out[k++] = line[si++];
                out[k] = 0;
                matched++;
            } else if (fmt[fi] == 'f') {
                fi++; while(line[si]==' ') si++;
                char* end = nullptr;
                double val = strtod(line+si, &end);
                if (end == line+si) break;
                si = (int)(end - line);
                *(float*)GPTR(a[ai++]) = (float)val;
                matched++;
            } else if (fmt[fi] == 'x' || fmt[fi] == 'X') {
                fi++; while(line[si]==' ') si++;
                unsigned val = 0;
                while ((line[si]>='0'&&line[si]<='9')||(line[si]>='a'&&line[si]<='f')||(line[si]>='A'&&line[si]<='F')) {
                    char c = line[si++];
                    val = val*16+((c>='a')?c-'a'+10:(c>='A')?c-'A'+10:c-'0');
                }
                *(unsigned*)GPTR(a[ai++]) = val;
                matched++;
            } else { fi++; ai++; }
        }
        return matched;
    });
    L.registerApi("coredll.dll", "_msize", [this](uint32_t* a, int n) -> uint32_t {
        // Returns size of malloc block — not portable, return 0
        return 0;
    });
    L.registerApi("coredll.dll", "_XcptFilter", [this](uint32_t* a, int n) -> uint32_t {
        return 1; // EXCEPTION_EXECUTE_HANDLER
    });
    L.registerApi("coredll.dll", "__C_specific_handler", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });
    L.registerApi("coredll.dll", "__report_gsfailure", [this](uint32_t* a, int n) -> uint32_t {
        LOGW("__report_gsfailure called — buffer overrun detected by navi");
        return 0;
    });
    L.registerApi("coredll.dll", "__security_gen_cookie2", [this](uint32_t* a, int n) -> uint32_t {
        return 0x12345678; // arbitrary security cookie
    });
    L.registerApi("coredll.dll", "longjmp", [this](uint32_t* a, int n) -> uint32_t {
        // Can't really implement longjmp through the thunk — stub
        LOGW("longjmp called — cannot emulate through thunk, returning");
        return 0;
    });
    L.registerApi("coredll.dll", "setjmp", [this](uint32_t* a, int n) -> uint32_t {
        // setjmp returns 0 on first call
        return 0;
    });

    // MSVC runtime helpers
    L.registerApi("coredll.dll", "??_M@YAXPAXIHP6AX0@Z@Z", [this](uint32_t* a, int n) -> uint32_t {
        // __ehvec_dtor — array destructor iterator; call dtor for each element
        return 0; // stub
    });
    L.registerApi("coredll.dll", "??_L@YAXPAXIHP6AX0@Z1@Z", [this](uint32_t* a, int n) -> uint32_t {
        // __ehvec_ctor — array constructor iterator
        return 0; // stub
    });
    L.registerApi("coredll.dll", "?terminate@std@@YAXXZ", [this](uint32_t* a, int n) -> uint32_t {
        LOGW("std::terminate called");
        return 0;
    });

    // WinCE message queue APIs
    L.registerApi("coredll.dll", "CreateMsgQueue", [this](uint32_t* a, int n) -> uint32_t {
        return 0x5000; // fake handle
    });
    L.registerApi("coredll.dll", "CloseMsgQueue", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "RedrawWindow", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    // --- Double precision arithmetic (missing from first batch) ---
    L.registerApi("coredll.dll", "__addd", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } x, y, r;
        x.u.lo = a[0]; x.u.hi = a[1]; y.u.lo = a[2]; y.u.hi = a[3];
        r.d = x.d + y.d;
        a[1] = r.u.hi; return r.u.lo;
    });
    L.registerApi("coredll.dll", "__subd", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } x, y, r;
        x.u.lo = a[0]; x.u.hi = a[1]; y.u.lo = a[2]; y.u.hi = a[3];
        r.d = x.d - y.d;
        a[1] = r.u.hi; return r.u.lo;
    });
    L.registerApi("coredll.dll", "__muld", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } x, y, r;
        x.u.lo = a[0]; x.u.hi = a[1]; y.u.lo = a[2]; y.u.hi = a[3];
        r.d = x.d * y.d;
        a[1] = r.u.hi; return r.u.lo;
    });
    L.registerApi("coredll.dll", "__divd", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } x, y, r;
        x.u.lo = a[0]; x.u.hi = a[1]; y.u.lo = a[2]; y.u.hi = a[3];
        r.d = (y.d != 0.0) ? x.d / y.d : 0.0;
        a[1] = r.u.hi; return r.u.lo;
    });
    L.registerApi("coredll.dll", "__gtd", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } x, y;
        x.u.lo = a[0]; x.u.hi = a[1]; y.u.lo = a[2]; y.u.hi = a[3];
        return x.d > y.d ? 1 : 0;
    });
    L.registerApi("coredll.dll", "__eqd", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } x, y;
        x.u.lo = a[0]; x.u.hi = a[1]; y.u.lo = a[2]; y.u.hi = a[3];
        return x.d == y.d ? 1 : 0;
    });
    L.registerApi("coredll.dll", "__ned", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } x, y;
        x.u.lo = a[0]; x.u.hi = a[1]; y.u.lo = a[2]; y.u.hi = a[3];
        return x.d != y.d ? 1 : 0;
    });
    L.registerApi("coredll.dll", "__dtoi", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in;
        in.u.lo = a[0]; in.u.hi = a[1];
        return (uint32_t)(int32_t)in.d;
    });
    L.registerApi("coredll.dll", "__itod", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } out;
        out.d = (double)(int32_t)a[0];
        a[1] = out.u.hi; return out.u.lo;
    });

    // --- ARM runtime signed division ---
    L.registerApi("coredll.dll", "__rt_sdiv", [this](uint32_t* a, int n) -> uint32_t {
        int32_t divisor = (int32_t)a[0], dividend = (int32_t)a[1];
        if (divisor == 0) { a[1] = 0; return 0; }
        a[1] = (uint32_t)(dividend % divisor);
        return (uint32_t)(dividend / divisor);
    });

    // --- Math ---
    L.registerApi("coredll.dll", "exp", [this](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in, out;
        in.u.lo = a[0]; in.u.hi = a[1];
        out.d = ::exp(in.d);
        a[1] = out.u.hi; return out.u.lo;
    });
    L.registerApi("coredll.dll", "atof", [this](uint32_t* a, int n) -> uint32_t {
        const char* s = (const char*)GPTR(a[0]);
        union { struct { uint32_t lo, hi; } u; double d; } out;
        out.d = s ? ::atof(s) : 0.0;
        a[1] = out.u.hi; return out.u.lo;
    });

    // --- String ---
    L.registerApi("coredll.dll", "wcsncat", [this](uint32_t* a, int n) -> uint32_t {
        char16_t* dst = (char16_t*)GPTR(a[0]);
        const char16_t* src = (const char16_t*)GPTR(a[1]);
        size_t count = a[2];
        if (!dst || !src) return a[0];
        size_t dlen = 0;
        while (dst[dlen]) dlen++;
        for (size_t i = 0; i < count && src[i]; i++) dst[dlen + i] = src[i];
        dst[dlen + count] = 0;
        return a[0];
    });
    L.registerApi("coredll.dll", "printf", [this](uint32_t* a, int n) -> uint32_t {
        return 0; // stub
    });
    L.registerApi("coredll.dll", "_vsnwprintf", [this](uint32_t* a, int n) -> uint32_t {
        // stub — write empty string
        char16_t* buf = (char16_t*)GPTR(a[0]);
        if (buf && a[1] > 0) buf[0] = 0;
        return 0;
    });
    L.registerApi("coredll.dll", "_purecall", [this](uint32_t* a, int n) -> uint32_t {
        LOGW("_purecall: pure virtual function call");
        return 0;
    });

    // --- Thread Local Storage ---
    L.registerApi("coredll.dll", "TlsAlloc", [this](uint32_t* a, int n) -> uint32_t {
        pthread_key_t key;
        if (pthread_key_create(&key, nullptr) == 0) return (uint32_t)key;
        return 0xFFFFFFFF;
    });
    L.registerApi("coredll.dll", "TlsFree", [this](uint32_t* a, int n) -> uint32_t {
        pthread_key_delete((pthread_key_t)a[0]);
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "TlsGetValue", [this](uint32_t* a, int n) -> uint32_t {
        static std::unordered_map<uint32_t, uint32_t> tls_map;
        auto it = tls_map.find(a[0]);
        return it != tls_map.end() ? it->second : 0;
    });
    L.registerApi("coredll.dll", "TlsSetValue", [this](uint32_t* a, int n) -> uint32_t {
        static std::unordered_map<uint32_t, uint32_t> tls_map;
        tls_map[a[0]] = a[1];
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "TlsCall", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    // --- Sync / Exception ---
    L.registerApi("coredll.dll", "InterlockedCompareExchange", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        int32_t* p = (int32_t*)GPTR(a[0]);
        return (uint32_t)__sync_val_compare_and_swap(p, (int32_t)a[2], (int32_t)a[1]);
    });
    L.registerApi("coredll.dll", "RaiseException", [this](uint32_t* a, int n) -> uint32_t {
        LOGW("RaiseException: code=0x%X flags=0x%X", a[0], a[1]);
        return 0;
    });
    L.registerApi("coredll.dll", "EventModify", [this](uint32_t* a, int n) -> uint32_t {
        // a[0] = handle, a[1] = action (1=SET, 2=RESET, 3=PULSE)
        auto obj = getSyncObject(a[0]);
        if (!obj || obj->type != SyncObject::EVENT) return TRUE_VAL;
        uint32_t action = a[1];
        if (action == 1) { // EVENT_SET
            {
                std::lock_guard<std::mutex> lk(obj->mtx);
                obj->signaled = true;
            }
            if (obj->manual_reset) obj->cv.notify_all();
            else obj->cv.notify_one();
        } else if (action == 2) { // EVENT_RESET
            std::lock_guard<std::mutex> lk(obj->mtx);
            obj->signaled = false;
        } else if (action == 3) { // EVENT_PULSE
            {
                std::lock_guard<std::mutex> lk(obj->mtx);
                obj->signaled = true;
            }
            obj->cv.notify_all();
            {
                std::lock_guard<std::mutex> lk(obj->mtx);
                obj->signaled = false;
            }
        }
        return TRUE_VAL;
    });

    // --- File change notifications (stub) ---
    L.registerApi("coredll.dll", "FindFirstChangeNotificationW", [this](uint32_t* a, int n) -> uint32_t {
        return 0xFFFFFFFF; // INVALID_HANDLE_VALUE
    });
    L.registerApi("coredll.dll", "FindNextChangeNotification", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    // --- GDI Rect functions ---
    L.registerApi("coredll.dll", "SetRectEmpty", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0]) memset((void*)GPTR(a[0]), 0, 16);
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "UnionRect", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1] || !a[2]) return 0;
        int32_t* dst = (int32_t*)GPTR(a[0]);
        int32_t* r1 = (int32_t*)GPTR(a[1]);
        int32_t* r2 = (int32_t*)GPTR(a[2]);
        dst[0] = (r1[0] < r2[0]) ? r1[0] : r2[0];
        dst[1] = (r1[1] < r2[1]) ? r1[1] : r2[1];
        dst[2] = (r1[2] > r2[2]) ? r1[2] : r2[2];
        dst[3] = (r1[3] > r2[3]) ? r1[3] : r2[3];
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "IntersectRect", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1] || !a[2]) return 0;
        int32_t* dst = (int32_t*)GPTR(a[0]);
        int32_t* r1 = (int32_t*)GPTR(a[1]);
        int32_t* r2 = (int32_t*)GPTR(a[2]);
        dst[0] = (r1[0] > r2[0]) ? r1[0] : r2[0];
        dst[1] = (r1[1] > r2[1]) ? r1[1] : r2[1];
        dst[2] = (r1[2] < r2[2]) ? r1[2] : r2[2];
        dst[3] = (r1[3] < r2[3]) ? r1[3] : r2[3];
        return (dst[0] < dst[2] && dst[1] < dst[3]) ? TRUE_VAL : 0;
    });
    L.registerApi("coredll.dll", "CallWindowProcW", [this](uint32_t* a, int n) -> uint32_t {
        if (a[0]) emu_.requestGuestCall(a[0], a[1], a[2], a[3]);
        return 0;
    });
    L.registerApi("coredll.dll", "GetTextMetricsW", [this](uint32_t* a, int n) -> uint32_t {
        if (a[1]) {
            uint32_t* tm = (uint32_t*)GPTR(a[1]);
            memset(tm, 0, 56);
            tm[0] = 16; // tmHeight
            tm[4] = 8;  // tmAveCharWidth
        }
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "CheckRadioButton", [this](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    // --- Winsock stubs ---
    L.registerApi("WS2.dll", "shutdown", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("WS2.dll", "WSAGetLastError", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("WS2.dll", "sendto", [this](uint32_t* a, int n) -> uint32_t { return -1; });
    L.registerApi("WS2.dll", "recvfrom", [this](uint32_t* a, int n) -> uint32_t { return -1; });

    // --- MNSearch_DLL stubs ---
    L.registerApi("MNSearch_DLL.dll", "IS_Create", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_InitEngine", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_ExecuteQuery", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetList", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetListInfo", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetDetail", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetKeyword", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetKey", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetKeyword", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetMode", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetFilter", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetFilterList", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetFilter", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetOption", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_DeleteKey", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SelectionCriteria", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetFacilityList", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetFacilityListScroll", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetFacilityGasList", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetFacilityGasList", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetSubList", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetJmp", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetAdminCode", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetRouteLink", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetUserPoiList", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetJibunKey", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetJibunKeyword", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetJibunKeyword", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_Voice_Name_ExecuteQuery", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_Voice_Jibun_ExecuteQuery", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_Voice_GetList", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_Voice_GetListInfo", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_Voice_Name_GetDetail", [this](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_Voice_Jibun_GetDetail", [this](uint32_t* a, int n) -> uint32_t { return 0; });

    // --- zlib (using Android's built-in zlib) ---
    L.registerApi("zlibce600.dll", "inflateInit_", [this](uint32_t* a, int n) -> uint32_t {
        return -2; // Z_STREAM_ERROR — stub, navi will handle failure
    });
    L.registerApi("zlibce600.dll", "inflate", [this](uint32_t* a, int n) -> uint32_t {
        return -2;
    });
    L.registerApi("zlibce600.dll", "inflateEnd", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });
    L.registerApi("zlibce600.dll", "uncompress", [this](uint32_t* a, int n) -> uint32_t {
        return -2;
    });
    L.registerApi("zlibce600.dll", "crc32", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    // --- Mozen.dll (TTS/TPEG engine) ---
    L.registerApi("Mozen.dll", "?InitMozen@@YAPAXPAX@Z", [this](uint32_t* a, int n) -> uint32_t {
        LOGI("Mozen: InitMozen(0x%X)", a[0]);
        return 0; // NULL = not initialized
    });
    L.registerApi("Mozen.dll", "?SendQueryResult@@YAXHPAXH@Z", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });
    L.registerApi("Mozen.dll", "?TPEG_SendMsg@@YAXHPAXH@Z", [this](uint32_t* a, int n) -> uint32_t {
        return 0;
    });
}

// --- OpenGL ES 1.x stubs (libGLES_CM.dll) ---
static inline float u2f(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }

// GL function pointers loaded at runtime via dlsym (no link-time dependency on GLESv1_CM)
namespace gl1 {
    typedef void (*V_u)(unsigned);
    typedef void (*V_uu)(unsigned, unsigned);
    typedef void (*V_ffff)(float, float, float, float);
    typedef void (*V_uf)(unsigned, float);
    typedef void (*V_uuuu)(unsigned, unsigned, unsigned, unsigned);
    typedef void (*V_ubbb)(unsigned char, unsigned char, unsigned char, unsigned char);
    typedef void (*V_uuuP)(int, unsigned, int, const void*);
    typedef void (*V_uPc)(int, const unsigned*);
    typedef void (*V_b)(unsigned char);
    typedef void (*V_ff)(float, float);
    typedef void (*V_uuu)(unsigned, unsigned, unsigned);
    typedef void (*V_uuuPv)(unsigned, int, unsigned, const void*);
    typedef void (*V)(void);
    typedef void (*V_ffffff)(float, float, float, float, float, float);
    typedef void (*V_uP)(int, unsigned*);
    typedef unsigned (*U)(void);
    typedef void (*V_uPf)(unsigned, float*);
    typedef void (*V_uPi)(unsigned, int*);
    typedef const unsigned char* (*S)(unsigned);
    typedef void (*V_uuPf)(unsigned, unsigned, const float*);
    typedef void (*V_Pf)(const float*);
    typedef void (*V_uuf)(unsigned, unsigned, float);
    typedef void (*V_uuPfv)(unsigned, unsigned, const float*);
    typedef void (*V_uuuPn)(unsigned, int, const void*);
    typedef void (*V_f)(float);
    typedef void (*V_ffff4)(float, float, float, float);
    typedef void (*V_iiii)(int, int, int, int);
    typedef void (*V_uui)(unsigned, unsigned, int);
    typedef void (*V_uuiiiiuuP)(unsigned, int, int, int, int, int, unsigned, unsigned, const void*);
    typedef void (*V_uiiiiiuuP)(unsigned, int, int, int, int, int, unsigned, unsigned, const void*);
    typedef void (*V_fff)(float, float, float);
    typedef void (*V_iiiiuuP)(int, int, int, int, unsigned, unsigned, void*);

    static void* lib = nullptr;
    static V_uf glAlphaFunc;
    static V_uu glBindTexture, glBlendFunc;
    static V_u glClear;
    static V_ffff glClearColor;
    static V_f glClearDepthf;
    static V_ffff glColor4f;
    static V_ubbb glColor4ub;
    static V_uuuP glColorPointer;
    static V_uPc glDeleteTextures;
    static V_u glDepthFunc;
    static V_b glDepthMask;
    static V_ff glDepthRangef;
    static V_u glDisable, glDisableClientState, glEnable, glEnableClientState;
    static V_uuu glDrawArrays;
    static V_uuuPv glDrawElements;
    static V glFinish;
    static V_ffffff glFrustumf, glOrthof;
    static V_uP glGenTextures;
    static U glGetError;
    static V_uPf glGetFloatv;
    static V_uPi glGetIntegerv;
    static S glGetString;
    static V_uu glHint;
    static V_uuPf glLightfv;
    static V glLoadIdentity;
    static V_Pf glLoadMatrixf;
    static V_uuf glMaterialf;
    static V_uuPfv glMaterialfv;
    static V_u glMatrixMode;
    static V_uuuPn glNormalPointer;
    static V glPopMatrix, glPushMatrix;
    static V_ffff glRotatef;
    static V_fff glScalef, glTranslatef;
    static V_iiii glScissor;
    static V_u glShadeModel;
    static V_uuu glStencilFunc;
    static V_uuuP glTexCoordPointer;
    static V_uuf glTexEnvf;
    static V_uui glTexEnvi;
    static V_uuiiiiuuP glTexImage2D;
    static V_uuf glTexParameterf;
    static V_uui glTexParameteri;
    static V_uiiiiiuuP glTexSubImage2D;
    static V_uuuP glVertexPointer;
    static V_iiii glViewport;
    static V_f glPointSize;
    static V_iiiiuuP glReadPixels;
    typedef void (*V_uiuiiiiP)(unsigned, int, unsigned, int, int, int, int, const void*);
    typedef void (*V_uPcf)(unsigned, const float*);
    static V_uiuiiiiP glCompressedTexImage2D;
    static V_uf glFogf;
    static V_uPcf glFogfv;
    static V_u glFrontFace;
    static V_f glLineWidth;
    static V_Pf glMultMatrixf;

    static bool loaded = false;
    static EGLDisplay dpy = EGL_NO_DISPLAY;
    static EGLContext ctx = EGL_NO_CONTEXT;
    static EGLSurface surf = EGL_NO_SURFACE;
    static bool ctx_ready = false;
    static std::mutex px_mutex;
    static std::vector<uint8_t> px_buf;
    static std::atomic<bool> frame_ready{false};
    static int fb_w = 800, fb_h = 480;
    static std::atomic<int> draw_count{0};

    static bool initContext();

    // EGL contexts are bound per thread, so create it on the emu thread at the first GL call
    static void ensureCurrent() {
        static bool tried = false;
        if (tried) return;
        tried = true;
        if (loaded && initContext()) LOGI("GL ES 1.1 pbuffer context ready (%dx%d)", fb_w, fb_h);
        else LOGW("GL ES 1.1 context creation failed: 0x%x", eglGetError());
    }

    static bool load() {
        lib = dlopen("libGLESv1_CM.so", RTLD_NOW);
        if (!lib) return false;
#define L(n) n = (decltype(n))dlsym(lib, #n); if(!n) return false;
        L(glAlphaFunc) L(glBindTexture) L(glBlendFunc) L(glClear)
        L(glClearColor) L(glClearDepthf) L(glColor4f) L(glColor4ub)
        L(glColorPointer) L(glDeleteTextures) L(glDepthFunc) L(glDepthMask)
        L(glDepthRangef) L(glDisable) L(glDisableClientState)
        L(glDrawArrays) L(glDrawElements) L(glEnable) L(glEnableClientState)
        L(glFinish) L(glFrustumf) L(glGenTextures) L(glGetError)
        L(glGetFloatv) L(glGetIntegerv) L(glGetString) L(glHint)
        L(glLightfv) L(glLoadIdentity) L(glLoadMatrixf) L(glMaterialf)
        L(glMaterialfv) L(glMatrixMode) L(glNormalPointer) L(glOrthof)
        L(glPopMatrix) L(glPushMatrix) L(glRotatef) L(glScalef)
        L(glScissor) L(glShadeModel) L(glStencilFunc) L(glTexCoordPointer)
        L(glTexEnvf) L(glTexEnvi) L(glTexImage2D) L(glTexParameterf)
        L(glTexParameteri) L(glTexSubImage2D) L(glTranslatef)
        L(glVertexPointer) L(glViewport) L(glPointSize) L(glReadPixels)
        L(glCompressedTexImage2D) L(glFogf) L(glFogfv) L(glFrontFace)
        L(glLineWidth) L(glMultMatrixf)
#undef L
        loaded = true;
        return true;
    }

    static bool initContext() {
        px_buf.resize(fb_w * fb_h * 4);
        dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (dpy == EGL_NO_DISPLAY) return false;
        EGLint maj, min;
        if (!eglInitialize(dpy, &maj, &min)) return false;
        EGLint cfgA[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES_BIT,
            EGL_RED_SIZE,8, EGL_GREEN_SIZE,8, EGL_BLUE_SIZE,8, EGL_ALPHA_SIZE,8,
            EGL_DEPTH_SIZE,16, EGL_STENCIL_SIZE,8, EGL_NONE };
        EGLConfig cfg; EGLint nc;
        if (!eglChooseConfig(dpy, cfgA, &cfg, 1, &nc) || nc == 0) return false;
        EGLint pbA[] = { EGL_WIDTH, fb_w, EGL_HEIGHT, fb_h, EGL_NONE };
        surf = eglCreatePbufferSurface(dpy, cfg, pbA);
        if (surf == EGL_NO_SURFACE) return false;
        EGLint ctxA[] = { EGL_CONTEXT_CLIENT_VERSION, 1, EGL_NONE };
        ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctxA);
        if (ctx == EGL_NO_CONTEXT) { eglDestroySurface(dpy, surf); return false; }
        if (!eglMakeCurrent(dpy, surf, surf, ctx)) {
            eglDestroyContext(dpy, ctx); eglDestroySurface(dpy, surf); return false;
        }
        ctx_ready = true;
        return true;
    }

    static void logErrors(const char* where) {
        static int logged = 0;
        for (unsigned e; ctx_ready && logged < 30 && (e = glGetError()) != 0; logged++)
            LOGW("GL error 0x%x at %s", e, where);
    }

    static void compressedTexImage2D(unsigned target, int level, unsigned fmt, int w, int h,
                                     int size, const uint8_t* data) {
        static int c = 0;
        if (++c <= 10) LOGI("GL: glCompressedTexImage2D level=%d fmt=0x%x %dx%d size=%d", level, fmt, w, h, size);
        const bool is_pvrtc = fmt >= 0x8C00 && fmt <= 0x8C03;
        if (!is_pvrtc) {
            glCompressedTexImage2D(target, level, fmt, w, h, 0, size, data);
        } else {
            const bool bpp2 = fmt & 1, has_alpha = fmt & 2;
            const bool pot = w > 0 && h > 0 && !(w & (w - 1)) && !(h & (h - 1));
            if (!data || !pot || size < 0 || (size_t)size < pvrtc::dataSize(w, h, bpp2)) {
                LOGW("GL: bad PVRTC upload %dx%d size=%d", w, h, size);
                return;
            }
            auto px = pvrtc::decode(data, w, h, bpp2);
            if (!has_alpha) for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
            glTexImage2D(target, level, 0x1908, w, h, 0, 0x1908, 0x1401, px.data());
        }
        logErrors("glCompressedTexImage2D");
    }

    static void readback() {
        if (!ctx_ready) return;
        static std::vector<uint8_t> raw(fb_w * fb_h * 4);
        glReadPixels(0, 0, fb_w, fb_h, 0x1908, 0x1401, raw.data());
        const size_t stride = fb_w * 4;
        static int rc = 0;
        if (++rc <= 5 || rc % 100 == 0) {
            size_t lit = 0;
            for (size_t i = 0; i < raw.size(); i += 4) lit += (raw[i] | raw[i + 1] | raw[i + 2]) != 0;
            LOGI("GL: frame #%d non-black pixels: %zu/%d", rc, lit, fb_w * fb_h);
        }
        std::lock_guard<std::mutex> lk(px_mutex);
        // glReadPixels is bottom-up; the display texture is top-down
        for (int y = 0; y < fb_h; y++)
            memcpy(&px_buf[y * stride], &raw[(fb_h - 1 - y) * stride], stride);
        frame_ready.store(true, std::memory_order_release);
    }
}

uint8_t* WinCEApi::getGLFrame(int* w, int* h) {
    if (!gl1::frame_ready.load(std::memory_order_acquire)) return nullptr;
    std::lock_guard<std::mutex> lk(gl1::px_mutex);
    *w = gl1::fb_w;
    *h = gl1::fb_h;
    gl1::frame_ready.store(false, std::memory_order_release);
    return gl1::px_buf.data();
}

void WinCEApi::registerOpenGL() {
    auto& L = loader_;

    if (gl1::load()) LOGI("GLES1 functions loaded via dlsym");
    else LOGW("Failed to load libGLESv1_CM.so via dlsym");

#define GL_FWD(name, call) \
    L.registerApi("libGLES_CM.dll", #name, [this](uint32_t* a, int n) -> uint32_t { \
        gl1::ensureCurrent(); if (gl1::name) { call; } return 0; \
    })

    GL_FWD(glAlphaFunc, gl1::glAlphaFunc(a[0], u2f(a[1])));
    GL_FWD(glBindTexture, gl1::glBindTexture(a[0], a[1]));
    GL_FWD(glBlendFunc, gl1::glBlendFunc(a[0], a[1]));
    L.registerApi("libGLES_CM.dll", "glClear", [this](uint32_t* a, int n) -> uint32_t {
        gl1::ensureCurrent();
        static int c = 0; if (++c <= 3) LOGI("GL: glClear(0x%x) #%d", a[0], c);
        if (gl1::glClear) gl1::glClear(a[0]); return 0;
    });
    GL_FWD(glClearColor, gl1::glClearColor(u2f(a[0]), u2f(a[1]), u2f(a[2]), u2f(a[3])));
    GL_FWD(glClearDepthf, gl1::glClearDepthf(u2f(a[0])));
    GL_FWD(glColor4f, gl1::glColor4f(u2f(a[0]), u2f(a[1]), u2f(a[2]), u2f(a[3])));
    GL_FWD(glColor4ub, gl1::glColor4ub(a[0]&0xFF, a[1]&0xFF, a[2]&0xFF, a[3]&0xFF));
    GL_FWD(glColorPointer, gl1::glColorPointer(a[0], a[1], a[2], (const void*)GPTR(a[3])));
    GL_FWD(glDeleteTextures, gl1::glDeleteTextures(a[0], (const unsigned*)GPTR(a[1])));
    GL_FWD(glDepthFunc, gl1::glDepthFunc(a[0]));
    GL_FWD(glDepthMask, gl1::glDepthMask(a[0]));
    GL_FWD(glDepthRangef, gl1::glDepthRangef(u2f(a[0]), u2f(a[1])));
    GL_FWD(glDisable, gl1::glDisable(a[0]));
    GL_FWD(glDisableClientState, gl1::glDisableClientState(a[0]));

    L.registerApi("libGLES_CM.dll", "glDrawArrays", [this](uint32_t* a, int n) -> uint32_t {
        gl1::ensureCurrent();
        int c = ++gl1::draw_count;
        if (c <= 3) LOGI("GL: glDrawArrays(0x%x,%d,%d) #%d", a[0],a[1],a[2],c);
        if (gl1::glDrawArrays) gl1::glDrawArrays(a[0], a[1], a[2]);
        return 0;
    });
    L.registerApi("libGLES_CM.dll", "glDrawElements", [this](uint32_t* a, int n) -> uint32_t {
        gl1::ensureCurrent();
        int c = ++gl1::draw_count;
        if (c <= 3) LOGI("GL: glDrawElements(0x%x,%d,0x%x) #%d", a[0],a[1],a[2],c);
        if (gl1::glDrawElements) gl1::glDrawElements(a[0], a[1], a[2], (const void*)GPTR(a[3]));
        return 0;
    });

    GL_FWD(glEnable, gl1::glEnable(a[0]));
    GL_FWD(glEnableClientState, gl1::glEnableClientState(a[0]));
    GL_FWD(glFinish, gl1::glFinish());
    GL_FWD(glFrustumf, gl1::glFrustumf(u2f(a[0]), u2f(a[1]), u2f(a[2]), u2f(a[3]), u2f(a[4]), u2f(a[5])));

    L.registerApi("libGLES_CM.dll", "glGenTextures", [this](uint32_t* a, int n) -> uint32_t {
        gl1::ensureCurrent();
        if (gl1::glGenTextures) gl1::glGenTextures(a[0], (unsigned*)GPTR(a[1]));
        return 0;
    });
    L.registerApi("libGLES_CM.dll", "glGetError", [this](uint32_t* a, int n) -> uint32_t {
        gl1::ensureCurrent();
        return gl1::glGetError ? gl1::glGetError() : 0;
    });
    GL_FWD(glGetFloatv, gl1::glGetFloatv(a[0], (float*)GPTR(a[1])));
    GL_FWD(glGetIntegerv, gl1::glGetIntegerv(a[0], (int*)GPTR(a[1])));
    L.registerApi("libGLES_CM.dll", "glGetString", [this](uint32_t* a, int n) -> uint32_t {
        gl1::ensureCurrent();
        if (!gl1::glGetString) return 0;
        const char* s = (const char*)gl1::glGetString(a[0]);
        if (!s) s = "";
        size_t len = strlen(s) + 1;
        uint32_t addr = emu_.guestAlloc(len);
        if (!addr) {
            // Fallback: use a small static guest buffer
            static uint32_t fallback = 0;
            if (!fallback) fallback = emu_.guestAlloc(256);
            if (fallback) { memcpy(GPTR(fallback), s, std::min(len, (size_t)255)); ((char*)GPTR(fallback))[255] = 0; }
            return fallback;
        }
        memcpy(GPTR(addr), s, len);
        return addr;
    });
    GL_FWD(glHint, gl1::glHint(a[0], a[1]));
    GL_FWD(glLightfv, gl1::glLightfv(a[0], a[1], (const float*)GPTR(a[2])));
    GL_FWD(glLoadIdentity, gl1::glLoadIdentity());
    GL_FWD(glLoadMatrixf, gl1::glLoadMatrixf((const float*)GPTR(a[0])));
    GL_FWD(glMaterialf, gl1::glMaterialf(a[0], a[1], u2f(a[2])));
    GL_FWD(glMaterialfv, gl1::glMaterialfv(a[0], a[1], (const float*)GPTR(a[2])));
    GL_FWD(glMatrixMode, gl1::glMatrixMode(a[0]));
    GL_FWD(glNormalPointer, gl1::glNormalPointer(a[0], a[1], (const void*)GPTR(a[2])));
    GL_FWD(glOrthof, gl1::glOrthof(u2f(a[0]), u2f(a[1]), u2f(a[2]), u2f(a[3]), u2f(a[4]), u2f(a[5])));
    GL_FWD(glPopMatrix, gl1::glPopMatrix());
    GL_FWD(glPushMatrix, gl1::glPushMatrix());
    GL_FWD(glRotatef, gl1::glRotatef(u2f(a[0]), u2f(a[1]), u2f(a[2]), u2f(a[3])));
    GL_FWD(glScalef, gl1::glScalef(u2f(a[0]), u2f(a[1]), u2f(a[2])));
    GL_FWD(glScissor, gl1::glScissor(a[0], a[1], a[2], a[3]));
    GL_FWD(glShadeModel, gl1::glShadeModel(a[0]));
    GL_FWD(glStencilFunc, gl1::glStencilFunc(a[0], a[1], a[2]));
    GL_FWD(glTexCoordPointer, gl1::glTexCoordPointer(a[0], a[1], a[2], (const void*)GPTR(a[3])));
    GL_FWD(glTexEnvf, gl1::glTexEnvf(a[0], a[1], u2f(a[2])));
    GL_FWD(glTexEnvi, gl1::glTexEnvi(a[0], a[1], a[2]));
    L.registerApi("libGLES_CM.dll", "glTexImage2D", [this](uint32_t* a, int n) -> uint32_t {
        gl1::ensureCurrent();
        static int c = 0;
        if (++c <= 10) LOGI("GL: glTexImage2D level=%d ifmt=0x%x %dx%d fmt=0x%x type=0x%x", a[1], a[2], a[3], a[4], a[6], a[7]);
        if (gl1::glTexImage2D) gl1::glTexImage2D(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], (const void*)GPTR(a[8]));
        gl1::logErrors("glTexImage2D");
        return 0;
    });
    L.registerApi("libGLES_CM.dll", "glCompressedTexImage2D", [this](uint32_t* a, int n) -> uint32_t {
        gl1::ensureCurrent();
        if (gl1::loaded) gl1::compressedTexImage2D(a[0], a[1], a[2], a[3], a[4], a[6], GPTR(a[7]));
        return 0;
    });
    // Every ES 1.1 texture parameter is an enum or boolean, which the fixed-point entry point passes unscaled
    L.registerApi("libGLES_CM.dll", "glTexParameterx", [this](uint32_t* a, int n) -> uint32_t {
        gl1::ensureCurrent();
        if (gl1::glTexParameteri) gl1::glTexParameteri(a[0], a[1], a[2]);
        return 0;
    });
    GL_FWD(glFogf, gl1::glFogf(a[0], u2f(a[1])));
    GL_FWD(glFogfv, gl1::glFogfv(a[0], (const float*)GPTR(a[1])));
    GL_FWD(glFrontFace, gl1::glFrontFace(a[0]));
    GL_FWD(glLineWidth, gl1::glLineWidth(u2f(a[0])));
    GL_FWD(glMultMatrixf, gl1::glMultMatrixf((const float*)GPTR(a[0])));
    GL_FWD(glReadPixels, gl1::glReadPixels(a[0], a[1], a[2], a[3], a[4], a[5], GPTR(a[6])));
    GL_FWD(glTexParameterf, gl1::glTexParameterf(a[0], a[1], u2f(a[2])));
    GL_FWD(glTexParameteri, gl1::glTexParameteri(a[0], a[1], a[2]));
    GL_FWD(glTexSubImage2D, gl1::glTexSubImage2D(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], (const void*)GPTR(a[8])));
    GL_FWD(glTranslatef, gl1::glTranslatef(u2f(a[0]), u2f(a[1]), u2f(a[2])));
    GL_FWD(glVertexPointer, gl1::glVertexPointer(a[0], a[1], a[2], (const void*)GPTR(a[3])));
    L.registerApi("libGLES_CM.dll", "glViewport", [this](uint32_t* a, int n) -> uint32_t {
        gl1::ensureCurrent();
        static int c = 0; if (++c <= 5) LOGI("GL: glViewport(%d,%d,%d,%d)", a[0], a[1], a[2], a[3]);
        if (gl1::glViewport) gl1::glViewport(a[0], a[1], a[2], a[3]);
        return 0;
    });
    GL_FWD(glPointSize, gl1::glPointSize(u2f(a[0])));

    L.registerApi("libGLES_CM.dll", "eglSwapBuffers", [this](uint32_t* a, int n) -> uint32_t {
        gl1::ensureCurrent();
        static int sc = 0; if (++sc <= 5) LOGI("GL: eglSwapBuffers #%d (draws=%d)", sc, gl1::draw_count.load());
        gl1::logErrors("eglSwapBuffers");
        gl1::readback();
        gl1::draw_count.store(0);
        return 1;
    });

    // The guest sees one display/config/surface/context, each with handle 1, all backed by our pbuffer
#define EGL_CONST(name, value) \
    L.registerApi("libGLES_CM.dll", #name, [](uint32_t*, int) -> uint32_t { \
        LOGI("EGL: " #name); return value; \
    })
    EGL_CONST(eglGetDisplay, 1);
    EGL_CONST(eglCreateContext, 1);
    EGL_CONST(eglCreateWindowSurface, 1);
    EGL_CONST(eglMakeCurrent, 1);
#undef EGL_CONST
    L.registerApi("libGLES_CM.dll", "eglGetError", [](uint32_t*, int) -> uint32_t { return EGL_SUCCESS; });
    L.registerApi("libGLES_CM.dll", "eglInitialize", [this](uint32_t* a, int n) -> uint32_t {
        LOGI("EGL: eglInitialize");
        if (a[1]) GU32(a[1]) = 1;
        if (a[2]) GU32(a[2]) = 1;
        return 1;
    });
    auto one_config = [this](uint32_t configs, uint32_t size, uint32_t num) -> uint32_t {
        if (configs && size) GU32(configs) = 1;
        if (num) GU32(num) = 1;
        return 1;
    };
    L.registerApi("libGLES_CM.dll", "eglGetConfigs", [one_config](uint32_t* a, int n) -> uint32_t {
        LOGI("EGL: eglGetConfigs");
        return one_config(a[1], a[2], a[3]);
    });
    L.registerApi("libGLES_CM.dll", "eglChooseConfig", [one_config](uint32_t* a, int n) -> uint32_t {
        LOGI("EGL: eglChooseConfig");
        return one_config(a[2], a[3], a[4]);
    });

#undef GL_FWD
}

void WinCEApi::runPendingThreads() {
    while (!pending_threads_.empty()) {
        auto t = pending_threads_.front();
        pending_threads_.erase(pending_threads_.begin());
        // Allocate a separate 64KB stack for this thread
        uint32_t thread_stack = emu_.guestAlloc(0x10000);
        uint32_t thread_sp = thread_stack ? (thread_stack + 0x10000 - 16) : 0;
        LOGI("Running queued thread: start=0x%08X param=0x%08X handle=0x%X sp=0x%08X",
             t.startAddr, t.param, t.handle, thread_sp);
        emu_.requestGuestCall(t.startAddr, t.param, 0, 0, 0, thread_sp);
    }
}
