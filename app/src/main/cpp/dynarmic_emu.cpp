#include "dynarmic_emu.h"
#include <android/log.h>
#include <cstring>
#include <algorithm>

#include "dynarmic/interface/A32/a32.h"
#include "dynarmic/interface/A32/config.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "NaviEmu", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "NaviEmu", __VA_ARGS__)

static constexpr uint32_t kReturnSvc = 0xFFFFFE;

class DynarmicEmu::Callbacks : public Dynarmic::A32::UserCallbacks {
public:
    DynarmicEmu* emu;

    std::uint8_t MemoryRead8(Dynarmic::A32::VAddr vaddr) override {
        auto* p = emu->getMemPtr(vaddr);
        return p ? *p : 0;
    }
    std::uint16_t MemoryRead16(Dynarmic::A32::VAddr vaddr) override {
        auto* p = emu->getMemPtr(vaddr);
        if (!p) return 0;
        uint16_t v; memcpy(&v, p, 2); return v;
    }
    std::uint32_t MemoryRead32(Dynarmic::A32::VAddr vaddr) override {
        auto* p = emu->getMemPtr(vaddr);
        if (!p) return 0;
        uint32_t v; memcpy(&v, p, 4); return v;
    }
    std::uint64_t MemoryRead64(Dynarmic::A32::VAddr vaddr) override {
        auto* p = emu->getMemPtr(vaddr);
        if (!p) return 0;
        uint64_t v; memcpy(&v, p, 8); return v;
    }

    void MemoryWrite8(Dynarmic::A32::VAddr vaddr, std::uint8_t value) override {
        auto* p = emu->getMemPtr(vaddr);
        if (p) *p = value;
    }
    void MemoryWrite16(Dynarmic::A32::VAddr vaddr, std::uint16_t value) override {
        auto* p = emu->getMemPtr(vaddr);
        if (p) memcpy(p, &value, 2);
    }
    void MemoryWrite32(Dynarmic::A32::VAddr vaddr, std::uint32_t value) override {
        auto* p = emu->getMemPtr(vaddr);
        if (p) memcpy(p, &value, 4);
    }
    void MemoryWrite64(Dynarmic::A32::VAddr vaddr, std::uint64_t value) override {
        auto* p = emu->getMemPtr(vaddr);
        if (p) memcpy(p, &value, 8);
    }

    void InterpreterFallback(Dynarmic::A32::VAddr pc, size_t num_instructions) override {
        LOGW("InterpreterFallback at %08x (%zu insns)", pc, num_instructions);
    }

    void CallSVC(std::uint32_t swi) override {
        if (swi == kReturnSvc) {
            emu->guest_returned_ = true;
            emu->jit_->HaltExecution(Dynarmic::HaltReason::UserDefined2);
            return;
        }
        auto it = emu->svc_handlers_.find(swi);
        if (it != emu->svc_handlers_.end()) {
            auto& regs = emu->jit_->Regs();
            uint32_t sp = regs[13];
            uint32_t args[16] = {regs[0], regs[1], regs[2], regs[3]};
            for (int i = 4; i < 16; i++) args[i] = emu->read32(sp + (i - 4) * 4);
            emu->in_svc_ = true;
            uint32_t ret = it->second.handler(args, 16);
            emu->in_svc_ = false;
            regs[0] = ret;
        } else {
            LOGW("Unhandled SVC #%u at PC=%08x", swi, emu->jit_->Regs()[15]);
        }
    }

    void ExceptionRaised(Dynarmic::A32::VAddr pc, Dynarmic::A32::Exception ex) override {
        LOGW("Exception %d at %08x", (int)ex, pc);
    }

    void AddTicks(std::uint64_t ticks) override {
        if (ticks >= ticks_left_) { ticks_left_ = 0; } else { ticks_left_ -= ticks; }
    }
    std::uint64_t GetTicksRemaining() override { return ticks_left_; }
    void resetTicks() { ticks_left_ = 50000; }

private:
    std::uint64_t ticks_left_ = 50000;
};

DynarmicEmu::DynarmicEmu() : callbacks_(std::make_unique<Callbacks>()),
      page_table_(std::make_unique<std::array<uint8_t*, 1 << 20>>()) {
    callbacks_->emu = this;
}

DynarmicEmu::~DynarmicEmu() {
    stop();
}

bool DynarmicEmu::allocateMemory(uint32_t base, uint32_t size) {
    regions_.push_back({base, size, std::vector<uint8_t>(size, 0)});
    auto& mem = regions_.back().data;
    for (uint32_t off = 0; off + 0x1000 <= size; off += 0x1000)
        (*page_table_)[(base + off) >> 12] = mem.data() + off;
    LOGI("Memory region: %08x - %08x (%u KB)", base, base + size, size / 1024);
    return true;
}

