#include "dynarmic_emu.h"
#include <android/log.h>
#include <cstring>
#include <algorithm>
#include <optional>
#include <unistd.h>

#include "dynarmic/interface/A32/a32.h"
#include "dynarmic/interface/A32/config.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "NaviEmu", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "NaviEmu", __VA_ARGS__)

static constexpr uint32_t kReturnSvc = 0xFFFFFE;
static constexpr int kSlicesPerTurn = 10;

class DynarmicEmu::Callbacks : public Dynarmic::A32::UserCallbacks {
public:
    DynarmicEmu* emu;

    // Without this, a jump to unmapped memory reads as an endless run of ANDEQ that
    // Dynarmic keeps translating into one block until it overflows the host stack
    std::optional<std::uint32_t> MemoryReadCode(Dynarmic::A32::VAddr vaddr) override {
        if (!emu->isCode(vaddr)) return std::nullopt;
        return MemoryRead32(vaddr);
    }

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
            if (emu->retry_svc_) {
                emu->retry_svc_ = false;
                regs[15] -= 4; // thunks are ARM code, so this re-issues the SVC
                return;
            }
            emu->idle_retries_ = 0;
            regs[0] = ret;
            regs[1] = args[1]; // high word of 64-bit results, remainder of divisions
        } else {
            LOGW("Unhandled SVC #%u at PC=%08x", swi, emu->jit_->Regs()[15]);
        }
    }

    void ExceptionRaised(Dynarmic::A32::VAddr pc, Dynarmic::A32::Exception ex) override {
        if (ex == Dynarmic::A32::Exception::NoExecuteFault) {
            emu->handleBadJump(pc);
            return;
        }
        static int logged = 0;
        if (++logged <= 50) LOGW("Exception %d at %08x", (int)ex, pc);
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
    addCodeRange(return_stub_, 4);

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

        Slice r = Slice::Preempted;
        for (int i = 0; i < kSlicesPerTurn && r == Slice::Preempted && running_; i++) {
            r = runSlice();
            if (r != Slice::Returned) runPendingCalls();
        }
        if (r == Slice::Returned) {
            LOGI("Dynarmic: WinMain returned (R0=%08x)", regs[0]);
            break;
        }
    }
    LOGI("Dynarmic: execution stopped");
}

DynarmicEmu::Slice DynarmicEmu::runSlice() {
    callbacks_->resetTicks();
    guest_returned_ = false;
    yield_requested_ = false;
    jit_->Run();
    if (guest_returned_) {
        guest_returned_ = false;
        return Slice::Returned;
    }
    const bool yielded = yield_requested_;
    yield_requested_ = false;
    if (!yielded) idle_retries_ = 0;
    return yielded ? Slice::Yielded : Slice::Preempted;
}

bool DynarmicEmu::isCode(uint32_t addr) const {
    for (auto& [base, size] : code_ranges_)
        if (addr - base < size) return true;
    return false;
}

void DynarmicEmu::handleBadJump(uint32_t pc) {
    auto& regs = jit_->Regs();
    const uint32_t lr = regs[14];
    static int logged = 0;
    if (++logged <= 40) {
        LOGW("BAD JUMP to %08x tid=0x%X lr=%08x sp=%08x r0-r3=%08x %08x %08x %08x r4-r7=%08x %08x %08x %08x r12=%08x",
             pc, cur_tid_, lr, regs[13], regs[0], regs[1], regs[2], regs[3],
             regs[4], regs[5], regs[6], regs[7], regs[12]);
        // Likely return addresses on the stack give an approximate backtrace
        char trace[256] = "";
        size_t len = 0;
        for (uint32_t off = 0, found = 0; off < 0x400 && found < 12 && len < sizeof(trace) - 12; off += 4) {
            uint32_t v = read32(regs[13] + off);
            if (!(v & 3) && isCode(v) && isCode(v - 4) && (read32(v - 4) & 0x0F000000) == 0x0B000000) {
                len += snprintf(trace + len, sizeof(trace) - len, " %08x", v);
                found++;
            }
        }
        LOGW("BAD JUMP stack:%s", trace);
    }
    if (isCode(lr & ~1u) && (lr & ~1u) != pc) {
        // Treat a call through a bad pointer as a function that returned 0
        regs[0] = 0;
        regs[15] = lr & ~1u;
        uint32_t cpsr = jit_->Cpsr() & ~(1u << 5);
        if (lr & 1) cpsr |= 1u << 5;
        jit_->SetCpsr(cpsr);
        requestYield();
        jit_->HaltExecution(Dynarmic::HaltReason::UserDefined2);
    } else {
        LOGW("BAD JUMP has no return address, ending tid=0x%X", cur_tid_);
        guest_returned_ = true;
        jit_->HaltExecution(Dynarmic::HaltReason::UserDefined2);
    }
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
                                    uint32_t a2, uint32_t a3, uint32_t stack_ptr, uint32_t tid) {
    pending_calls_.push_back({func_addr, {a0, a1, a2, a3}, stack_ptr, tid});
    if (in_svc_ && jit_) {
        jit_->HaltExecution(Dynarmic::HaltReason::UserDefined2);
    }
}

