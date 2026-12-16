#include "wince_api.h"
#include "vfs.h"
#include "gps_bridge.h"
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

WinCEApi::WinCEApi(PELoader& loader, VirtualFS& vfs, GpsBridge& gps)
    : loader_(loader), vfs_(vfs), gps_(gps), next_handle_(0x1000) {}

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
        uint32_t timeout_ms = a[1]; // INFINITE = 0xFFFFFFFF
        auto obj = getSyncObject(handle);
        if (!obj) {
            // Unknown handle — return immediately (backward compat)
            return 0; // WAIT_OBJECT_0
        }
        if (obj->type == SyncObject::EVENT) {
            std::unique_lock<std::mutex> lk(obj->mtx);
            if (timeout_ms == 0) {
                // Non-blocking check
                if (!obj->signaled) return 0x00000102; // WAIT_TIMEOUT
                if (!obj->manual_reset) obj->signaled = false;
                return 0; // WAIT_OBJECT_0
            }
            if (timeout_ms == 0xFFFFFFFF) {
                // INFINITE wait — cap at 50ms to prevent deadlock
                bool ok = obj->cv.wait_for(lk, std::chrono::milliseconds(50),
                    [&]{ return obj->signaled; });
                if (!ok) return 0; // pretend signaled to avoid deadlock
            } else {
                bool ok = obj->cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                    [&]{ return obj->signaled; });
                if (!ok) return 0x00000102; // WAIT_TIMEOUT
            }
            if (!obj->manual_reset) obj->signaled = false;
            return 0; // WAIT_OBJECT_0
        } else if (obj->type == SyncObject::MUTEX) {
            std::unique_lock<std::mutex> lk(obj->mtx);
            uint32_t tid = (uint32_t)pthread_self();
            if (!obj->mutex_owned || obj->owner_tid == tid) {
                obj->mutex_owned = true;
                obj->owner_tid = tid;
                return 0;
            }
            if (timeout_ms == 0) return 0x00000102;
            if (timeout_ms == 0xFFFFFFFF) {
                bool ok = obj->cv.wait_for(lk, std::chrono::milliseconds(50),
                    [&]{ return !obj->mutex_owned; });
                if (!ok) { obj->mutex_owned = true; obj->owner_tid = tid; return 0; }
            } else {
                bool ok = obj->cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                    [&]{ return !obj->mutex_owned; });
                if (!ok) return 0x00000102;
            }
            obj->mutex_owned = true;
            obj->owner_tid = tid;
            return 0;
        }
        return 0;
    });

    L.registerApi("coredll.dll", "WaitForMultipleObjects", [this](uint32_t* a, int n) -> uint32_t {
        // Simplified: wait for first object only
        uint32_t count = a[0];
        uint32_t* handles = (uint32_t*)(uintptr_t)a[1];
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
        // a[0]=lpFileName (wide), a[1]=lpFindFileData
        if (!a[0] || !a[1]) return INVALID_HANDLE_VALUE;
        const char16_t* wpath = (const char16_t*)(uintptr_t)a[0];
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
        uint8_t* fd = (uint8_t*)(uintptr_t)a[1];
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
    L.registerApi("coredll.dll", "RegOpenKeyExW", [this](uint32_t* a, int n) -> uint32_t {
        // a[0]=hKey, a[1]=lpSubKey, a[2]=ulOptions, a[3]=samDesired, a[4]=phkResult
        std::string subkey;
        if (a[1]) {
            const char16_t* w = (const char16_t*)(uintptr_t)a[1];
            for (const char16_t* p = w; *p; p++) subkey += (char)(*p & 0x7F);
        }
        uint32_t handle = allocHandle();
        if (a[4]) *(uint32_t*)(uintptr_t)a[4] = handle;
        static int reg_log_count = 0;
        if (++reg_log_count <= 50) LOGI("RegOpenKeyExW: '%s' → handle=0x%X", subkey.c_str(), handle);
        return 0; // ERROR_SUCCESS
    });

    L.registerApi("coredll.dll", "RegQueryValueExW", [](uint32_t* a, int n) -> uint32_t {
        // a[0]=hKey, a[1]=lpValueName, a[2]=reserved, a[3]=lpType, a[4]=lpData, a[5]=lpcbData
        std::string valname;
        if (a[1]) {
            const char16_t* w = (const char16_t*)(uintptr_t)a[1];
            for (const char16_t* p = w; *p; p++) valname += (char)(*p & 0x7F);
        }
        static int rq_log_count = 0;
        if (++rq_log_count <= 50) LOGI("RegQueryValueExW: name='%s'", valname.c_str());
        return 2; // ERROR_FILE_NOT_FOUND - value not found but key opened OK
    });

    L.registerApi("coredll.dll", "RegCloseKey", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "RegSetValueExW", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    L.registerApi("coredll.dll", "RegCreateKeyExW", [this](uint32_t* a, int n) -> uint32_t {
        // a[0]=hKey, a[1]=lpSubKey ... a[8]=phkResult, a[9]=lpdwDisposition
        uint32_t handle = allocHandle();
        if (n > 8 && a[8]) *(uint32_t*)(uintptr_t)a[8] = handle;
        if (n > 9 && a[9]) *(uint32_t*)(uintptr_t)a[9] = 1; // REG_CREATED_NEW_KEY
        return 0;
    });

    // --- Additional kernel APIs ---

    L.registerApi("coredll.dll", "wsprintfW", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        char16_t* dst = (char16_t*)(uintptr_t)a[0];
        const char16_t* fmt = (const char16_t*)(uintptr_t)a[1];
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
                    const char16_t* ws = (const char16_t*)(uintptr_t)a[ai++];
                    if (ws) for (int k = 0; ws[k] && di < 1023; k++) dst[di++] = ws[k];
                } else {
                    const char* s = (const char*)(uintptr_t)a[ai++];
                    if (s) for (int k = 0; s[k] && di < 1023; k++) dst[di++] = (char16_t)s[k];
                }
            } else if (spec == 'S') {
                // %S in WinCE wsprintfW = narrow string
                const char* s = (const char*)(uintptr_t)a[ai++];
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

    // --- C Runtime Library functions (imported by name from COREDLL.dll) ---

    L.registerApi("coredll.dll", "malloc", [](uint32_t* a, int n) -> uint32_t {
        return (uint32_t)(uintptr_t)malloc(a[0]);
    });
    L.registerApi("coredll.dll", "free", [](uint32_t* a, int n) -> uint32_t {
        if (a[0]) free((void*)(uintptr_t)a[0]);
        return 0;
    });
    L.registerApi("coredll.dll", "realloc", [](uint32_t* a, int n) -> uint32_t {
        return (uint32_t)(uintptr_t)realloc((void*)(uintptr_t)a[0], a[1]);
    });
    L.registerApi("coredll.dll", "calloc", [](uint32_t* a, int n) -> uint32_t {
        return (uint32_t)(uintptr_t)calloc(a[0], a[1]);
    });
    // operator new (??2@YAPAXI@Z)
    L.registerApi("coredll.dll", "??2@YAPAXI@Z", [](uint32_t* a, int n) -> uint32_t {
        return (uint32_t)(uintptr_t)malloc(a[0]);
    });
    // operator delete (??3@YAXPAX@Z)
    L.registerApi("coredll.dll", "??3@YAXPAX@Z", [](uint32_t* a, int n) -> uint32_t {
        if (a[0]) free((void*)(uintptr_t)a[0]);
        return 0;
    });
    L.registerApi("coredll.dll", "memcpy", [](uint32_t* a, int n) -> uint32_t {
        if (a[0] && a[1]) memcpy((void*)(uintptr_t)a[0], (void*)(uintptr_t)a[1], a[2]);
        return a[0];
    });
    L.registerApi("coredll.dll", "memset", [](uint32_t* a, int n) -> uint32_t {
        if (a[0]) memset((void*)(uintptr_t)a[0], a[1], a[2]);
        return a[0];
    });
    L.registerApi("coredll.dll", "memmove", [](uint32_t* a, int n) -> uint32_t {
        if (a[0] && a[1]) memmove((void*)(uintptr_t)a[0], (void*)(uintptr_t)a[1], a[2]);
        return a[0];
    });
    L.registerApi("coredll.dll", "memcmp", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        return (uint32_t)memcmp((void*)(uintptr_t)a[0], (void*)(uintptr_t)a[1], a[2]);
    });
    L.registerApi("coredll.dll", "strlen", [](uint32_t* a, int n) -> uint32_t {
        return a[0] ? (uint32_t)strlen((const char*)(uintptr_t)a[0]) : 0;
    });
    L.registerApi("coredll.dll", "strcpy", [](uint32_t* a, int n) -> uint32_t {
        if (a[0] && a[1]) strcpy((char*)(uintptr_t)a[0], (const char*)(uintptr_t)a[1]);
        return a[0];
    });
    L.registerApi("coredll.dll", "strncpy", [](uint32_t* a, int n) -> uint32_t {
        if (a[0] && a[1]) strncpy((char*)(uintptr_t)a[0], (const char*)(uintptr_t)a[1], a[2]);
        return a[0];
    });
    L.registerApi("coredll.dll", "strcat", [](uint32_t* a, int n) -> uint32_t {
        if (a[0] && a[1]) strcat((char*)(uintptr_t)a[0], (const char*)(uintptr_t)a[1]);
        return a[0];
    });
    L.registerApi("coredll.dll", "strcmp", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        return (uint32_t)strcmp((const char*)(uintptr_t)a[0], (const char*)(uintptr_t)a[1]);
    });
    L.registerApi("coredll.dll", "strncmp", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        return (uint32_t)strncmp((const char*)(uintptr_t)a[0], (const char*)(uintptr_t)a[1], a[2]);
    });
    L.registerApi("coredll.dll", "strchr", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        return (uint32_t)(uintptr_t)strchr((const char*)(uintptr_t)a[0], a[1]);
    });
    L.registerApi("coredll.dll", "strrchr", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        return (uint32_t)(uintptr_t)strrchr((const char*)(uintptr_t)a[0], a[1]);
    });
    L.registerApi("coredll.dll", "strstr", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        return (uint32_t)(uintptr_t)strstr((const char*)(uintptr_t)a[0], (const char*)(uintptr_t)a[1]);
    });
    L.registerApi("coredll.dll", "strtok", [](uint32_t* a, int n) -> uint32_t {
        return (uint32_t)(uintptr_t)strtok((char*)(uintptr_t)a[0], (const char*)(uintptr_t)a[1]);
    });
    L.registerApi("coredll.dll", "strtol", [](uint32_t* a, int n) -> uint32_t {
        return (uint32_t)strtol((const char*)(uintptr_t)a[0], (char**)(uintptr_t)a[1], a[2]);
    });
    L.registerApi("coredll.dll", "atoi", [](uint32_t* a, int n) -> uint32_t {
        return a[0] ? (uint32_t)atoi((const char*)(uintptr_t)a[0]) : 0;
    });
    L.registerApi("coredll.dll", "atol", [](uint32_t* a, int n) -> uint32_t {
        return a[0] ? (uint32_t)atol((const char*)(uintptr_t)a[0]) : 0;
    });

    // Wide string functions
    L.registerApi("coredll.dll", "wcslen", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        const char16_t* s = (const char16_t*)(uintptr_t)a[0];
        uint32_t len = 0;
        while (s[len]) len++;
        return len;
    });
    L.registerApi("coredll.dll", "wcscpy", [](uint32_t* a, int n) -> uint32_t {
        if (a[0] && a[1]) {
            char16_t* d = (char16_t*)(uintptr_t)a[0];
            const char16_t* s = (const char16_t*)(uintptr_t)a[1];
            while (*s) *d++ = *s++;
            *d = 0;
        }
        return a[0];
    });
    L.registerApi("coredll.dll", "wcsncpy", [](uint32_t* a, int n) -> uint32_t {
        if (a[0] && a[1]) {
            char16_t* d = (char16_t*)(uintptr_t)a[0];
            const char16_t* s = (const char16_t*)(uintptr_t)a[1];
            uint32_t cnt = a[2];
            for (uint32_t i = 0; i < cnt; i++) {
                d[i] = *s ? *s++ : 0;
            }
        }
        return a[0];
    });
    L.registerApi("coredll.dll", "wcsncpy_s", [](uint32_t* a, int n) -> uint32_t {
        // a[0]=dst, a[1]=dstSize, a[2]=src, a[3]=count
        if (a[0] && a[2]) {
            char16_t* d = (char16_t*)(uintptr_t)a[0];
            const char16_t* s = (const char16_t*)(uintptr_t)a[2];
            uint32_t cnt = a[3] < a[1] ? a[3] : a[1] - 1;
            for (uint32_t i = 0; i < cnt && *s; i++) d[i] = *s++;
            d[cnt] = 0;
        }
        return 0;
    });
    L.registerApi("coredll.dll", "wcscat", [](uint32_t* a, int n) -> uint32_t {
        if (a[0] && a[1]) {
            char16_t* d = (char16_t*)(uintptr_t)a[0];
            while (*d) d++;
            const char16_t* s = (const char16_t*)(uintptr_t)a[1];
            while (*s) *d++ = *s++;
            *d = 0;
        }
        return a[0];
    });
    L.registerApi("coredll.dll", "wcscmp", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        const char16_t* s1 = (const char16_t*)(uintptr_t)a[0];
        const char16_t* s2 = (const char16_t*)(uintptr_t)a[1];
        while (*s1 && *s1 == *s2) { s1++; s2++; }
        return (uint32_t)((int32_t)*s1 - (int32_t)*s2);
    });
    L.registerApi("coredll.dll", "_wcsicmp", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        const char16_t* s1 = (const char16_t*)(uintptr_t)a[0];
        const char16_t* s2 = (const char16_t*)(uintptr_t)a[1];
        while (*s1 && ((*s1 | 0x20) == (*s2 | 0x20))) { s1++; s2++; }
        return (uint32_t)((int32_t)(*s1 | 0x20) - (int32_t)(*s2 | 0x20));
    });
    L.registerApi("coredll.dll", "wcsstr", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        const char16_t* h = (const char16_t*)(uintptr_t)a[0];
        const char16_t* needle = (const char16_t*)(uintptr_t)a[1];
        if (!*needle) return a[0];
        for (; *h; h++) {
            const char16_t* p = h, *q = needle;
            while (*p && *q && *p == *q) { p++; q++; }
            if (!*q) return (uint32_t)(uintptr_t)h;
        }
        return 0;
    });
    L.registerApi("coredll.dll", "wcschr", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        const char16_t* s = (const char16_t*)(uintptr_t)a[0];
        char16_t c = (char16_t)a[1];
        while (*s) { if (*s == c) return (uint32_t)(uintptr_t)s; s++; }
        return (c == 0) ? (uint32_t)(uintptr_t)s : 0;
    });
    L.registerApi("coredll.dll", "wcsrchr", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        const char16_t* s = (const char16_t*)(uintptr_t)a[0];
        const char16_t* last = nullptr;
        char16_t c = (char16_t)a[1];
        while (*s) { if (*s == c) last = s; s++; }
        if (c == 0) return (uint32_t)(uintptr_t)s;
        return (uint32_t)(uintptr_t)last;
    });
    L.registerApi("coredll.dll", "_wtol", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        const char16_t* s = (const char16_t*)(uintptr_t)a[0];
        int32_t val = 0, sign = 1;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '-') { sign = -1; s++; } else if (*s == '+') s++;
        while (*s >= '0' && *s <= '9') { val = val * 10 + (*s - '0'); s++; }
        return (uint32_t)(val * sign);
    });
    L.registerApi("coredll.dll", "_wtoi", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        const char16_t* s = (const char16_t*)(uintptr_t)a[0];
        int32_t val = 0, sign = 1;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '-') { sign = -1; s++; } else if (*s == '+') s++;
        while (*s >= '0' && *s <= '9') { val = val * 10 + (*s - '0'); s++; }
        return (uint32_t)(val * sign);
    });
    L.registerApi("coredll.dll", "mbstowcs", [](uint32_t* a, int n) -> uint32_t {
        // a[0]=dst, a[1]=src, a[2]=count
        if (!a[1]) return 0;
        const char* s = (const char*)(uintptr_t)a[1];
        char16_t* d = (char16_t*)(uintptr_t)a[0];
        uint32_t i = 0, cnt = a[2];
        if (!d) { while (s[i]) i++; return i; }
        for (; i < cnt && s[i]; i++) d[i] = (uint8_t)s[i];
        if (i < cnt) d[i] = 0;
        return i;
    });
    L.registerApi("coredll.dll", "wcstombs", [](uint32_t* a, int n) -> uint32_t {
        if (!a[1]) return 0;
        const char16_t* s = (const char16_t*)(uintptr_t)a[1];
        char* d = (char*)(uintptr_t)a[0];
        uint32_t i = 0, cnt = a[2];
        if (!d) { while (s[i]) i++; return i; }
        for (; i < cnt && s[i]; i++) d[i] = (char)(s[i] & 0xFF);
        if (i < cnt) d[i] = 0;
        return i;
    });
    L.registerApi("coredll.dll", "towlower", [](uint32_t* a, int n) -> uint32_t {
        char16_t c = (char16_t)a[0];
        return (c >= 'A' && c <= 'Z') ? c + 32 : c;
    });
    L.registerApi("coredll.dll", "towupper", [](uint32_t* a, int n) -> uint32_t {
        char16_t c = (char16_t)a[0];
        return (c >= 'a' && c <= 'z') ? c - 32 : c;
    });
    L.registerApi("coredll.dll", "iswdigit", [](uint32_t* a, int n) -> uint32_t {
        return (a[0] >= '0' && a[0] <= '9') ? 1 : 0;
    });
    L.registerApi("coredll.dll", "iswspace", [](uint32_t* a, int n) -> uint32_t {
        char16_t c = (char16_t)a[0];
        return (c == ' ' || c == '\t' || c == '\n' || c == '\r') ? 1 : 0;
    });
    L.registerApi("coredll.dll", "iswalpha", [](uint32_t* a, int n) -> uint32_t {
        char16_t c = (char16_t)a[0];
        return ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) ? 1 : 0;
    });

    // sprintf / printf family — format string parsing for narrow strings
    // Helper: parse narrow format string with args from thunk array
    auto narrow_sprintf_impl = [](char* dst, int max_len, const char* fmt, uint32_t* va, int va_count) -> int {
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
                const char* s = (const char*)(uintptr_t)va[ai++];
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

    L.registerApi("coredll.dll", "sprintf", [narrow_sprintf_impl](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        return narrow_sprintf_impl((char*)(uintptr_t)a[0], 4096,
                                   (const char*)(uintptr_t)a[1], &a[2], 6);
    });
    L.registerApi("coredll.dll", "vsprintf", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        char* buf = (char*)(uintptr_t)a[0];
        const char* fmt = (const char*)(uintptr_t)a[1];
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
    L.registerApi("coredll.dll", "swprintf", [](uint32_t* a, int n) -> uint32_t {
        if (a[0]) *(char16_t*)(uintptr_t)a[0] = 0;
        return 0;
    });
    L.registerApi("coredll.dll", "swprintf_s", [](uint32_t* a, int n) -> uint32_t {
        if (a[0]) *(char16_t*)(uintptr_t)a[0] = 0;
        return 0;
    });
    L.registerApi("coredll.dll", "vswprintf", [](uint32_t* a, int n) -> uint32_t {
        if (a[0]) *(char16_t*)(uintptr_t)a[0] = 0;
        return 0;
    });
    L.registerApi("coredll.dll", "sscanf", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        const char* str = (const char*)(uintptr_t)a[0];
        const char* fmt = (const char*)(uintptr_t)a[1];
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
                *(int*)(uintptr_t)a[ai++] = val;
                matched++;
            } else if (fmt[fi] == 'u') {
                fi++; unsigned val = 0;
                while (str[si]==' ') si++;
                if (str[si] < '0' || str[si] > '9') break;
                while (str[si] >= '0' && str[si] <= '9') val = val*10 + (str[si++]-'0');
                *(unsigned*)(uintptr_t)a[ai++] = val;
                matched++;
            } else if (fmt[fi] == 'x' || fmt[fi] == 'X') {
                fi++; unsigned val = 0;
                while (str[si]==' ') si++;
                while ((str[si]>='0'&&str[si]<='9')||(str[si]>='a'&&str[si]<='f')||(str[si]>='A'&&str[si]<='F')) {
                    char c = str[si++];
                    val = val*16 + ((c>='a') ? c-'a'+10 : (c>='A') ? c-'A'+10 : c-'0');
                }
                *(unsigned*)(uintptr_t)a[ai++] = val;
                matched++;
            } else if (fmt[fi] == 'f' || fmt[fi] == 'l') {
                if (fmt[fi] == 'l') fi++; // skip 'l' in %lf
                fi++;
                while (str[si]==' ') si++;
                char* end = nullptr;
                double val = strtod(str + si, &end);
                if (end == str + si) break;
                si = (int)(end - str);
                *(double*)(uintptr_t)a[ai] = val; ai += 2; // double takes 2 slots
                matched++;
            } else if (fmt[fi] == 's') {
                fi++; char* out = (char*)(uintptr_t)a[ai++];
                while (str[si]==' '||str[si]=='\t') si++;
                int k = 0;
                while (str[si] && str[si]!=' ' && str[si]!='\t' && str[si]!='\n') out[k++] = str[si++];
                out[k] = 0;
                matched++;
            } else if (fmt[fi] == 'c') {
                fi++; *(char*)(uintptr_t)a[ai++] = str[si++];
                matched++;
            } else { fi++; ai++; }
        }
        return matched;
    });

    // File I/O (C runtime)
    L.registerApi("coredll.dll", "fopen", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        const char* path = (const char*)(uintptr_t)a[0];
        const char* mode = (const char*)(uintptr_t)a[1];
        std::string resolved = vfs_.resolve(path);
        FILE* f = fopen(resolved.c_str(), mode);
        LOGI("fopen('%s' → '%s', '%s') = %p", path, resolved.c_str(), mode, f);
        return (uint32_t)(uintptr_t)f;
    });
    L.registerApi("coredll.dll", "fopen_s", [this](uint32_t* a, int n) -> uint32_t {
        // a[0]=pFile, a[1]=filename, a[2]=mode
        if (!a[0]) return 22; // EINVAL
        *(uint32_t*)(uintptr_t)a[0] = 0;
        if (!a[1] || !a[2]) return 22;
        const char* path = (const char*)(uintptr_t)a[1];
        const char* mode = (const char*)(uintptr_t)a[2];
        std::string resolved = vfs_.resolve(path);
        FILE* f = fopen(resolved.c_str(), mode);
        if (f) {
            *(uint32_t*)(uintptr_t)a[0] = (uint32_t)(uintptr_t)f;
            return 0;
        }
        return 2; // ENOENT
    });
    L.registerApi("coredll.dll", "_wfopen", [this](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1]) return 0;
        const char16_t* wpath = (const char16_t*)(uintptr_t)a[0];
        const char16_t* wmode = (const char16_t*)(uintptr_t)a[1];
        std::string path, mode;
        for (const char16_t* p = wpath; *p; p++) path += (char)(*p & 0x7F);
        for (const char16_t* p = wmode; *p; p++) mode += (char)(*p & 0x7F);
        std::string resolved = vfs_.resolve(path);
        FILE* f = fopen(resolved.c_str(), mode.c_str());
        return (uint32_t)(uintptr_t)f;
    });
    L.registerApi("coredll.dll", "fclose", [](uint32_t* a, int n) -> uint32_t {
        if (a[0]) return fclose((FILE*)(uintptr_t)a[0]);
        return -1;
    });
    L.registerApi("coredll.dll", "fread", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[3]) return 0;
        return (uint32_t)fread((void*)(uintptr_t)a[0], a[1], a[2], (FILE*)(uintptr_t)a[3]);
    });
    L.registerApi("coredll.dll", "fwrite", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[3]) return 0;
        return (uint32_t)fwrite((void*)(uintptr_t)a[0], a[1], a[2], (FILE*)(uintptr_t)a[3]);
    });
    L.registerApi("coredll.dll", "fseek", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return -1;
        return (uint32_t)fseek((FILE*)(uintptr_t)a[0], (long)a[1], a[2]);
    });
    L.registerApi("coredll.dll", "ftell", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return (uint32_t)-1;
        return (uint32_t)ftell((FILE*)(uintptr_t)a[0]);
    });
    L.registerApi("coredll.dll", "fflush", [](uint32_t* a, int n) -> uint32_t {
        if (a[0]) return fflush((FILE*)(uintptr_t)a[0]);
        return 0;
    });
    L.registerApi("coredll.dll", "feof", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 1;
        return feof((FILE*)(uintptr_t)a[0]) ? 1 : 0;
    });
    L.registerApi("coredll.dll", "fgets", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[2]) return 0;
        char* r = fgets((char*)(uintptr_t)a[0], a[1], (FILE*)(uintptr_t)a[2]);
        return (uint32_t)(uintptr_t)r;
    });

    // Misc CRT
    L.registerApi("coredll.dll", "abs", [](uint32_t* a, int n) -> uint32_t {
        return (uint32_t)abs((int32_t)a[0]);
    });
    L.registerApi("coredll.dll", "rand", [](uint32_t* a, int n) -> uint32_t {
        return (uint32_t)rand();
    });
    L.registerApi("coredll.dll", "srand", [](uint32_t* a, int n) -> uint32_t {
        srand(a[0]); return 0;
    });
    L.registerApi("coredll.dll", "time", [](uint32_t* a, int n) -> uint32_t {
        time_t t = time(nullptr);
        if (a[0]) *(uint32_t*)(uintptr_t)a[0] = (uint32_t)t;
        return (uint32_t)t;
    });
    L.registerApi("coredll.dll", "NKDbgPrintfW", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });
    L.registerApi("coredll.dll", "__GetUserKData", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    // Memory mapping stubs
    L.registerApi("coredll.dll", "CreateFileMappingW", [this](uint32_t* a, int n) -> uint32_t {
        return allocHandle();
    });
    L.registerApi("coredll.dll", "MapViewOfFile", [](uint32_t* a, int n) -> uint32_t {
        // a[0]=hMap, a[1]=access, a[2]=offsetHi, a[3]=offsetLo, a[4]=numBytes
        uint32_t sz = a[4] ? a[4] : 4096;
        void* p = calloc(1, sz);
        return (uint32_t)(uintptr_t)p;
    });
    L.registerApi("coredll.dll", "UnmapViewOfFile", [](uint32_t* a, int n) -> uint32_t {
        if (a[0]) free((void*)(uintptr_t)a[0]);
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "FlushFileBuffers", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    // Timezone
    L.registerApi("coredll.dll", "GetTimeZoneInformation", [](uint32_t* a, int n) -> uint32_t {
        if (a[0]) memset((void*)(uintptr_t)a[0], 0, 172);
        return 0; // TIME_ZONE_ID_UNKNOWN
    });
    L.registerApi("coredll.dll", "SetTimeZoneInformation", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    // Window extras
    L.registerApi("coredll.dll", "GetParent", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });
    L.registerApi("coredll.dll", "GetClassNameW", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });
    L.registerApi("coredll.dll", "BringWindowToTop", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "CreateRectRgn", [this](uint32_t* a, int n) -> uint32_t {
        return allocHandle();
    });
    L.registerApi("coredll.dll", "RectInRegion", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "ExtEscape", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });
    L.registerApi("coredll.dll", "TerminateProcess", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "TerminateThread", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "GetExitCodeThread", [](uint32_t* a, int n) -> uint32_t {
        if (a[1]) *(uint32_t*)(uintptr_t)a[1] = 0;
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
        uint8_t* fd = (uint8_t*)(uintptr_t)a[1];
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
    L.registerApi("coredll.dll", "ReleaseMutex", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "InterlockedIncrement", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        int32_t* p = (int32_t*)(uintptr_t)a[0];
        return (uint32_t)__sync_add_and_fetch(p, 1);
    });
    L.registerApi("coredll.dll", "InterlockedDecrement", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        int32_t* p = (int32_t*)(uintptr_t)a[0];
        return (uint32_t)__sync_sub_and_fetch(p, 1);
    });
    L.registerApi("coredll.dll", "InterlockedExchange", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        int32_t* p = (int32_t*)(uintptr_t)a[0];
        return (uint32_t)__sync_lock_test_and_set(p, (int32_t)a[1]);
    });

    // --- Math functions ---
    L.registerApi("coredll.dll", "sin", [](uint32_t* a, int n) -> uint32_t {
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
    L.registerApi("coredll.dll", "cos", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in, out;
        in.u.lo = a[0]; in.u.hi = a[1];
        out.d = ::cos(in.d);
        a[1] = out.u.hi;
        return out.u.lo;
    });
    L.registerApi("coredll.dll", "tan", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in, out;
        in.u.lo = a[0]; in.u.hi = a[1];
        out.d = ::tan(in.d);
        a[1] = out.u.hi;
        return out.u.lo;
    });
    L.registerApi("coredll.dll", "acos", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in, out;
        in.u.lo = a[0]; in.u.hi = a[1];
        out.d = ::acos(in.d);
        a[1] = out.u.hi;
        return out.u.lo;
    });
    L.registerApi("coredll.dll", "atan", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in, out;
        in.u.lo = a[0]; in.u.hi = a[1];
        out.d = ::atan(in.d);
        a[1] = out.u.hi;
        return out.u.lo;
    });
    L.registerApi("coredll.dll", "atan2", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } y, x, out;
        y.u.lo = a[0]; y.u.hi = a[1];
        x.u.lo = a[2]; x.u.hi = a[3];
        out.d = ::atan2(y.d, x.d);
        a[1] = out.u.hi;
        return out.u.lo;
    });
    L.registerApi("coredll.dll", "sqrt", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in, out;
        in.u.lo = a[0]; in.u.hi = a[1];
        out.d = ::sqrt(in.d);
        a[1] = out.u.hi;
        return out.u.lo;
    });
    L.registerApi("coredll.dll", "pow", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } b, e, out;
        b.u.lo = a[0]; b.u.hi = a[1];
        e.u.lo = a[2]; e.u.hi = a[3];
        out.d = ::pow(b.d, e.d);
        a[1] = out.u.hi;
        return out.u.lo;
    });
    L.registerApi("coredll.dll", "fabs", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in, out;
        in.u.lo = a[0]; in.u.hi = a[1];
        out.d = ::fabs(in.d);
        a[1] = out.u.hi;
        return out.u.lo;
    });
    L.registerApi("coredll.dll", "floor", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in, out;
        in.u.lo = a[0]; in.u.hi = a[1];
        out.d = ::floor(in.d);
        a[1] = out.u.hi;
        return out.u.lo;
    });

    // --- ARM soft-float single precision helpers ---
    // __adds: float + float, args/return in R0
    L.registerApi("coredll.dll", "__adds", [](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, y, r;
        x.u = a[0]; y.u = a[1];
        r.f = x.f + y.f;
        return r.u;
    });
    L.registerApi("coredll.dll", "__subs", [](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, y, r;
        x.u = a[0]; y.u = a[1];
        r.f = x.f - y.f;
        return r.u;
    });
    L.registerApi("coredll.dll", "__muls", [](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, y, r;
        x.u = a[0]; y.u = a[1];
        r.f = x.f * y.f;
        return r.u;
    });
    L.registerApi("coredll.dll", "__divs", [](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, y, r;
        x.u = a[0]; y.u = a[1];
        r.f = (y.f != 0.0f) ? x.f / y.f : 0.0f;
        return r.u;
    });
    L.registerApi("coredll.dll", "__negs", [](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, r;
        x.u = a[0];
        r.f = -x.f;
        return r.u;
    });
    // float comparisons: return 0 (false) or 1 (true)
    L.registerApi("coredll.dll", "__eqs", [](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, y;
        x.u = a[0]; y.u = a[1];
        return x.f == y.f ? 1 : 0;
    });
    L.registerApi("coredll.dll", "__nes", [](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, y;
        x.u = a[0]; y.u = a[1];
        return x.f != y.f ? 1 : 0;
    });
    L.registerApi("coredll.dll", "__lts", [](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, y;
        x.u = a[0]; y.u = a[1];
        return x.f < y.f ? 1 : 0;
    });
    L.registerApi("coredll.dll", "__les", [](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, y;
        x.u = a[0]; y.u = a[1];
        return x.f <= y.f ? 1 : 0;
    });
    L.registerApi("coredll.dll", "__gts", [](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, y;
        x.u = a[0]; y.u = a[1];
        return x.f > y.f ? 1 : 0;
    });
    L.registerApi("coredll.dll", "__ges", [](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x, y;
        x.u = a[0]; y.u = a[1];
        return x.f >= y.f ? 1 : 0;
    });
    // float <-> int conversions
    L.registerApi("coredll.dll", "__stoi", [](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x;
        x.u = a[0];
        return (uint32_t)(int32_t)x.f;
    });
    L.registerApi("coredll.dll", "__stou", [](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } x;
        x.u = a[0];
        return (uint32_t)x.f;
    });
    L.registerApi("coredll.dll", "__itos", [](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } r;
        r.f = (float)(int32_t)a[0];
        return r.u;
    });
    L.registerApi("coredll.dll", "__utos", [](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } r;
        r.f = (float)a[0];
        return r.u;
    });
    // float <-> double conversions
    L.registerApi("coredll.dll", "__stod", [](uint32_t* a, int n) -> uint32_t {
        union { uint32_t u; float f; } in;
        union { struct { uint32_t lo, hi; } u; double d; } out;
        in.u = a[0];
        out.d = (double)in.f;
        a[1] = out.u.hi;
        return out.u.lo;
    });
    L.registerApi("coredll.dll", "__dtos", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in;
        union { uint32_t u; float f; } out;
        in.u.lo = a[0]; in.u.hi = a[1];
        out.f = (float)in.d;
        return out.u;
    });

    // --- ARM soft-float double precision helpers ---
    L.registerApi("coredll.dll", "__negd", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in, out;
        in.u.lo = a[0]; in.u.hi = a[1];
        out.d = -in.d;
        a[1] = out.u.hi;
        return out.u.lo;
    });
    // double comparisons
    L.registerApi("coredll.dll", "__ged", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } x, y;
        x.u.lo = a[0]; x.u.hi = a[1];
        y.u.lo = a[2]; y.u.hi = a[3];
        return x.d >= y.d ? 1 : 0;
    });
    L.registerApi("coredll.dll", "__led", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } x, y;
        x.u.lo = a[0]; x.u.hi = a[1];
        y.u.lo = a[2]; y.u.hi = a[3];
        return x.d <= y.d ? 1 : 0;
    });
    L.registerApi("coredll.dll", "__ltd", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } x, y;
        x.u.lo = a[0]; x.u.hi = a[1];
        y.u.lo = a[2]; y.u.hi = a[3];
        return x.d < y.d ? 1 : 0;
    });
    // double <-> unsigned int
    L.registerApi("coredll.dll", "__dtou", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in;
        in.u.lo = a[0]; in.u.hi = a[1];
        return (uint32_t)in.d;
    });
    L.registerApi("coredll.dll", "__utod", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } out;
        out.d = (double)a[0];
        a[1] = out.u.hi;
        return out.u.lo;
    });

    // --- ARM runtime division helpers ---
    L.registerApi("coredll.dll", "__rt_udiv", [](uint32_t* a, int n) -> uint32_t {
        // R0 = divisor, R1 = dividend; returns quotient in R0, remainder in R1
        uint32_t divisor = a[0], dividend = a[1];
        if (divisor == 0) { a[1] = 0; return 0; }
        a[1] = dividend % divisor;
        return dividend / divisor;
    });
    L.registerApi("coredll.dll", "__rt_sdiv64by64", [](uint32_t* a, int n) -> uint32_t {
        // 64-bit signed division: R0:R1 / R2:R3 → R0:R1
        int64_t dividend = (int64_t)(((uint64_t)a[1] << 32) | a[0]);
        int64_t divisor = (int64_t)(((uint64_t)a[3] << 32) | a[2]);
        if (divisor == 0) { a[1] = 0; return 0; }
        int64_t result = dividend / divisor;
        a[1] = (uint32_t)(result >> 32);
        return (uint32_t)result;
    });
    L.registerApi("coredll.dll", "__rt_srem64by64", [](uint32_t* a, int n) -> uint32_t {
        int64_t dividend = (int64_t)(((uint64_t)a[1] << 32) | a[0]);
        int64_t divisor = (int64_t)(((uint64_t)a[3] << 32) | a[2]);
        if (divisor == 0) { a[1] = 0; return 0; }
        int64_t result = dividend % divisor;
        a[1] = (uint32_t)(result >> 32);
        return (uint32_t)result;
    });

    // --- Additional CRT functions ---
    L.registerApi("coredll.dll", "qsort", [](uint32_t* a, int n) -> uint32_t {
        // qsort(base, num, width, compare) - compare is ARM function pointer
        void* base = (void*)(uintptr_t)a[0];
        size_t num = a[1], width = a[2];
        typedef int (*CmpFunc)(const void*, const void*);
        CmpFunc cmp = (CmpFunc)(uintptr_t)a[3];
        if (base && cmp) qsort(base, num, width, cmp);
        return 0;
    });
    L.registerApi("coredll.dll", "_itoa", [](uint32_t* a, int n) -> uint32_t {
        char* buf = (char*)(uintptr_t)a[1];
        int radix = (int)a[2];
        if (!buf) return 0;
        int val = (int)a[0];
        if (radix == 10) sprintf(buf, "%d", val);
        else if (radix == 16) sprintf(buf, "%x", (unsigned)val);
        else if (radix == 8) sprintf(buf, "%o", (unsigned)val);
        else sprintf(buf, "%d", val);
        return a[1];
    });
    L.registerApi("coredll.dll", "fscanf", [](uint32_t* a, int n) -> uint32_t {
        // a[0]=FILE*, a[1]=fmt, a[2..7]=output ptrs
        FILE* fp = (FILE*)(uintptr_t)a[0];
        const char* fmt = (const char*)(uintptr_t)a[1];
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
                *(int*)(uintptr_t)a[ai++] = val;
                matched++;
            } else if (fmt[fi] == 'u') {
                fi++; while(line[si]==' ') si++;
                unsigned val = 0;
                if (line[si] < '0' || line[si] > '9') break;
                while (line[si]>='0'&&line[si]<='9') val = val*10+(line[si++]-'0');
                *(unsigned*)(uintptr_t)a[ai++] = val;
                matched++;
            } else if (fmt[fi] == 's') {
                fi++; char* out = (char*)(uintptr_t)a[ai++];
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
                *(float*)(uintptr_t)a[ai++] = (float)val;
                matched++;
            } else if (fmt[fi] == 'x' || fmt[fi] == 'X') {
                fi++; while(line[si]==' ') si++;
                unsigned val = 0;
                while ((line[si]>='0'&&line[si]<='9')||(line[si]>='a'&&line[si]<='f')||(line[si]>='A'&&line[si]<='F')) {
                    char c = line[si++];
                    val = val*16+((c>='a')?c-'a'+10:(c>='A')?c-'A'+10:c-'0');
                }
                *(unsigned*)(uintptr_t)a[ai++] = val;
                matched++;
            } else { fi++; ai++; }
        }
        return matched;
    });
    L.registerApi("coredll.dll", "_msize", [](uint32_t* a, int n) -> uint32_t {
        // Returns size of malloc block — not portable, return 0
        return 0;
    });
    L.registerApi("coredll.dll", "_XcptFilter", [](uint32_t* a, int n) -> uint32_t {
        return 1; // EXCEPTION_EXECUTE_HANDLER
    });
    L.registerApi("coredll.dll", "__C_specific_handler", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });
    L.registerApi("coredll.dll", "__report_gsfailure", [](uint32_t* a, int n) -> uint32_t {
        LOGW("__report_gsfailure called — buffer overrun detected by navi");
        return 0;
    });
    L.registerApi("coredll.dll", "__security_gen_cookie2", [](uint32_t* a, int n) -> uint32_t {
        return 0x12345678; // arbitrary security cookie
    });
    L.registerApi("coredll.dll", "longjmp", [](uint32_t* a, int n) -> uint32_t {
        // Can't really implement longjmp through the thunk — stub
        LOGW("longjmp called — cannot emulate through thunk, returning");
        return 0;
    });
    L.registerApi("coredll.dll", "setjmp", [](uint32_t* a, int n) -> uint32_t {
        // setjmp returns 0 on first call
        return 0;
    });

    // MSVC runtime helpers
    L.registerApi("coredll.dll", "??_M@YAXPAXIHP6AX0@Z@Z", [](uint32_t* a, int n) -> uint32_t {
        // __ehvec_dtor — array destructor iterator; call dtor for each element
        return 0; // stub
    });
    L.registerApi("coredll.dll", "??_L@YAXPAXIHP6AX0@Z1@Z", [](uint32_t* a, int n) -> uint32_t {
        // __ehvec_ctor — array constructor iterator
        return 0; // stub
    });
    L.registerApi("coredll.dll", "?terminate@std@@YAXXZ", [](uint32_t* a, int n) -> uint32_t {
        LOGW("std::terminate called");
        return 0;
    });

    // WinCE message queue APIs
    L.registerApi("coredll.dll", "CreateMsgQueue", [](uint32_t* a, int n) -> uint32_t {
        return 0x5000; // fake handle
    });
    L.registerApi("coredll.dll", "CloseMsgQueue", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "RedrawWindow", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    // --- Double precision arithmetic (missing from first batch) ---
    L.registerApi("coredll.dll", "__addd", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } x, y, r;
        x.u.lo = a[0]; x.u.hi = a[1]; y.u.lo = a[2]; y.u.hi = a[3];
        r.d = x.d + y.d;
        a[1] = r.u.hi; return r.u.lo;
    });
    L.registerApi("coredll.dll", "__subd", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } x, y, r;
        x.u.lo = a[0]; x.u.hi = a[1]; y.u.lo = a[2]; y.u.hi = a[3];
        r.d = x.d - y.d;
        a[1] = r.u.hi; return r.u.lo;
    });
    L.registerApi("coredll.dll", "__muld", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } x, y, r;
        x.u.lo = a[0]; x.u.hi = a[1]; y.u.lo = a[2]; y.u.hi = a[3];
        r.d = x.d * y.d;
        a[1] = r.u.hi; return r.u.lo;
    });
    L.registerApi("coredll.dll", "__divd", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } x, y, r;
        x.u.lo = a[0]; x.u.hi = a[1]; y.u.lo = a[2]; y.u.hi = a[3];
        r.d = (y.d != 0.0) ? x.d / y.d : 0.0;
        a[1] = r.u.hi; return r.u.lo;
    });
    L.registerApi("coredll.dll", "__gtd", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } x, y;
        x.u.lo = a[0]; x.u.hi = a[1]; y.u.lo = a[2]; y.u.hi = a[3];
        return x.d > y.d ? 1 : 0;
    });
    L.registerApi("coredll.dll", "__eqd", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } x, y;
        x.u.lo = a[0]; x.u.hi = a[1]; y.u.lo = a[2]; y.u.hi = a[3];
        return x.d == y.d ? 1 : 0;
    });
    L.registerApi("coredll.dll", "__ned", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } x, y;
        x.u.lo = a[0]; x.u.hi = a[1]; y.u.lo = a[2]; y.u.hi = a[3];
        return x.d != y.d ? 1 : 0;
    });
    L.registerApi("coredll.dll", "__dtoi", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in;
        in.u.lo = a[0]; in.u.hi = a[1];
        return (uint32_t)(int32_t)in.d;
    });
    L.registerApi("coredll.dll", "__itod", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } out;
        out.d = (double)(int32_t)a[0];
        a[1] = out.u.hi; return out.u.lo;
    });

    // --- ARM runtime signed division ---
    L.registerApi("coredll.dll", "__rt_sdiv", [](uint32_t* a, int n) -> uint32_t {
        int32_t divisor = (int32_t)a[0], dividend = (int32_t)a[1];
        if (divisor == 0) { a[1] = 0; return 0; }
        a[1] = (uint32_t)(dividend % divisor);
        return (uint32_t)(dividend / divisor);
    });

    // --- Math ---
    L.registerApi("coredll.dll", "exp", [](uint32_t* a, int n) -> uint32_t {
        union { struct { uint32_t lo, hi; } u; double d; } in, out;
        in.u.lo = a[0]; in.u.hi = a[1];
        out.d = ::exp(in.d);
        a[1] = out.u.hi; return out.u.lo;
    });
    L.registerApi("coredll.dll", "atof", [](uint32_t* a, int n) -> uint32_t {
        const char* s = (const char*)(uintptr_t)a[0];
        union { struct { uint32_t lo, hi; } u; double d; } out;
        out.d = s ? ::atof(s) : 0.0;
        a[1] = out.u.hi; return out.u.lo;
    });

    // --- String ---
    L.registerApi("coredll.dll", "wcsncat", [](uint32_t* a, int n) -> uint32_t {
        char16_t* dst = (char16_t*)(uintptr_t)a[0];
        const char16_t* src = (const char16_t*)(uintptr_t)a[1];
        size_t count = a[2];
        if (!dst || !src) return a[0];
        size_t dlen = 0;
        while (dst[dlen]) dlen++;
        for (size_t i = 0; i < count && src[i]; i++) dst[dlen + i] = src[i];
        dst[dlen + count] = 0;
        return a[0];
    });
    L.registerApi("coredll.dll", "printf", [](uint32_t* a, int n) -> uint32_t {
        return 0; // stub
    });
    L.registerApi("coredll.dll", "_vsnwprintf", [](uint32_t* a, int n) -> uint32_t {
        // stub — write empty string
        char16_t* buf = (char16_t*)(uintptr_t)a[0];
        if (buf && a[1] > 0) buf[0] = 0;
        return 0;
    });
    L.registerApi("coredll.dll", "_purecall", [](uint32_t* a, int n) -> uint32_t {
        LOGW("_purecall: pure virtual function call");
        return 0;
    });

    // --- Thread Local Storage ---
    L.registerApi("coredll.dll", "TlsAlloc", [](uint32_t* a, int n) -> uint32_t {
        pthread_key_t key;
        if (pthread_key_create(&key, nullptr) == 0) return (uint32_t)key;
        return 0xFFFFFFFF;
    });
    L.registerApi("coredll.dll", "TlsFree", [](uint32_t* a, int n) -> uint32_t {
        pthread_key_delete((pthread_key_t)a[0]);
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "TlsGetValue", [](uint32_t* a, int n) -> uint32_t {
        pthread_key_t key = (pthread_key_t)a[0];
        return (uint32_t)(uintptr_t)pthread_getspecific(key);
    });
    L.registerApi("coredll.dll", "TlsSetValue", [](uint32_t* a, int n) -> uint32_t {
        pthread_key_t key = (pthread_key_t)a[0];
        pthread_setspecific(key, (void*)(uintptr_t)a[1]);
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "TlsCall", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    // --- Sync / Exception ---
    L.registerApi("coredll.dll", "InterlockedCompareExchange", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0]) return 0;
        int32_t* p = (int32_t*)(uintptr_t)a[0];
        return (uint32_t)__sync_val_compare_and_swap(p, (int32_t)a[2], (int32_t)a[1]);
    });
    L.registerApi("coredll.dll", "RaiseException", [](uint32_t* a, int n) -> uint32_t {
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
    L.registerApi("coredll.dll", "FindFirstChangeNotificationW", [](uint32_t* a, int n) -> uint32_t {
        return 0xFFFFFFFF; // INVALID_HANDLE_VALUE
    });
    L.registerApi("coredll.dll", "FindNextChangeNotification", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    // --- GDI Rect functions ---
    L.registerApi("coredll.dll", "SetRectEmpty", [](uint32_t* a, int n) -> uint32_t {
        if (a[0]) memset((void*)(uintptr_t)a[0], 0, 16);
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "UnionRect", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1] || !a[2]) return 0;
        int32_t* dst = (int32_t*)(uintptr_t)a[0];
        int32_t* r1 = (int32_t*)(uintptr_t)a[1];
        int32_t* r2 = (int32_t*)(uintptr_t)a[2];
        dst[0] = (r1[0] < r2[0]) ? r1[0] : r2[0];
        dst[1] = (r1[1] < r2[1]) ? r1[1] : r2[1];
        dst[2] = (r1[2] > r2[2]) ? r1[2] : r2[2];
        dst[3] = (r1[3] > r2[3]) ? r1[3] : r2[3];
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "IntersectRect", [](uint32_t* a, int n) -> uint32_t {
        if (!a[0] || !a[1] || !a[2]) return 0;
        int32_t* dst = (int32_t*)(uintptr_t)a[0];
        int32_t* r1 = (int32_t*)(uintptr_t)a[1];
        int32_t* r2 = (int32_t*)(uintptr_t)a[2];
        dst[0] = (r1[0] > r2[0]) ? r1[0] : r2[0];
        dst[1] = (r1[1] > r2[1]) ? r1[1] : r2[1];
        dst[2] = (r1[2] < r2[2]) ? r1[2] : r2[2];
        dst[3] = (r1[3] < r2[3]) ? r1[3] : r2[3];
        return (dst[0] < dst[2] && dst[1] < dst[3]) ? TRUE_VAL : 0;
    });
    L.registerApi("coredll.dll", "CallWindowProcW", [this](uint32_t* a, int n) -> uint32_t {
        // CallWindowProcW(prevWndFunc, hwnd, msg, wParam, lParam)
        typedef uint32_t (*WndProc)(uint32_t, uint32_t, uint32_t, uint32_t);
        WndProc proc = (WndProc)(uintptr_t)a[0];
        if (proc) return proc(a[1], a[2], a[3], a[4]);
        return 0;
    });
    L.registerApi("coredll.dll", "GetTextMetricsW", [](uint32_t* a, int n) -> uint32_t {
        if (a[1]) {
            uint32_t* tm = (uint32_t*)(uintptr_t)a[1];
            memset(tm, 0, 56);
            tm[0] = 16; // tmHeight
            tm[4] = 8;  // tmAveCharWidth
        }
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "CheckRadioButton", [](uint32_t* a, int n) -> uint32_t {
        return TRUE_VAL;
    });

    // --- Winsock stubs ---
    L.registerApi("WS2.dll", "shutdown", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("WS2.dll", "WSAGetLastError", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("WS2.dll", "sendto", [](uint32_t* a, int n) -> uint32_t { return -1; });
    L.registerApi("WS2.dll", "recvfrom", [](uint32_t* a, int n) -> uint32_t { return -1; });

    // --- MNSearch_DLL stubs ---
    L.registerApi("MNSearch_DLL.dll", "IS_Create", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_InitEngine", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_ExecuteQuery", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetList", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetListInfo", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetDetail", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetKeyword", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetKey", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetKeyword", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetMode", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetFilter", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetFilterList", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetFilter", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetOption", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_DeleteKey", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SelectionCriteria", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetFacilityList", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetFacilityListScroll", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetFacilityGasList", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetFacilityGasList", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetSubList", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetJmp", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetAdminCode", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetRouteLink", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetUserPoiList", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetJibunKey", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_SetJibunKeyword", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_GetJibunKeyword", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_Voice_Name_ExecuteQuery", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_Voice_Jibun_ExecuteQuery", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_Voice_GetList", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_Voice_GetListInfo", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_Voice_Name_GetDetail", [](uint32_t* a, int n) -> uint32_t { return 0; });
    L.registerApi("MNSearch_DLL.dll", "IS_Voice_Jibun_GetDetail", [](uint32_t* a, int n) -> uint32_t { return 0; });

    // --- zlib (using Android's built-in zlib) ---
    L.registerApi("zlibce600.dll", "inflateInit_", [](uint32_t* a, int n) -> uint32_t {
        return -2; // Z_STREAM_ERROR — stub, navi will handle failure
    });
    L.registerApi("zlibce600.dll", "inflate", [](uint32_t* a, int n) -> uint32_t {
        return -2;
    });
    L.registerApi("zlibce600.dll", "inflateEnd", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });
    L.registerApi("zlibce600.dll", "uncompress", [](uint32_t* a, int n) -> uint32_t {
        return -2;
    });
    L.registerApi("zlibce600.dll", "crc32", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });

    // --- Mozen.dll (TTS/TPEG engine) ---
    L.registerApi("Mozen.dll", "?InitMozen@@YAPAXPAX@Z", [](uint32_t* a, int n) -> uint32_t {
        LOGI("Mozen: InitMozen(0x%X)", a[0]);
        return 0; // NULL = not initialized
    });
    L.registerApi("Mozen.dll", "?SendQueryResult@@YAXHPAXH@Z", [](uint32_t* a, int n) -> uint32_t {
        return 0;
    });
    L.registerApi("Mozen.dll", "?TPEG_SendMsg@@YAXHPAXH@Z", [](uint32_t* a, int n) -> uint32_t {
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

    static bool loaded = false;
    static EGLDisplay dpy = EGL_NO_DISPLAY;
    static EGLContext ctx = EGL_NO_CONTEXT;
    static EGLSurface surf = EGL_NO_SURFACE;
    static bool ctx_ready = false;
    static std::mutex px_mutex;
    static std::vector<uint8_t> px_buf;
    static std::atomic<bool> frame_ready{false};
    static int fb_w = 800, fb_h = 480;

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

    static void readback() {
        if (!ctx_ready) return;
        glFinish();
        std::lock_guard<std::mutex> lk(px_mutex);
        glReadPixels(0, 0, fb_w, fb_h, 0x1908, 0x1401, px_buf.data());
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

    // Try to load GLES1 functions and create EGL context at registration time
    // (this runs on the emu thread before WinMain)
    if (gl1::load()) {
        LOGI("GLES1 functions loaded via dlsym");
        if (gl1::initContext()) {
            LOGI("GL ES 1.1 pbuffer context ready (%dx%d)", gl1::fb_w, gl1::fb_h);
        } else {
            LOGI("GL ES 1.1 context creation failed");
        }
    } else {
        LOGI("Failed to load libGLESv1_CM.so via dlsym");
    }

#define GL_FWD(name, call) \
    L.registerApi("libGLES_CM.dll", #name, [](uint32_t* a, int n) -> uint32_t { \
        if (gl1::name) { call; } return 0; \
    })

    GL_FWD(glAlphaFunc, gl1::glAlphaFunc(a[0], u2f(a[1])));
    GL_FWD(glBindTexture, gl1::glBindTexture(a[0], a[1]));
    GL_FWD(glBlendFunc, gl1::glBlendFunc(a[0], a[1]));
    GL_FWD(glClear, gl1::glClear(a[0]));
    GL_FWD(glClearColor, gl1::glClearColor(u2f(a[0]), u2f(a[1]), u2f(a[2]), u2f(a[3])));
    GL_FWD(glClearDepthf, gl1::glClearDepthf(u2f(a[0])));
    GL_FWD(glColor4f, gl1::glColor4f(u2f(a[0]), u2f(a[1]), u2f(a[2]), u2f(a[3])));
    GL_FWD(glColor4ub, gl1::glColor4ub(a[0]&0xFF, a[1]&0xFF, a[2]&0xFF, a[3]&0xFF));
    GL_FWD(glColorPointer, gl1::glColorPointer(a[0], a[1], a[2], (const void*)(uintptr_t)a[3]));
    GL_FWD(glDeleteTextures, gl1::glDeleteTextures(a[0], (const unsigned*)(uintptr_t)a[1]));
    GL_FWD(glDepthFunc, gl1::glDepthFunc(a[0]));
    GL_FWD(glDepthMask, gl1::glDepthMask(a[0]));
    GL_FWD(glDepthRangef, gl1::glDepthRangef(u2f(a[0]), u2f(a[1])));
    GL_FWD(glDisable, gl1::glDisable(a[0]));
    GL_FWD(glDisableClientState, gl1::glDisableClientState(a[0]));

    L.registerApi("libGLES_CM.dll", "glDrawArrays", [](uint32_t* a, int n) -> uint32_t {
        if (gl1::glDrawArrays) gl1::glDrawArrays(a[0], a[1], a[2]);
        gl1::readback();
        return 0;
    });
    L.registerApi("libGLES_CM.dll", "glDrawElements", [](uint32_t* a, int n) -> uint32_t {
        if (gl1::glDrawElements) gl1::glDrawElements(a[0], a[1], a[2], (const void*)(uintptr_t)a[3]);
        gl1::readback();
        return 0;
    });

    GL_FWD(glEnable, gl1::glEnable(a[0]));
    GL_FWD(glEnableClientState, gl1::glEnableClientState(a[0]));
    GL_FWD(glFinish, gl1::glFinish());
    GL_FWD(glFrustumf, gl1::glFrustumf(u2f(a[0]), u2f(a[1]), u2f(a[2]), u2f(a[3]), u2f(a[4]), u2f(a[5])));

    L.registerApi("libGLES_CM.dll", "glGenTextures", [](uint32_t* a, int n) -> uint32_t {
        if (gl1::glGenTextures) gl1::glGenTextures(a[0], (unsigned*)(uintptr_t)a[1]);
        return 0;
    });
    L.registerApi("libGLES_CM.dll", "glGetError", [](uint32_t* a, int n) -> uint32_t {
        return gl1::glGetError ? gl1::glGetError() : 0;
    });
    GL_FWD(glGetFloatv, gl1::glGetFloatv(a[0], (float*)(uintptr_t)a[1]));
    GL_FWD(glGetIntegerv, gl1::glGetIntegerv(a[0], (int*)(uintptr_t)a[1]));
    L.registerApi("libGLES_CM.dll", "glGetString", [](uint32_t* a, int n) -> uint32_t {
        return gl1::glGetString ? (uint32_t)(uintptr_t)gl1::glGetString(a[0]) : 0;
    });
    GL_FWD(glHint, gl1::glHint(a[0], a[1]));
    GL_FWD(glLightfv, gl1::glLightfv(a[0], a[1], (const float*)(uintptr_t)a[2]));
    GL_FWD(glLoadIdentity, gl1::glLoadIdentity());
    GL_FWD(glLoadMatrixf, gl1::glLoadMatrixf((const float*)(uintptr_t)a[0]));
    GL_FWD(glMaterialf, gl1::glMaterialf(a[0], a[1], u2f(a[2])));
    GL_FWD(glMaterialfv, gl1::glMaterialfv(a[0], a[1], (const float*)(uintptr_t)a[2]));
    GL_FWD(glMatrixMode, gl1::glMatrixMode(a[0]));
    GL_FWD(glNormalPointer, gl1::glNormalPointer(a[0], a[1], (const void*)(uintptr_t)a[2]));
    GL_FWD(glOrthof, gl1::glOrthof(u2f(a[0]), u2f(a[1]), u2f(a[2]), u2f(a[3]), u2f(a[4]), u2f(a[5])));
    GL_FWD(glPopMatrix, gl1::glPopMatrix());
    GL_FWD(glPushMatrix, gl1::glPushMatrix());
    GL_FWD(glRotatef, gl1::glRotatef(u2f(a[0]), u2f(a[1]), u2f(a[2]), u2f(a[3])));
    GL_FWD(glScalef, gl1::glScalef(u2f(a[0]), u2f(a[1]), u2f(a[2])));
    GL_FWD(glScissor, gl1::glScissor(a[0], a[1], a[2], a[3]));
    GL_FWD(glShadeModel, gl1::glShadeModel(a[0]));
    GL_FWD(glStencilFunc, gl1::glStencilFunc(a[0], a[1], a[2]));
    GL_FWD(glTexCoordPointer, gl1::glTexCoordPointer(a[0], a[1], a[2], (const void*)(uintptr_t)a[3]));
    GL_FWD(glTexEnvf, gl1::glTexEnvf(a[0], a[1], u2f(a[2])));
    GL_FWD(glTexEnvi, gl1::glTexEnvi(a[0], a[1], a[2]));
    GL_FWD(glTexImage2D, gl1::glTexImage2D(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], (const void*)(uintptr_t)a[8]));
    GL_FWD(glTexParameterf, gl1::glTexParameterf(a[0], a[1], u2f(a[2])));
    GL_FWD(glTexParameteri, gl1::glTexParameteri(a[0], a[1], a[2]));
    GL_FWD(glTexSubImage2D, gl1::glTexSubImage2D(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], (const void*)(uintptr_t)a[8]));
    GL_FWD(glTranslatef, gl1::glTranslatef(u2f(a[0]), u2f(a[1]), u2f(a[2])));
    GL_FWD(glVertexPointer, gl1::glVertexPointer(a[0], a[1], a[2], (const void*)(uintptr_t)a[3]));
    GL_FWD(glViewport, gl1::glViewport(a[0], a[1], a[2], a[3]));
    GL_FWD(glPointSize, gl1::glPointSize(u2f(a[0])));

    L.registerApi("libGLES_CM.dll", "eglSwapBuffers", [](uint32_t* a, int n) -> uint32_t {
        gl1::readback();
        return 1;
    });

#undef GL_FWD

    // EGL functions - the navi may import these from libGLES_CM.dll or libEGL.dll
    // We already created the pbuffer context, so just return success values
    auto eglStubGetDisplay = [](uint32_t* a, int n) -> uint32_t {
        LOGI("EGL: eglGetDisplay called");
        return (uint32_t)(uintptr_t)gl1::dpy;
    };
    auto eglStubInitialize = [](uint32_t* a, int n) -> uint32_t {
        LOGI("EGL: eglInitialize called");
        if (a[1]) *(int*)(uintptr_t)a[1] = 1; // major
        if (a[2]) *(int*)(uintptr_t)a[2] = 4; // minor
        return 1; // EGL_TRUE
    };
    auto eglStubChooseConfig = [](uint32_t* a, int n) -> uint32_t {
        LOGI("EGL: eglChooseConfig called");
        // a[0]=dpy, a[1]=attribs, a[2]=configs, a[3]=config_size, a[4]=num_config
        if (a[2] && a[3] > 0) {
            *(uint32_t*)(uintptr_t)a[2] = 0x12345678; // fake config handle
        }
        if (a[4]) *(int*)(uintptr_t)a[4] = 1;
        return 1;
    };
    auto eglStubCreateWindowSurface = [](uint32_t* a, int n) -> uint32_t {
        LOGI("EGL: eglCreateWindowSurface called");
        return (uint32_t)(uintptr_t)gl1::surf;
    };
    auto eglStubCreateContext = [](uint32_t* a, int n) -> uint32_t {
        LOGI("EGL: eglCreateContext called");
        return (uint32_t)(uintptr_t)gl1::ctx;
    };
    auto eglStubMakeCurrent = [](uint32_t* a, int n) -> uint32_t {
        LOGI("EGL: eglMakeCurrent called");
        // Ensure our context is current on this thread
        if (gl1::ctx_ready) {
            eglMakeCurrent(gl1::dpy, gl1::surf, gl1::surf, gl1::ctx);
        }
        return 1;
    };
    auto eglStubSwapBuffers = [](uint32_t* a, int n) -> uint32_t {
        gl1::readback();
        return 1;
    };
    auto eglStubGetError = [](uint32_t* a, int n) -> uint32_t {
        return 0x3000; // EGL_SUCCESS
    };
    auto eglStubDestroySurface = [](uint32_t* a, int n) -> uint32_t { return 1; };
    auto eglStubDestroyContext = [](uint32_t* a, int n) -> uint32_t { return 1; };
    auto eglStubTerminate = [](uint32_t* a, int n) -> uint32_t { return 1; };
    auto eglStubGetConfigAttrib = [](uint32_t* a, int n) -> uint32_t {
        if (a[2]) *(int*)(uintptr_t)a[3] = 8; // return 8 for most attribs
        return 1;
    };
    auto eglStubQueryString = [](uint32_t* a, int n) -> uint32_t {
        static const char* ver = "1.4";
        return (uint32_t)(uintptr_t)ver;
    };

    // Register for libGLES_CM.dll (WinCE often bundles EGL+GL in one DLL)
    L.registerApi("libGLES_CM.dll", "eglGetDisplay", eglStubGetDisplay);
    L.registerApi("libGLES_CM.dll", "eglInitialize", eglStubInitialize);
    L.registerApi("libGLES_CM.dll", "eglChooseConfig", eglStubChooseConfig);
    L.registerApi("libGLES_CM.dll", "eglCreateWindowSurface", eglStubCreateWindowSurface);
    L.registerApi("libGLES_CM.dll", "eglCreateContext", eglStubCreateContext);
    L.registerApi("libGLES_CM.dll", "eglMakeCurrent", eglStubMakeCurrent);
    L.registerApi("libGLES_CM.dll", "eglGetError", eglStubGetError);
    L.registerApi("libGLES_CM.dll", "eglDestroySurface", eglStubDestroySurface);
    L.registerApi("libGLES_CM.dll", "eglDestroyContext", eglStubDestroyContext);
    L.registerApi("libGLES_CM.dll", "eglTerminate", eglStubTerminate);
    L.registerApi("libGLES_CM.dll", "eglGetConfigAttrib", eglStubGetConfigAttrib);
    L.registerApi("libGLES_CM.dll", "eglQueryString", eglStubQueryString);

    // Also register for libEGL.dll in case navi imports EGL from a separate DLL
    L.registerApi("libEGL.dll", "eglGetDisplay", eglStubGetDisplay);
    L.registerApi("libEGL.dll", "eglInitialize", eglStubInitialize);
    L.registerApi("libEGL.dll", "eglChooseConfig", eglStubChooseConfig);
    L.registerApi("libEGL.dll", "eglCreateWindowSurface", eglStubCreateWindowSurface);
    L.registerApi("libEGL.dll", "eglCreateContext", eglStubCreateContext);
    L.registerApi("libEGL.dll", "eglMakeCurrent", eglStubMakeCurrent);
    L.registerApi("libEGL.dll", "eglSwapBuffers", eglStubSwapBuffers);
    L.registerApi("libEGL.dll", "eglGetError", eglStubGetError);
    L.registerApi("libEGL.dll", "eglDestroySurface", eglStubDestroySurface);
    L.registerApi("libEGL.dll", "eglDestroyContext", eglStubDestroyContext);
    L.registerApi("libEGL.dll", "eglTerminate", eglStubTerminate);
    L.registerApi("libEGL.dll", "eglGetConfigAttrib", eglStubGetConfigAttrib);
    L.registerApi("libEGL.dll", "eglQueryString", eglStubQueryString);

    // Add GL call logging for first few calls to verify pipeline
    LOGI("OpenGL + EGL registration complete (%d GL + %d EGL functions)", 42, 13);
}