bool DynarmicEmu::loadInto(uint32_t addr, const uint8_t* data, size_t len) {
    auto* r = findRegion(addr);
    if (!r) return false;
    uint32_t off = addr - r->base;
    if (off + len > r->size) return false;
    memcpy(r->data.data() + off, data, len);
    return true;
}

DynarmicEmu::MemRegion* DynarmicEmu::findRegion(uint32_t vaddr) const {
    for (auto& r : const_cast<std::vector<MemRegion>&>(regions_)) {
        if (vaddr >= r.base && vaddr < r.base + r.size)
            return &r;
    }
    return nullptr;
}

uint8_t* DynarmicEmu::getMemPtr(uint32_t vaddr) const {
    auto* r = findRegion(vaddr);
    if (!r) return nullptr;
    return r->data.data() + (vaddr - r->base);
}

uint32_t DynarmicEmu::read32(uint32_t vaddr) const {
    auto* p = getMemPtr(vaddr);
    if (!p) return 0;
    uint32_t v; memcpy(&v, p, 4); return v;
}

void DynarmicEmu::write32(uint32_t vaddr, uint32_t val) {
    auto* p = getMemPtr(vaddr);
    if (p) memcpy(p, &val, 4);
}

void DynarmicEmu::registerSvc(uint32_t svc_num, ApiFunction handler, const char* name) {
    svc_handlers_[svc_num] = {handler, name};
}

void DynarmicEmu::run(uint32_t entry_point, uint32_t stack_ptr) {
    Dynarmic::A32::UserConfig config;
    config.callbacks = callbacks_.get();
    config.arch_version = Dynarmic::A32::ArchVersion::v7;
    config.page_table = page_table_.get();

    return_stub_ = guestAlloc(16);
    write32(return_stub_, 0xEF000000 | kReturnSvc);

    jit_ = std::make_unique<Dynarmic::A32::Jit>(config);

    auto& regs = jit_->Regs();
    regs[13] = stack_ptr; // SP
    regs[14] = return_stub_;
    regs[15] = entry_point;

    // Set Thumb mode if entry has bit 0 set
    uint32_t cpsr = jit_->Cpsr();
    if (entry_point & 1) {
        cpsr |= (1 << 5); // Thumb bit
        regs[15] = entry_point & ~1u;
    }
    jit_->SetCpsr(cpsr);

    LOGI("Dynarmic: starting execution at %08x (SP=%08x, Thumb=%d)",
         regs[15], stack_ptr, (entry_point & 1) ? 1 : 0);

    running_ = true;
    while (running_) {
        runPendingCalls();
        runSuspendedThreads();

        callbacks_->resetTicks();
        guest_returned_ = false;
        jit_->Run();

        if (guest_returned_) {
            LOGI("Dynarmic: WinMain returned (R0=%08x)", regs[0]);
            break;
        }
    }
    LOGI("Dynarmic: execution stopped");
}

uint16_t DynarmicEmu::read16(uint32_t vaddr) const {
    auto* p = getMemPtr(vaddr);
    if (!p) return 0;
    uint16_t v; memcpy(&v, p, 2); return v;
}

void DynarmicEmu::write16(uint32_t vaddr, uint16_t val) {
    auto* p = getMemPtr(vaddr);
    if (p) memcpy(p, &val, 2);
}

void DynarmicEmu::requestYield() {
    yield_requested_ = true;
    if (in_svc_ && jit_) {
        jit_->HaltExecution(Dynarmic::HaltReason::UserDefined2);
    }
}

void DynarmicEmu::requestGuestCall(uint32_t func_addr, uint32_t a0, uint32_t a1,
                                    uint32_t a2, uint32_t a3, uint32_t stack_ptr) {
    pending_calls_.push_back({func_addr, {a0, a1, a2, a3}, stack_ptr});
    if (in_svc_ && jit_) {
        jit_->HaltExecution(Dynarmic::HaltReason::UserDefined2);
    }
}

DynarmicEmu::GuestThread DynarmicEmu::saveContext() const {
    GuestThread t;
    memcpy(t.regs, jit_->Regs().data(), sizeof(t.regs));
    memcpy(t.ext_regs, jit_->ExtRegs().data(), sizeof(t.ext_regs));
    t.cpsr = jit_->Cpsr();
    t.fpscr = jit_->Fpscr();
    return t;
}

void DynarmicEmu::loadContext(const GuestThread& t) {
    memcpy(jit_->Regs().data(), t.regs, sizeof(t.regs));
    memcpy(jit_->ExtRegs().data(), t.ext_regs, sizeof(t.ext_regs));
    jit_->SetCpsr(t.cpsr);
    jit_->SetFpscr(t.fpscr);
}

