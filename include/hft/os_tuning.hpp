#pragma once

#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

#if defined(__x86_64__) || defined(_M_X64)
#include <x86intrin.h>
#endif

namespace hft::os {

// Hardware busy-wait hint to avoid pipeline flushes and reduce SMT contention.
static inline void cpu_relax() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#else
    std::this_thread::yield();
#endif
}

// Serializing hardware timestamp counter (RDTSCP on x86_64).
static inline uint64_t rdtscp_cycles() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    unsigned int aux = 0;
    return __rdtscp(&aux);
#else
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
#endif
}

// Calibrate TSC frequency (cycles per nanosecond) over a short monotonic window.
static inline double calibrate_tsc_ghz() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    const auto t0 = std::chrono::steady_clock::now();
    const uint64_t c0 = rdtscp_cycles();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const uint64_t c1 = rdtscp_cycles();
    const auto t1 = std::chrono::steady_clock::now();
    const double ns = static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    return (ns > 0.0) ? (static_cast<double>(c1 - c0) / ns) : 1.0;
#else
    return 1.0;
#endif
}

// Pin current thread to a specific physical/logical CPU core to eliminate
// OS scheduler migrations and L1/L2 cache cold-starts.
static inline bool pin_thread_to_core(int core_id) noexcept {
#if defined(__linux__)
    const long num_cpus = sysconf(_SC_NPROCESSORS_ONLN);
    if (core_id < 0 || core_id >= num_cpus) {
        return false;
    }
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(core_id, &cpuset);
    return pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset) == 0;
#else
    (void)core_id;
    return false;
#endif
}

// Attempt to lock process pages in RAM (prevents swap / minor page faults on hot path).
// Gracefully returns false if container/ulimit lacks CAP_IPC_LOCK.
static inline bool lock_memory_pages(size_t required_bytes = 256ULL * 1024 * 1024) noexcept {
#if defined(__linux__)
    rlimit lim{};
    if (getrlimit(RLIMIT_MEMLOCK, &lim) != 0) return false;
    if (lim.rlim_cur != RLIM_INFINITY && lim.rlim_cur < required_bytes) {
        return false; // Avoid OOM/bad_alloc when container RLIMIT_MEMLOCK is below arena size
    }
    return mlockall(MCL_CURRENT | MCL_FUTURE) == 0;
#else
    (void)required_bytes;
    return false;
#endif
}

// Pre-fault a contiguous buffer so all PTEs are resident in physical RAM before trading starts.
static inline void prefault_memory(void* ptr, size_t bytes) noexcept {
    volatile uint8_t* p = static_cast<volatile uint8_t*>(ptr);
    for (size_t i = 0; i < bytes; i += 4096) {
        p[i] = p[i];
    }
}

} // namespace hft::os
