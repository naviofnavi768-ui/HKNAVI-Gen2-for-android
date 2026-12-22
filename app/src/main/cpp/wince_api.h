#pragma once
#include "pe_loader.h"
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <chrono>
#include <pthread.h>

// WinCE type definitions
typedef uint32_t HANDLE;
typedef uint32_t HWND;
typedef uint32_t HDC;
typedef uint32_t HMODULE;
typedef uint32_t BOOL;
typedef uint32_t DWORD;
typedef uint16_t WORD;
typedef uint8_t  BYTE;

static const uint32_t INVALID_HANDLE_VALUE = 0xFFFFFFFF;
static const uint32_t TRUE_VAL = 1;
static const uint32_t FALSE_VAL = 0;

// WinCE message constants
#define WM_CREATE   0x0001
#define WM_DESTROY  0x0002
#define WM_SIZE     0x0005
#define WM_PAINT    0x000F
#define WM_CLOSE    0x0010
#define WM_QUIT     0x0012
#define WM_ERASEBKGND 0x0014
#define WM_TIMER    0x0113

struct WinTimer {
    uint32_t hwnd;
    uint32_t id;
    uint32_t interval_ms;
    std::chrono::steady_clock::time_point next_fire;
};

struct WinMsg {
    uint32_t hwnd;
    uint32_t message;
    uint32_t wParam;
    uint32_t lParam;
};

class VirtualFS;
class GpsBridge;
class DynarmicEmu;

class WinCEApi {
public:
    WinCEApi(PELoader& loader, VirtualFS& vfs, GpsBridge& gps, DynarmicEmu& emu);
    void registerAll();
    uint8_t* getGLFrame(int* w, int* h);

    DynarmicEmu& emu() { return emu_; }

private:
    void registerKernel();
    void registerFile();
    void registerGdi();
    void registerWindow();
    void registerComm();
    void registerMisc();
    void registerOpenGL();

    PELoader& loader_;
    VirtualFS& vfs_;
    GpsBridge& gps_;
    DynarmicEmu& emu_;

    uint32_t next_handle_;
    HANDLE allocHandle();

    // Window management
    std::unordered_map<std::string, uint32_t> wndclass_procs_; // className -> wndproc addr
    std::unordered_map<uint32_t, uint32_t> hwnd_procs_;        // hwnd -> wndproc addr
    uint32_t main_hwnd_ = 0;

    // Message queue
    std::mutex msg_mutex_;
    std::vector<WinMsg> msg_queue_;
    std::atomic<bool> quit_posted_{false};
    int paint_counter_ = 0;

    // Timers
    std::mutex timer_mutex_;
    std::vector<WinTimer> timers_;

    // Synchronization objects (Events and Mutexes)
    struct SyncObject {
        enum Type { EVENT, MUTEX } type;
        std::mutex mtx;
        std::condition_variable cv;
        bool signaled;
        bool manual_reset;
        bool mutex_owned;
        uint32_t owner_tid;
        uint32_t recursion = 0;
    };
    std::mutex sync_map_mutex_;
    std::unordered_map<uint32_t, std::shared_ptr<SyncObject>> sync_objects_;
    std::shared_ptr<SyncObject> getSyncObject(uint32_t handle);
    uint32_t createEvent(bool manual_reset, bool signaled);
    void setSignaled(uint32_t handle);
    bool isSignaled(uint32_t handle);
    void acquire(uint32_t handle);
    uint32_t waitObjects(const uint32_t* handles, uint32_t count, bool all, uint32_t timeout_ms);

    // Per-thread TLS block; slots are read directly by code using __GetUserKData(0)
    std::unordered_map<uint32_t, uint32_t> tls_blocks_;
    uint32_t next_tls_slot_ = 4;
    uint32_t tlsBlock();

    std::unordered_map<uint32_t, uint32_t> thread_stacks_; // tid -> allocation
    std::unordered_set<uint32_t> open_files_;

    // Cooperative threading: queued thread entries to run during Wait/Sleep
    struct PendingThread {
        uint32_t startAddr;
        uint32_t param;
        uint32_t handle;
        uint32_t stack_size;
    };
    std::vector<PendingThread> pending_threads_;
    void runPendingThreads();

    // FindFirstFile/FindNextFile state
    struct FindContext {
        std::vector<std::string> entries;
        size_t index;
        std::string dir_path;
    };
    std::mutex find_mutex_;
    std::unordered_map<uint32_t, std::shared_ptr<FindContext>> find_handles_;
};
