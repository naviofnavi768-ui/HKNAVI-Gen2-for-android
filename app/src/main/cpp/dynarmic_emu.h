#pragma once
#include <array>
#include <cstdint>
#include <vector>
#include <unordered_map>
#include <functional>
#include <memory>
#include <chrono>
#include <map>
#include <set>
#include <mutex>

namespace Dynarmic::A32 { class Jit; }

using ApiFunction = std::function<uint32_t(uint32_t* args, int nargs)>;

class DynarmicEmu {
public:
    DynarmicEmu();
    ~DynarmicEmu();

    bool allocateMemory(uint32_t base, uint32_t size);
    bool loadInto(uint32_t addr, const uint8_t* data, size_t len);
    void registerSvc(uint32_t svc_num, ApiFunction handler, const char* name);
    void run(uint32_t entry_point, uint32_t stack_ptr);
    void stop();

    uint8_t* getMemPtr(uint32_t vaddr) const {
        // Every region is one block of host memory, so the pointer is good for the whole region
        uint8_t* page = (*page_table_)[vaddr >> 12];
        return page ? page + (vaddr & 0xFFF) : nullptr;
    }
    uint32_t read32(uint32_t vaddr) const;
    uint16_t read16(uint32_t vaddr) const;
    void write32(uint32_t vaddr, uint32_t val);
    void write16(uint32_t vaddr, uint16_t val);

    // Queue a guest function call (safe to call from SVC handlers - non-reentrant)
    // stack_ptr=0 means reuse current SP; nonzero sets R13 for the call
    void requestGuestCall(uint32_t func_addr, uint32_t a0 = 0, uint32_t a1 = 0,
                          uint32_t a2 = 0, uint32_t a3 = 0, uint32_t stack_ptr = 0,
                          uint32_t tid = 0);

    // Execute a guest function synchronously (processes nested pending calls)
    void executeGuestCall(uint32_t func_addr, uint32_t a0 = 0, uint32_t a1 = 0,
                          uint32_t a2 = 0, uint32_t a3 = 0, uint32_t stack_ptr = 0,
                          uint32_t tid = 0);

    // Guest heap allocator. Memory is always returned zeroed.
    void initHeap(uint32_t base, uint32_t size);
    uint32_t guestAlloc(uint32_t size, uint32_t align = 16);
    void guestFree(uint32_t addr);
    uint32_t guestRealloc(uint32_t addr, uint32_t size);
    uint32_t guestSize(uint32_t addr) const; // requested size, 0 if not a live block

    // Only these ranges may be executed; jumps elsewhere are reported as faults
    void addCodeRange(uint32_t base, uint32_t size) { code_ranges_.push_back({base, size}); }
    bool isCode(uint32_t addr) const;

    // Convert host pointer back to guest address (for pointers into emu memory)
    uint32_t hostToGuest(const void* host_ptr) const;

    // Lowest address in [from, to) with `size` unused bytes, or 0
    uint32_t findFree(uint32_t size, uint32_t from, uint32_t to) const;
    // Make a file (size 0: up to its end) appear in guest memory. Returns the address, or 0.
    uint32_t mapFile(int fd, uint32_t offset, uint32_t size, bool write);
    bool unmapFile(uint32_t addr);

private:
    struct MemRegion {
        uint32_t base, size;
        std::vector<uint8_t> data;
    };
    std::vector<MemRegion> regions_;
    struct FileView { uint8_t* host; uint32_t size, skip; };
    std::map<uint32_t, FileView> file_views_; // by page address
    MemRegion* findRegion(uint32_t vaddr) const;

    struct SvcEntry { ApiFunction handler; const char* name; uint32_t calls = 0; uint64_t ns = 0; };
    std::unordered_map<uint32_t, SvcEntry> svc_handlers_;
    std::vector<SvcEntry*> svc_table_; // the numbers below kSvcTable, which nearly all calls use
    static constexpr uint32_t kSvcTable = 4096;

    // Where the time goes, logged every few seconds
    uint64_t idle_ns_ = 0;
    std::chrono::steady_clock::time_point stats_start_{};
    void logStats();

    std::unique_ptr<Dynarmic::A32::Jit> jit_;
    class Callbacks;
    std::unique_ptr<Callbacks> callbacks_;
    bool running_ = false;

    uint32_t heap_base_ = 0, heap_size_ = 0;
    struct HeapBlock { uint32_t block_size, requested; };
    std::unordered_map<uint32_t, HeapBlock> heap_used_;
    std::map<uint32_t, uint32_t> heap_free_;                  // address -> size
    std::set<std::pair<uint32_t, uint32_t>> heap_free_sizes_; // (size, address)
    void heapInsertFree(uint32_t addr, uint32_t size);
    void heapRemoveFree(uint32_t addr, uint32_t size);
    std::vector<std::pair<uint32_t, uint32_t>> code_ranges_;

    struct PendingGuestCall {
        uint32_t func_addr;
        uint32_t args[4];
        uint32_t stack_ptr;
        uint32_t tid;
    };
    std::vector<PendingGuestCall> pending_calls_;
    bool in_svc_ = false;

    // Cooperative thread scheduling
    struct GuestThread {
        uint32_t regs[16];
        uint32_t ext_regs[64];
        uint32_t cpsr;
        uint32_t fpscr;
        bool alive = true;
        bool running = false;
        uint32_t tid = kMainThread;
        bool callback = false;
        bool waiting = false;
        std::chrono::steady_clock::time_point wait_deadline;
    };
    std::vector<GuestThread> suspended_threads_;
    bool yield_requested_ = false;
    int suspended_depth_ = 0;

    // Guest functions return here; the SVC at this address reports completion
    uint32_t return_stub_ = 0;
    bool guest_returned_ = false;

    std::unique_ptr<std::array<uint8_t*, 1 << 20>> page_table_;

    GuestThread saveContext() const;
    void loadContext(const GuestThread& t);
    void runPendingCalls();

    // Scheduling state of whichever context is loaded in the JIT
    uint32_t cur_tid_ = kMainThread;
    bool cur_callback_ = false;
    bool cur_waiting_ = false;
    std::chrono::steady_clock::time_point cur_deadline_;
    bool retry_svc_ = false;
    size_t idle_retries_ = 0;
    std::function<void(uint32_t tid)> thread_exit_handler_;

    enum class Slice { Preempted, Yielded, Returned };
    Slice runSlice();
    void handleBadJump(uint32_t pc);
public:
    static constexpr uint32_t kMainThread = 1;
    static constexpr uint32_t kInfinite = 0xFFFFFFFF;

    void requestYield();
    // Parameter i of the API call being handled, for variadic functions
    uint32_t svcArg(int i);
    // Return address of the API call being handled
    uint32_t svcCaller() const;
    // Any register, for handlers that stand in for an instruction. r0 and r1 are set from the
    // handler's result and a[1] instead.
    uint32_t& guestReg(int i);
    uint32_t currentThread() const { return cur_tid_; }
    void setThreadExitHandler(std::function<void(uint32_t tid)> h) { thread_exit_handler_ = std::move(h); }
    void terminateThread(uint32_t tid);

    // For blocking APIs, called from an SVC handler whose condition is not met yet.
    // true: the handler's return value is ignored and the call is re-issued later.
    // false: the timeout expired. Infinite waits also expire on the main thread and in
    // callbacks, because an object only a stubbed API would signal must not hang the UI.
    bool waitBlock(uint32_t timeout_ms);
    void waitDone() { cur_waiting_ = false; }
    void runSuspendedThreads();
};
