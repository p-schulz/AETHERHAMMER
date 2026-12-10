#pragma once
// Worker threads for the string update (EngineOptions::workers).
//
// The audio thread hands out the jobs of one sub-block through a single
// atomic ticket (generation | job count | bit mask of claimed jobs) and works
// on them itself. Job j belongs to participant j (0 = the calling thread,
// j = worker j), which keeps each job's data in one core's cache; whoever
// runs out of own work takes unclaimed jobs, so a worker that wakes up late
// only loses its job to someone else, it never holds the audio thread up. Between
// sub-blocks the workers spin; after spinUs without work (default 0.3 ms)
// they sleep on the ticket (futex) until the next publication or wake().
// A spin longer than the host's block period keeps them awake while audio
// runs: faster (no wake-up at each block) but the cores never idle. run() neither allocates nor
// locks; it makes a system call only to wake sleeping workers.
//
// The result does not depend on which thread runs which job as long as the
// jobs write disjoint memory (the engine gives every key its own output slot
// and sums the slots in a fixed order afterwards).
#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <vector>

namespace aether {

class WorkerPool {
public:
    using JobFn = void (*)(void* ctx, int job);

    WorkerPool() = default;
    WorkerPool(const WorkerPool&) = delete;
    WorkerPool& operator=(const WorkerPool&) = delete;
    ~WorkerPool() { stop(); }

    // Not realtime safe: creates or joins threads.
    void start(int workers, int spinUs = 300);
    void stop();
    int size() const { return int(threads_.size()); }

    // Runs fn(ctx, j) for every j in [0, count) on the calling thread and the
    // workers and returns when all jobs are done. count <= kMaxJobs; job j
    // goes to participant j when it is ready (0 = the calling thread).
    static constexpr int kMaxJobs = 20;
    void run(JobFn fn, void* ctx, int count);

    // Wakes sleeping workers without work (call at the start of a host block,
    // so their wake-up overlaps the serial start of the block).
    void wake();

    // Gives the workers the calling thread's scheduling policy and priority
    // (call once from the audio thread; a no-op outside Linux or when the
    // caller runs at normal priority).
    void matchPriorityOfCaller();

private:
    static constexpr int kCountBits = 20;
    static constexpr uint64_t kMask = (uint64_t(1) << kCountBits) - 1;
    static uint64_t pack(uint32_t gen, int count, uint32_t claimed) {
        return (uint64_t(gen) << (2 * kCountBits)) | (uint64_t(count) << kCountBits) | uint64_t(claimed);
    }
    bool grab(uint32_t gen, int prefer, int& job);
    void loop(int self);

    std::vector<std::thread> threads_;
    alignas(64) std::atomic<uint64_t> ticket_{0};
    alignas(64) std::atomic<int> done_{0};
    alignas(64) std::atomic<int> sleepers_{0};
    std::atomic<bool> quit_{false};
    JobFn fn_ = nullptr;   // written before the ticket's release store
    void* ctx_ = nullptr;
    uint32_t gen_ = 0;     // audio thread only
    std::chrono::microseconds spin_{300};
};

} // namespace aether