void DynarmicEmu::runPendingCalls() {
    while (!pending_calls_.empty() && running_) {
        auto call = pending_calls_.front();
        pending_calls_.erase(pending_calls_.begin());
        executeGuestCall(call.func_addr, call.args[0], call.args[1],
                         call.args[2], call.args[3], call.stack_ptr);
    }
}

void DynarmicEmu::executeGuestCall(uint32_t func_addr, uint32_t a0, uint32_t a1,
                                    uint32_t a2, uint32_t a3, uint32_t stack_ptr) {
    if (!jit_ || !running_) return;

    // Callbacks share the caller's stack, so unlike threads they must run to completion
    const bool is_thread = stack_ptr != 0;
    LOGI("executeGuestCall: %s func=0x%08X a0=0x%X a1=0x%X sp=0x%X",
         is_thread ? "thread" : "callback", func_addr, a0, a1, stack_ptr);

    const GuestThread caller = saveContext();

    auto& cregs = jit_->Regs();
    cregs[0] = a0;
    cregs[1] = a1;
    cregs[2] = a2;
    cregs[3] = a3;
    cregs[14] = return_stub_;
    if (is_thread) cregs[13] = stack_ptr;
    cregs[15] = func_addr & ~1u;
    uint32_t cpsr = jit_->Cpsr() & ~(1u << 5);
    if (func_addr & 1) cpsr |= 1u << 5;
    jit_->SetCpsr(cpsr);

    yield_requested_ = false;
    for (int iters = 1; running_; iters++) {
        callbacks_->resetTicks();
        guest_returned_ = false;
        jit_->Run();
        if (guest_returned_) {
            guest_returned_ = false;
            LOGI("executeGuestCall: func=0x%08X returned 0x%X", func_addr, jit_->Regs()[0]);
            break;
        }

        const bool yielded = yield_requested_;
        yield_requested_ = false;
        runPendingCalls();

        if (is_thread && (yielded || iters >= 100)) {
            suspended_threads_.push_back(saveContext());
            LOGI("executeGuestCall: thread func=0x%08X suspended after %d iters", func_addr, iters);
            break;
        }
        if (!is_thread && yielded) runSuspendedThreads();
    }

    loadContext(caller);
}

void DynarmicEmu::runSuspendedThreads() {
    if (suspended_threads_.empty()) return;

    const GuestThread caller = saveContext();
    suspended_depth_++;

    // Index every access: nested guest calls may append and reallocate the vector
    const size_t count = suspended_threads_.size();
    for (size_t i = 0; i < count && running_; i++) {
        if (!suspended_threads_[i].alive || suspended_threads_[i].running) continue;
        suspended_threads_[i].running = true;
        loadContext(suspended_threads_[i]);

        bool alive = true;
        yield_requested_ = false;
        for (int iters = 0; running_ && iters < 200; iters++) {
            callbacks_->resetTicks();
            guest_returned_ = false;
            jit_->Run();
            if (guest_returned_) {
                guest_returned_ = false;
                alive = false;
                LOGI("Thread %zu finished", i);
                break;
            }
            const bool yielded = yield_requested_;
            yield_requested_ = false;
            runPendingCalls();
            if (yielded) break;
        }

        suspended_threads_[i] = saveContext();
        suspended_threads_[i].alive = alive;
    }

    // Outer invocations hold indices into the vector, so only the outermost may compact it
    if (--suspended_depth_ == 0) {
        suspended_threads_.erase(
            std::remove_if(suspended_threads_.begin(), suspended_threads_.end(),
                           [](const GuestThread& t) { return !t.alive; }),
            suspended_threads_.end());
    }

    loadContext(caller);
}

void DynarmicEmu::initHeap(uint32_t base, uint32_t size) {
    heap_base_ = base;
    heap_size_ = size;
    heap_offset_ = 0;
}

uint32_t DynarmicEmu::guestAlloc(uint32_t size) {
    size = (size + 15) & ~15u; // 16-byte align
    if (heap_offset_ + size > heap_size_) {
        LOGW("Guest heap exhausted! offset=%u size=%u max=%u", heap_offset_, size, heap_size_);
        return 0;
    }
    uint32_t addr = heap_base_ + heap_offset_;
    heap_offset_ += size;
    return addr;
}

void DynarmicEmu::guestFree(uint32_t) {
    // bump allocator - no free
}

uint32_t DynarmicEmu::hostToGuest(const void* host_ptr) const {
    auto* p = (const uint8_t*)host_ptr;
    for (auto& r : const_cast<std::vector<MemRegion>&>(regions_)) {
        const uint8_t* start = r.data.data();
        const uint8_t* end = start + r.size;
        if (p >= start && p < end) {
            return r.base + (uint32_t)(p - start);
        }
    }
    return 0;
}

void DynarmicEmu::stop() {
    running_ = false;
    if (jit_) jit_->HaltExecution(Dynarmic::HaltReason::UserDefined1);
}