uint32_t DynarmicEmu::svcArg(int i) {
    auto& regs = jit_->Regs();
    return i < 4 ? regs[i] : read32(regs[13] + (i - 4) * 4);
}

uint32_t DynarmicEmu::svcCaller() const { return jit_->Regs()[14]; }

bool DynarmicEmu::waitBlock(uint32_t timeout_ms) {
    using namespace std::chrono;
    const auto now = steady_clock::now();
    const bool may_expire = timeout_ms != kInfinite || cur_tid_ == kMainThread || cur_callback_;
    if (!cur_waiting_) {
        cur_waiting_ = true;
        cur_deadline_ = now + milliseconds(timeout_ms == kInfinite ? 5000 : timeout_ms);
    }
    requestYield();
    if (may_expire && now >= cur_deadline_) {
        cur_waiting_ = false;
        return false;
    }
    retry_svc_ = true;
    // Every thread is blocked once this many retries pass without other progress
    if (++idle_retries_ > suspended_threads_.size() + 1) usleep(500);
    return true;
}

DynarmicEmu::GuestThread DynarmicEmu::saveContext() const {
    GuestThread t;
    memcpy(t.regs, jit_->Regs().data(), sizeof(t.regs));
    memcpy(t.ext_regs, jit_->ExtRegs().data(), sizeof(t.ext_regs));
    t.cpsr = jit_->Cpsr();
    t.fpscr = jit_->Fpscr();
    t.tid = cur_tid_;
    t.callback = cur_callback_;
    t.waiting = cur_waiting_;
    t.wait_deadline = cur_deadline_;
    return t;
}

void DynarmicEmu::loadContext(const GuestThread& t) {
    memcpy(jit_->Regs().data(), t.regs, sizeof(t.regs));
    memcpy(jit_->ExtRegs().data(), t.ext_regs, sizeof(t.ext_regs));
    jit_->SetCpsr(t.cpsr);
    jit_->SetFpscr(t.fpscr);
    cur_tid_ = t.tid;
    cur_callback_ = t.callback;
    cur_waiting_ = t.waiting;
    cur_deadline_ = t.wait_deadline;
}

void DynarmicEmu::runPendingCalls() {
    if (pending_calls_.empty()) return;
    // Take the queue, so that calls queued by a callee run before it continues
    std::vector<PendingGuestCall> calls;
    calls.swap(pending_calls_);
    for (auto& call : calls) {
        if (!running_) break;
        executeGuestCall(call.func_addr, call.args[0], call.args[1],
                         call.args[2], call.args[3], call.stack_ptr, call.tid);
    }
}

