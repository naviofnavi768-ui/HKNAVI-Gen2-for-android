#pragma once
#include "pe_loader.h"
#include "wince_gdi.h"
#include "keyword_input.h"
#include <string>
#include <cstdio>
#include <functional>
#include <map>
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
    uint32_t proc = 0;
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
    // Change the loaded program to draw its map without a speed limit, see wince_smooth.cpp
    void smoothMap();
    uint8_t* getFrame(int* w, int* h, bool force = false);

    DynarmicEmu& emu() { return emu_; }

    // Called from the UI thread with 800x480 screen coordinates and a MotionEvent action
    void postTouch(int action, float x, float y);
    // Queue a message from the car's main program: device, length, function, data. At least 4 bytes.
    void headUnitSend(std::vector<uint8_t> bytes);
    // What to play since the last call. 0: stop; 1, header, count, count * (archive, id): play
    std::vector<int32_t> takeVoice();

private:
    void registerKernel();
    void registerFile();
    void registerGdi();
    void registerWindow();
    void registerTimers();
    void registerText();
    void registerSearch();
    void registerCrt();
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
    std::unordered_map<uint32_t, std::string> class_atoms_;
    struct Window {
        uint32_t proc = 0, parent = 0, owner = 0, id = 0, style = 0, ex_style = 0, tid = 0, z = 0;
        int32_t x = 0, y = 0, w = 0, h = 0; // relative to the parent
        bool dirty = false;
        std::string cls, title;
        std::map<int32_t, uint32_t> longs;
    };
    std::map<uint32_t, Window> windows_; // ordered, so that children paint after their parents
    uint32_t main_hwnd_ = 0, focus_hwnd_ = 0, active_hwnd_ = 0, capture_hwnd_ = 0, touch_hwnd_ = 0;
    uint32_t next_z_ = 0, next_timer_ = 0;
    Window* window(uint32_t hwnd);
    std::unique_ptr<Gdi> gdi_;
    std::vector<uint8_t> frame_;
    std::vector<GdiRect> windowRegion(uint32_t hwnd, int32_t& ox, int32_t& oy);
    void windowOrigin(uint32_t hwnd, int32_t& x, int32_t& y);
    bool windowShown(uint32_t hwnd);
    void invalidate(uint32_t hwnd); // 0: all windows
    void setWindowPos(uint32_t hwnd, int32_t x, int32_t y, int32_t w, int32_t h);
    void eraseWindow(uint32_t hwnd);
    void showWindow(uint32_t hwnd, bool show);
    uint32_t hitTest(int32_t x, int32_t y);
    void translateTouches();
    bool nextMessage(uint32_t* msg, uint32_t hwnd, uint32_t min, uint32_t max, bool remove);

    // Guest functions called before an API returns
    struct GuestCall { uint32_t func, a0, a1, a2, a3; };
    std::vector<GuestCall> out_calls_;
    std::function<uint32_t(uint32_t)> out_then_;
    std::unordered_map<uint32_t, std::function<uint32_t(uint32_t)>> out_lists_;
    void registerCallOut(const char* name, std::function<uint32_t(uint32_t*)> handler, const char* dll = "coredll.dll");
    void callGuest(uint32_t func, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3);
    void callWindow(uint32_t hwnd, uint32_t msg, uint32_t wparam, uint32_t lparam);
    void flushGuestCalls(uint32_t* a);

    static FILE* hostFile(uint32_t handle);

    // Message queue
    std::mutex msg_mutex_;
    std::vector<WinMsg> msg_queue_;
    std::atomic<bool> quit_posted_{false};
    struct Touch { int action; int32_t x, y; uint32_t time; };
    bool touch_down_ = false;
    std::vector<Touch> touches_;

    // Head unit messages waiting to be delivered (guarded by msg_mutex_)
    std::vector<std::vector<uint8_t>> head_unit_out_;
    bool head_unit_started_ = false;
    uint32_t head_unit_mem_ = 0, head_unit_slot_ = 0;
    uint8_t volume_ = 10;
    uint32_t headUnitReceive(uint32_t msg, uint32_t copydata);
    void headUnitDeliver();

    std::vector<int32_t> voice_; // guarded by msg_mutex_
    uint32_t voiceReceive(uint32_t msg, uint32_t copydata);

    uint32_t repaint_ms_ = 16;   // see GetMessageW
    std::chrono::steady_clock::time_point repaint_start_{};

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
    struct FileMap { int fd; uint32_t size; bool write; };
    std::unordered_map<uint32_t, FileMap> file_maps_;

    // Destination search, see wince_search.cpp
    KeywordInput keyword_;
    bool keyword_key_ = false, keyword_was_empty_ = false;
    uint32_t search_mode_ = 0;
    void callDllMains();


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
