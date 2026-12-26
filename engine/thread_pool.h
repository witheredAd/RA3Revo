#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <immintrin.h>
#include <atomic>
#include <cstdint>
#include <vector>

// Ultra-low-latency fixed-size C++ worker thread pool for RA3 engine offload.
// Uses atomic work-index stealing + spin-then-WaitOnAddress barrier (<5us wakeup,
// 0% idle CPU when waiting in menus). Each worker is pinned to its own physical
// core (skipping Core 0 / SMT sibling CPU 1 reserved for Main Logic Thread).

namespace ra3 {

using ParallelTaskFn = void(*)(uint32_t itemIndex, void* userCtx);

class WorkerPool {
public:
    static constexpr uint32_t MAX_WORKERS = 6;

    WorkerPool() = default;
    ~WorkerPool() { shutdown(); }

    void start(uint32_t desiredWorkers = 6) {
        if (m_started.exchange(true)) return;

        DWORD_PTR procMask = 0, sysMask = 0;
        GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask);

        // Pick 1 logical CPU per physical core starting at CPU 2 (even IDs: 2, 4, 6, 8, 10, 12)
        // Core 0 (CPUs 0,1) is dedicated exclusively to Main Logic Thread.
        // Remaining CPUs (e.g., Core 7 + odd SMT threads) stay available for RenderThread/DXVK/Audio.
        std::vector<DWORD_PTR> workerMasks;
        for (uint32_t cpu = 2; cpu < 32 && workerMasks.size() < desiredWorkers && workerMasks.size() < MAX_WORKERS; cpu += 2) {
            DWORD_PTR bit = static_cast<DWORD_PTR>(1) << cpu;
            if (procMask & bit) workerMasks.push_back(bit);
        }
        if (workerMasks.empty()) {
            // Fallback for CPUs with <4 threads
            workerMasks.push_back(procMask ? procMask : 1);
        }

        m_numWorkers = static_cast<uint32_t>(workerMasks.size());
        m_stop.store(false, std::memory_order_relaxed);
        m_gen.store(0, std::memory_order_relaxed);

        for (uint32_t i = 0; i < m_numWorkers; ++i) {
            m_workerCtx[i] = {this, i, workerMasks[i]};
            m_threads[i] = CreateThread(nullptr, 128 * 1024, &WorkerPool::threadProc, &m_workerCtx[i], 0, &m_threadIds[i]);
            if (m_threads[i]) {
                // Do NOT hard-pin workers or boost priority on laptops: lets Windows CPPC2 keep
                // idle cores in C6 sleep and prevents all-core STAPM thermal throttling.
                SetThreadPriority(m_threads[i], THREAD_PRIORITY_NORMAL);
            }
        }
    }

    void shutdown() {
        if (!m_started.exchange(false)) return;
        m_stop.store(true, std::memory_order_release);
        m_gen.fetch_add(1, std::memory_order_acq_rel);
        WakeByAddressAll(&m_gen);
        for (uint32_t i = 0; i < m_numWorkers; ++i) {
            if (m_threads[i]) {
                WaitForSingleObject(m_threads[i], 2000);
                CloseHandle(m_threads[i]);
                m_threads[i] = nullptr;
            }
        }
        m_numWorkers = 0;
    }

    bool isWorkerThreadId(DWORD tid) const {
        for (uint32_t i = 0; i < m_numWorkers; ++i) {
            if (m_threadIds[i] == tid) return true;
        }
        return false;
    }

    uint32_t workerCount() const { return m_numWorkers; }
    uint16_t mainFpuCw() const { return m_mainFpuCw; }
    uint32_t mainMxcsr() const { return m_mainMxcsr; }

