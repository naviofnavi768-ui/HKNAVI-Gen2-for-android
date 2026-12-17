#pragma once
#include <cstdint>
#include <vector>
#include <unordered_map>
#include <functional>
#include <memory>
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

    uint8_t* getMemPtr(uint32_t vaddr) const;
    uint32_t read32(uint32_t vaddr) const;
    uint16_t read16(uint32_t vaddr) const;
    void write32(uint32_t vaddr, uint32_t val);
    void write16(uint32_t vaddr, uint16_t val);

    // Queue a guest function call (safe to call from SVC handlers - non-reentrant)
    // The call will be executed between Jit::Run() iterations
    void requestGuestCall(uint32_t func_addr, uint32_t a0 = 0, uint32_t a1 = 0,
                          uint32_t a2 = 0, uint32_t a3 = 0);

    // Execute a guest function synchronously (processes nested pending calls)
    void executeGuestCall(uint32_t func_addr, uint32_t a0 = 0, uint32_t a1 = 0,
                          uint32_t a2 = 0, uint32_t a3 = 0);

    // Guest heap allocator (bump allocator in a dedicated heap region)
    void initHeap(uint32_t base, uint32_t size);
    uint32_t guestAlloc(uint32_t size);
    void guestFree(uint32_t addr); // no-op for now

    // Convert host pointer back to guest address (for pointers into emu memory)
    uint32_t hostToGuest(const void* host_ptr) const;

private:
    struct MemRegion {
        uint32_t base, size;
        std::vector<uint8_t> data;
    };
    std::vector<MemRegion> regions_;
    MemRegion* findRegion(uint32_t vaddr) const;

    struct SvcEntry { ApiFunction handler; const char* name; };
    std::unordered_map<uint32_t, SvcEntry> svc_handlers_;

    std::unique_ptr<Dynarmic::A32::Jit> jit_;
    class Callbacks;
    std::unique_ptr<Callbacks> callbacks_;
    bool running_ = false;

    uint32_t heap_base_ = 0, heap_size_ = 0, heap_offset_ = 0;

    struct PendingGuestCall {
        uint32_t func_addr;
        uint32_t args[4];
    };
    std::vector<PendingGuestCall> pending_calls_;
    bool in_svc_ = false;

    // Cooperative thread scheduling
    struct GuestThread {
        std::array<uint32_t, 16> regs;
        uint32_t cpsr;
        bool alive = true;
    };
    std::vector<GuestThread> suspended_threads_;
    bool yield_requested_ = false;
public:
    void requestYield() { yield_requested_ = true; if (in_svc_ && jit_) jit_->HaltExecution(Dynarmic::HaltReason::UserDefined2); }
    void runSuspendedThreads();
};
