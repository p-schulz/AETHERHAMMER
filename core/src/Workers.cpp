// Worker threads for the string update. See Workers.h.
#include "aether/Workers.h"

#include <algorithm>
#include <chrono>

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace aether {

namespace {

inline void cpuRelax() {
#if defined(__x86_64__) || defined(__i386__)
    _mm_pause();
#elif defined(__aarch64__) || defined(__arm__)
    asm volatile("yield" ::: "memory");
#endif
}


// The audio thread runs process() with denormals flushed to zero (Engine.cpp,
// DenormalGuard). Workers must compute in the same mode, or a job's result
// would depend on the thread that ran it.
void flushDenormals() {
#if defined(__aarch64__)
    uint64_t fpcr;
    asm volatile("mrs %0, fpcr" : "=r"(fpcr));
    asm volatile("msr fpcr, %0" ::"r"(fpcr | (uint64_t(1) << 24)));
#elif defined(__SSE__) || defined(__x86_64__)
    _mm_setcsr(_mm_getcsr() | 0x8040);
#endif
}

} // namespace

void WorkerPool::start(int workers, int spinUs) {
    stop();
    quit_.store(false);
    spin_ = std::chrono::microseconds(std::max(0, spinUs));
    for (int i = 0; i < workers; ++i) threads_.emplace_back([this, i] { loop(i + 1); });
}

void WorkerPool::stop() {
    if (threads_.empty()) return;
    quit_.store(true, std::memory_order_seq_cst);
    gen_ = (gen_ + 1) & 0xFFFFFF;
    ticket_.store(pack(gen_, 0, 0), std::memory_order_seq_cst);
    ticket_.notify_all();
    for (auto& t : threads_) t.join();
    threads_.clear();
}

bool WorkerPool::grab(uint32_t gen, int prefer, int& job) {
    uint64_t t = ticket_.load(std::memory_order_acquire);
    for (;;) {
        if (uint32_t(t >> (2 * kCountBits)) != gen) return false;
        const int count = int((t >> kCountBits) & kMask);
        const uint32_t claimed = uint32_t(t & kMask);
        const uint32_t all = (uint32_t(1) << count) - 1;
        const uint32_t free = all & ~claimed;
        if (!free) return false;
        int j = (prefer < count && (free >> prefer) & 1u) ? prefer : __builtin_ctz(free);
        if (ticket_.compare_exchange_weak(t, t | (uint64_t(1) << j), std::memory_order_acq_rel,
                                          std::memory_order_acquire)) {
            job = j;
            return true;
        }
    }
}

void WorkerPool::run(JobFn fn, void* ctx, int count) {
    if (threads_.empty() || count <= 1) {
        for (int j = 0; j < count; ++j) fn(ctx, j);
        return;
    }
    count = std::min(count, kMaxJobs);
    fn_ = fn;
    ctx_ = ctx;
    done_.store(0, std::memory_order_relaxed);
    gen_ = (gen_ + 1) & 0xFFFFFF;
    ticket_.store(pack(gen_, count, 0), std::memory_order_seq_cst);
    if (sleepers_.load(std::memory_order_seq_cst) > 0) ticket_.notify_all();
    int job;
    while (grab(gen_, 0, job)) {
        fn(ctx, job);
        done_.fetch_add(1, std::memory_order_release);
    }
    while (done_.load(std::memory_order_acquire) < count) cpuRelax();
}

void WorkerPool::wake() {
    if (threads_.empty() || sleepers_.load(std::memory_order_seq_cst) == 0) return;
    gen_ = (gen_ + 1) & 0xFFFFFF;
    ticket_.store(pack(gen_, 0, 0), std::memory_order_seq_cst); // a generation without jobs
    ticket_.notify_all();
}

void WorkerPool::loop(int self) {
    using Clock = std::chrono::steady_clock;
    flushDenormals();
    uint32_t seen = uint32_t(ticket_.load(std::memory_order_acquire) >> (2 * kCountBits));
    auto idleSince = Clock::now();
    int spins = 0;
    while (!quit_.load(std::memory_order_relaxed)) {
        const uint64_t t = ticket_.load(std::memory_order_acquire);
        const uint32_t g = uint32_t(t >> (2 * kCountBits));
        if (g != seen) {
            seen = g;
            int job;
            while (grab(g, self, job)) {
                fn_(ctx_, job);
                done_.fetch_add(1, std::memory_order_release);
            }
            idleSince = Clock::now();
            spins = 0;
            continue;
        }
        cpuRelax();
        if (++spins < 256) continue;
        spins = 0;
        if (Clock::now() - idleSince < spin_) continue;
        // Idle: sleep until the ticket changes. Registering first and checking
        // again afterwards means run() either sees the sleeper or we see its
        // publication (both sides use sequentially consistent operations).
        sleepers_.fetch_add(1, std::memory_order_seq_cst);
        if (ticket_.load(std::memory_order_seq_cst) == t && !quit_.load(std::memory_order_seq_cst))
            ticket_.wait(t, std::memory_order_seq_cst);
        sleepers_.fetch_sub(1, std::memory_order_seq_cst);
        idleSince = Clock::now();
    }
}

void WorkerPool::matchPriorityOfCaller() {
#if defined(__linux__)
    int policy = 0;
    sched_param sp{};
    if (pthread_getschedparam(pthread_self(), &policy, &sp) != 0) return;
    if (policy != SCHED_FIFO && policy != SCHED_RR) return;
    for (auto& t : threads_) pthread_setschedparam(t.native_handle(), policy, &sp);
#endif
}

} // namespace aether