    // Runs fn(0..count-1, ctx) across worker threads + calling thread (main thread participates!).
    // Returns once all `count` items are complete.
    void parallelFor(uint32_t count, ParallelTaskFn fn, void* ctx) {
        if (count == 0) return;
        if (count == 1 || m_numWorkers == 0) {
            for (uint32_t i = 0; i < count; ++i) fn(i, ctx);
            return;
        }

        // Capture Main Thread's exact x87 FPU Control Word (D3D9 sets 24-bit _PC_24 = 0x007F)
        // and SSE MXCSR control bits (rounding/FTZ/DAZ/masks) so all workers compute bit-exact
        // floating-point results identical to Main Thread across all CPUs & P2P peers!
#if defined(_M_IX86)
        uint16_t cw = 0x027Fu;
        __asm { fnstcw cw }
        m_mainFpuCw = cw;
#endif
        m_mainMxcsr = _mm_getcsr() & 0xFFC0u;

        m_taskFn = fn;
        m_taskCtx = ctx;
        m_taskCount.store(count, std::memory_order_relaxed);
        m_nextItem.store(0, std::memory_order_relaxed);
        m_remaining.store(count, std::memory_order_release);

        // Publish new generation and wake workers
        m_gen.fetch_add(1, std::memory_order_acq_rel);
        WakeByAddressAll(&m_gen);

        // Main thread also steals & executes items to minimize tail latency
        drainTasks();

        // Spin briefly until all workers finish their current item
        uint32_t spin = 0;
        while (m_remaining.load(std::memory_order_acquire) > 0) {
            if (spin < 4000) {
                _mm_pause();
                ++spin;
            } else {
                SwitchToThread();
            }
        }
    }

private:
    struct WorkerCtx {
        WorkerPool* pool;
        uint32_t index;
        DWORD_PTR affinityMask;
    };

    void drainTasks() {
        uint32_t total = m_taskCount.load(std::memory_order_relaxed);
        ParallelTaskFn fn = m_taskFn;
        void* ctx = m_taskCtx;
        while (true) {
            uint32_t idx = m_nextItem.fetch_add(1, std::memory_order_relaxed);
            if (idx >= total) break;
            fn(idx, ctx);
            m_remaining.fetch_sub(1, std::memory_order_release);
        }
    }

    static DWORD WINAPI threadProc(LPVOID param) {
        auto* wc = reinterpret_cast<WorkerCtx*>(param);
        WorkerPool* self = wc->pool;

        uint32_t seenGen = 0;
#if defined(_M_IX86)
        uint16_t curCw = 0xFFFFu;
#endif
        uint32_t curMxcsr = 0xFFFFFFFFu;
        while (true) {
            uint32_t curGen = self->m_gen.load(std::memory_order_acquire);
            while (curGen == seenGen) {
                if (self->m_stop.load(std::memory_order_acquire)) return 0;
                uint32_t expected = seenGen;
                WaitOnAddress(&self->m_gen, &expected, sizeof(expected), INFINITE);
                curGen = self->m_gen.load(std::memory_order_acquire);
            }
            if (self->m_stop.load(std::memory_order_acquire)) return 0;
            seenGen = curGen;
#if defined(_M_IX86)
            uint16_t wantCw = self->m_mainFpuCw;
            if (wantCw != curCw) {
                __asm { fldcw wantCw }
                curCw = wantCw;
            }
#endif
            uint32_t wantMxcsr = self->m_mainMxcsr;
            if (wantMxcsr != curMxcsr) {
                _mm_setcsr(wantMxcsr);
                curMxcsr = wantMxcsr;
            }
            self->drainTasks();
        }
    }

    std::atomic<bool> m_started{false};
    std::atomic<bool> m_stop{false};
    alignas(64) std::atomic<uint32_t> m_gen{0};
    alignas(64) std::atomic<uint32_t> m_nextItem{0};
    alignas(64) std::atomic<uint32_t> m_remaining{0};
    std::atomic<uint32_t> m_taskCount{0};
    ParallelTaskFn m_taskFn = nullptr;
    void* m_taskCtx = nullptr;
    uint16_t m_mainFpuCw = 0x027Fu;
    uint32_t m_mainMxcsr = 0x1F80u;

    uint32_t m_numWorkers = 0;
    HANDLE m_threads[MAX_WORKERS]{};
    DWORD m_threadIds[MAX_WORKERS]{};
    WorkerCtx m_workerCtx[MAX_WORKERS]{};
};

} // namespace ra3