void DynarmicEmu::executeGuestCall(uint32_t func_addr, uint32_t a0, uint32_t a1,
                                    uint32_t a2, uint32_t a3, uint32_t stack_ptr, uint32_t tid) {
    if (!jit_ || !running_) return;

    // Callbacks share the caller's stack, so unlike threads they must run to completion
    const bool is_thread = stack_ptr != 0;
    static int logged_callbacks = 0;
    if (is_thread || ++logged_callbacks <= 50)
        LOGI("executeGuestCall: %s func=0x%08X a0=0x%X a1=0x%X sp=0x%X tid=0x%X",
             is_thread ? "thread" : "callback", func_addr, a0, a1, stack_ptr, tid);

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
    if (is_thread) cur_tid_ = tid;
    cur_callback_ = !is_thread;
    cur_waiting_ = false;

    if (is_thread) {
        suspended_threads_.push_back(saveContext());
    } else {
        for (int slices = 1; running_; slices++) {
            const Slice r = runSlice();
            if (r == Slice::Returned) break;
            runPendingCalls();
            if (r == Slice::Yielded || slices % kSlicesPerTurn == 0) runSuspendedThreads();
        }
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

        Slice r = Slice::Preempted;
        for (int n = 0; n < kSlicesPerTurn && r == Slice::Preempted && running_; n++) {
            r = runSlice();
            if (r != Slice::Returned) runPendingCalls();
        }

        suspended_threads_[i] = saveContext();
        if (r == Slice::Returned) {
            suspended_threads_[i].alive = false;
            LOGI("Thread tid=0x%X finished", cur_tid_);
            if (thread_exit_handler_) thread_exit_handler_(cur_tid_);
        }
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

void DynarmicEmu::terminateThread(uint32_t tid) {
    for (auto& t : suspended_threads_) {
        if (t.tid != tid || t.running || !t.alive) continue;
        t.alive = false;
        LOGI("Thread tid=0x%X terminated", tid);
        if (thread_exit_handler_) thread_exit_handler_(tid);
    }
}

void DynarmicEmu::initHeap(uint32_t base, uint32_t size) {
    heap_base_ = base;
    heap_size_ = size;
    heap_used_.clear();
    heap_free_.clear();
    heap_free_sizes_.clear();
    heapInsertFree(base, size);
}

void DynarmicEmu::heapInsertFree(uint32_t addr, uint32_t size) {
    auto next = heap_free_.lower_bound(addr);
    if (next != heap_free_.end() && addr + size == next->first) {
        const uint32_t next_addr = next->first, next_size = next->second;
        heapRemoveFree(next_addr, next_size);
        size += next_size;
    }
    auto prev = heap_free_.lower_bound(addr);
    if (prev != heap_free_.begin()) {
        --prev;
        if (prev->first + prev->second == addr) {
            const uint32_t prev_addr = prev->first, prev_size = prev->second;
            heapRemoveFree(prev_addr, prev_size);
            addr = prev_addr;
            size += prev_size;
        }
    }
    heap_free_[addr] = size;
    heap_free_sizes_.insert({size, addr});
}

void DynarmicEmu::heapRemoveFree(uint32_t addr, uint32_t size) {
    heap_free_.erase(addr);
    heap_free_sizes_.erase({size, addr});
}

uint32_t DynarmicEmu::guestAlloc(uint32_t size, uint32_t align) {
    const uint64_t rounded = std::max<uint64_t>(((uint64_t)size + 15) & ~15ull, 16);
    const uint64_t need = rounded + (align - 16);
    auto it = need > heap_size_ ? heap_free_sizes_.end()
                                : heap_free_sizes_.lower_bound({(uint32_t)need, 0});
    if (it == heap_free_sizes_.end()) {
        LOGW("Guest heap exhausted! size=%u live blocks=%zu free fragments=%zu",
             size, heap_used_.size(), heap_free_.size());
        return 0;
    }
    const uint32_t free_size = it->first, free_addr = it->second;
    const uint32_t block = (uint32_t)rounded;
    const uint32_t addr = (free_addr + align - 1) & ~(align - 1);
    heapRemoveFree(free_addr, free_size);
    if (addr > free_addr) heapInsertFree(free_addr, addr - free_addr);
    const uint32_t tail = free_addr + free_size - (addr + block);
    if (tail) heapInsertFree(addr + block, tail);
    heap_used_[addr] = {block, size};
    memset(getMemPtr(addr), 0, block);
    return addr;
}

void DynarmicEmu::guestFree(uint32_t addr) {
    auto it = heap_used_.find(addr);
    if (it == heap_used_.end()) return;
    const uint32_t size = it->second.block_size;
    heap_used_.erase(it);
    heapInsertFree(addr, size);
}

uint32_t DynarmicEmu::guestSize(uint32_t addr) const {
    auto it = heap_used_.find(addr);
    return it != heap_used_.end() ? it->second.requested : 0;
}

uint32_t DynarmicEmu::guestRealloc(uint32_t addr, uint32_t size) {
    if (!addr) return guestAlloc(size);
    if (!size) { guestFree(addr); return 0; }
    const uint32_t moved = guestAlloc(size);
    if (!moved) return 0;
    memcpy(getMemPtr(moved), getMemPtr(addr), std::min(size, guestSize(addr)));
    guestFree(addr);
    return moved;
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
