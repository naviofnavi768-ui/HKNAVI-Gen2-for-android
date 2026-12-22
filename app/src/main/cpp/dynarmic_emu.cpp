#include "dynarmic_emu.h"
#include <android/log.h>
#include <cstring>
#include <algorithm>

#include "dynarmic/interface/A32/a32.h"
#include "dynarmic/interface/A32/config.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "NaviEmu", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "NaviEmu", __VA_ARGS__)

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
        auto it = emu->svc_handlers_.find(swi);
        if (it != emu->svc_handlers_.end()) {
            auto& regs = emu->jit_->Regs();
            uint32_t sp = regs[13];
            uint32_t args[8] = {regs[0], regs[1], regs[2], regs[3],
                                emu->read32(sp), emu->read32(sp + 4),
                                emu->read32(sp + 8), emu->read32(sp + 12)};
            emu->in_svc_ = true;
            uint32_t ret = it->second.handler(args, 8);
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

DynarmicEmu::DynarmicEmu() : callbacks_(std::make_unique<Callbacks>()) {
    callbacks_->emu = this;
}

DynarmicEmu::~DynarmicEmu() {
    stop();
}

bool DynarmicEmu::allocateMemory(uint32_t base, uint32_t size) {
    regions_.push_back({base, size, std::vector<uint8_t>(size, 0)});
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

    jit_ = std::make_unique<Dynarmic::A32::Jit>(config);

    auto& regs = jit_->Regs();
    regs[13] = stack_ptr; // SP
    regs[14] = 0xDEADDEAD; // LR - magic return address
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
        // Process pending guest calls
        while (!pending_calls_.empty() && running_) {
            auto call = pending_calls_.front();
            pending_calls_.erase(pending_calls_.begin());
            executeGuestCall(call.func_addr, call.args[0], call.args[1],
                             call.args[2], call.args[3], call.stack_ptr);
        }

        // Run suspended threads (cooperative time-slicing)
        runSuspendedThreads();

        callbacks_->resetTicks();
        auto halt = jit_->Run();

        if (regs[15] == 0xDEADDEAD || regs[15] == 0xDEADDEAE) {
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

void DynarmicEmu::executeGuestCall(uint32_t func_addr, uint32_t a0, uint32_t a1,
                                    uint32_t a2, uint32_t a3, uint32_t stack_ptr) {
    if (!jit_ || !running_) return;

    static int depth = 0;
    depth++;
    LOGI("executeGuestCall[%d]: func=0x%08X a0=0x%X a1=0x%X sp=0x%X", depth, func_addr, a0, a1, stack_ptr);

    auto saved_regs = jit_->Regs();
    auto saved_cpsr = jit_->Cpsr();

    auto& cregs = jit_->Regs();
    cregs[0] = a0;
    cregs[1] = a1;
    cregs[2] = a2;
    cregs[3] = a3;
    cregs[14] = 0xDEADDEAD;
    if (stack_ptr) cregs[13] = stack_ptr;
    if (func_addr & 1) {
        cregs[15] = func_addr & ~1u;
        uint32_t c = jit_->Cpsr(); c |= (1 << 5); jit_->SetCpsr(c);
    } else {
        cregs[15] = func_addr;
        uint32_t c = jit_->Cpsr(); c &= ~(1 << 5); jit_->SetCpsr(c);
    }

    int iters = 0;
    yield_requested_ = false;
    while (running_) {
        while (!pending_calls_.empty() && running_) {
            auto call = pending_calls_.front();
            pending_calls_.erase(pending_calls_.begin());
            executeGuestCall(call.func_addr, call.args[0], call.args[1],
                             call.args[2], call.args[3], call.stack_ptr);
        }

        if (yield_requested_) {
            // Thread yielded (Sleep/WaitForSingleObject) — suspend it
            GuestThread gt;
            memcpy(gt.regs, jit_->Regs().data(), sizeof(gt.regs));
            gt.cpsr = jit_->Cpsr();
            gt.alive = true;
            suspended_threads_.push_back(gt);
            LOGI("executeGuestCall[%d]: thread suspended (yield), func=0x%08X iters=%d", depth, func_addr, iters);
            yield_requested_ = false;
            break;
        }

        callbacks_->resetTicks();
        jit_->Run();
        iters++;
        uint32_t pc = jit_->Regs()[15];
        if (pc == 0xDEADDEAD || pc == 0xDEADDEAE) {
            LOGI("executeGuestCall[%d]: done after %d iters, func=0x%08X", depth, iters, func_addr);
            break;
        }
        // Max 100 iterations per time slice for thread calls (not main)
        if (depth > 0 && iters >= 100) {
            GuestThread gt;
            memcpy(gt.regs, jit_->Regs().data(), sizeof(gt.regs));
            gt.cpsr = jit_->Cpsr();
            gt.alive = true;
            suspended_threads_.push_back(gt);
            LOGI("executeGuestCall[%d]: thread preempted after %d iters, func=0x%08X", depth, iters, func_addr);
            break;
        }
    }
    depth--;

    jit_->Regs() = saved_regs;
    jit_->SetCpsr(saved_cpsr);
}

void DynarmicEmu::runSuspendedThreads() {
    if (suspended_threads_.empty()) return;

    auto saved_regs = jit_->Regs();
    auto saved_cpsr = jit_->Cpsr();

    for (size_t i = 0; i < suspended_threads_.size(); ) {
        auto& gt = suspended_threads_[i];
        if (!gt.alive) { suspended_threads_.erase(suspended_threads_.begin() + i); continue; }

        memcpy(jit_->Regs().data(), gt.regs, sizeof(gt.regs));
        jit_->SetCpsr(gt.cpsr);

        yield_requested_ = false;
        int iters = 0;
        while (running_ && iters < 200) {
            while (!pending_calls_.empty() && running_) {
                auto call = pending_calls_.front();
                pending_calls_.erase(pending_calls_.begin());
                executeGuestCall(call.func_addr, call.args[0], call.args[1],
                                 call.args[2], call.args[3], call.stack_ptr);
            }
            if (yield_requested_) { yield_requested_ = false; break; }
            callbacks_->resetTicks();
            jit_->Run();
            iters++;
            uint32_t pc = jit_->Regs()[15];
            if (pc == 0xDEADDEAD || pc == 0xDEADDEAE) {
                gt.alive = false;
                break;
            }
        }

        if (gt.alive) {
            memcpy(gt.regs, jit_->Regs().data(), sizeof(gt.regs));
            gt.cpsr = jit_->Cpsr();
        }
        i++;
    }

    // Remove dead threads
    suspended_threads_.erase(
        std::remove_if(suspended_threads_.begin(), suspended_threads_.end(),
                        [](const GuestThread& t) { return !t.alive; }),
        suspended_threads_.end());

    jit_->Regs() = saved_regs;
    jit_->SetCpsr(saved_cpsr);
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
