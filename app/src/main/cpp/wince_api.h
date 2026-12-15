#pragma once
#include "pe_loader.h"
#include "gl_emu.h"
#include <string>
#include <unordered_map>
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

// WinCE WNDPROC typedef — direct ARM function call
typedef uint32_t (*WndProcFn)(uint32_t hwnd, uint32_t msg, uint32_t wParam, uint32_t lParam);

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

class WinCEApi {
public:
    WinCEApi(PELoader& loader, VirtualFS& vfs, GpsBridge& gps);
    void registerAll();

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

    uint32_t next_handle_;
    HANDLE allocHandle();

    // Window management
    std::unordered_map<std::string, uint32_t> wndclass_procs_; // className → wndproc addr
    std::unordered_map<uint32_t, uint32_t> hwnd_procs_;        // hwnd → wndproc addr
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
        bool signaled;       // for events
        bool manual_reset;   // for manual-reset events
        bool mutex_owned;    // for mutexes
        uint32_t owner_tid;  // mutex owner thread
    };
    std::mutex sync_map_mutex_;
    std::unordered_map<uint32_t, std::shared_ptr<SyncObject>> sync_objects_;
    std::shared_ptr<SyncObject> getSyncObject(uint32_t handle);

    // FindFirstFile/FindNextFile state
    struct FindContext {
        std::vector<std::string> entries; // file names (narrow)
        size_t index;
        std::string dir_path; // resolved android dir path
    };
    std::mutex find_mutex_;
    std::unordered_map<uint32_t, std::shared_ptr<FindContext>> find_handles_;

    // GL emulation context (owned externally, set before registerAll)
public:
    void setGLEmu(GLEmu* gl) { gl_emu_ = gl; }
private:
    GLEmu* gl_emu_ = nullptr;
};
