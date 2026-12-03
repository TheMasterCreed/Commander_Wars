#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>

namespace Coordinator
{
    inline constexpr int UNIFIED_DEFAULT_MAX_THREADS = 8;
    inline constexpr int UNIFIED_HARD_MAX_THREADS = 16;
    inline constexpr int UNIFIED_ENV_PARSE_BASE = 10;
    inline constexpr int UNIFIED_POOL_SPIN_ITERS = 256;
    inline constexpr unsigned int UNIFIED_BATCH_HELPER_BITS = 8u;
    inline constexpr std::uint64_t UNIFIED_BATCH_HELPER_MASK = 0xFFULL;

    namespace detail
    {
        inline int & threadLocalUnifiedThreadOverride()
        {
            thread_local int overrideCount = 0;
            return overrideCount;
        }

        inline bool & threadLocalInUnifiedPool()
        {
            thread_local bool inPool = false;
            return inPool;
        }
    } // namespace detail

    class ScopedUnifiedThreadOverride
    {
    public:
        explicit ScopedUnifiedThreadOverride(int threads)
            : m_previous(detail::threadLocalUnifiedThreadOverride())
        {
            detail::threadLocalUnifiedThreadOverride() = threads;
        }

        ~ScopedUnifiedThreadOverride()
        {
            detail::threadLocalUnifiedThreadOverride() = m_previous;
        }

        ScopedUnifiedThreadOverride(const ScopedUnifiedThreadOverride &) = delete;
        ScopedUnifiedThreadOverride & operator=(const ScopedUnifiedThreadOverride &) = delete;

    private:
        int m_previous{0};
    };

    inline int resolvedUnifiedThreadCount(int requestedOverride = 0)
    {
        if (requestedOverride > 0)
            return std::clamp(requestedOverride, 1, UNIFIED_HARD_MAX_THREADS);
        const int scoped = detail::threadLocalUnifiedThreadOverride();
        if (scoped > 0)
            return std::clamp(scoped, 1, UNIFIED_HARD_MAX_THREADS);
        if (const char * envVal = std::getenv("COW_UNIFIED_THREADS"); envVal != nullptr && envVal[0] != '\0')
        {
            char * endPtr = nullptr;
            const long parsed = std::strtol(envVal, &endPtr, UNIFIED_ENV_PARSE_BASE);
            if (endPtr != envVal)
                return std::clamp(static_cast<int>(parsed), 1, UNIFIED_HARD_MAX_THREADS);
        }
        const unsigned int hw = std::thread::hardware_concurrency();
        const int hwCount = hw > 0 ? static_cast<int>(hw) : 1;
        return std::clamp(hwCount, 1, UNIFIED_DEFAULT_MAX_THREADS);
    }

    class UnifiedThreadPool
    {
    public:
        static UnifiedThreadPool & instance()
        {
            static UnifiedThreadPool pool;
            return pool;
        }

        UnifiedThreadPool(const UnifiedThreadPool &) = delete;
        UnifiedThreadPool & operator=(const UnifiedThreadPool &) = delete;

        template <typename Fn>
        void parallelFor(int count, int maxThreads, Fn && fn)
        {
            if (count <= 0)
                return;
            const int effThreads = std::clamp(maxThreads, 1, UNIFIED_HARD_MAX_THREADS);
            // Nested callers or tiny/single-thread batches run inline with zero lock overhead.
            if (effThreads <= 1 || count <= 1 || detail::threadLocalInUnifiedPool())
            {
                for (int i = 0; i < count; ++i)
                    fn(0, i);
                return;
            }

            std::unique_lock<std::mutex> dispatchLock(m_dispatchMutex);
            const int activeThreads = std::min(effThreads, count);
            const int helperWorkers = activeThreads - 1;
            ensureWorkers(helperWorkers);

            using FnType = std::remove_reference_t<Fn>;
            auto trampoline = [](void * ptr, int workerIdx, int itemIdx) {
                (*static_cast<FnType *>(ptr))(workerIdx, itemIdx);
            };

            {
                std::lock_guard<std::mutex> jobLock(m_jobMutex);
                m_trampoline = trampoline;
                m_fnPtr = const_cast<void *>(static_cast<const void *>(&fn));
                m_itemCount = count;
                m_activeHelpers = helperWorkers;
                m_nextItem.store(0, std::memory_order_relaxed);
                m_remainingHelpers.store(helperWorkers, std::memory_order_release);
                m_exception = nullptr;
                ++m_generation;
                // Pack generation and active helper count into one atomic token to prevent wide->narrow->wide skew.
                const std::uint64_t batchTok =
                    (m_generation << UNIFIED_BATCH_HELPER_BITS) |
                    (static_cast<std::uint64_t>(helperWorkers) & UNIFIED_BATCH_HELPER_MASK);
                m_batchToken.store(batchTok, std::memory_order_release);
            }
            m_cvWake.notify_all();

            {
                struct InPoolGuard
                {
                    bool prev;
                    InPoolGuard()
                        : prev(detail::threadLocalInUnifiedPool())
                    {
                        detail::threadLocalInUnifiedPool() = true;
                    }
                    ~InPoolGuard()
                    {
                        detail::threadLocalInUnifiedPool() = prev;
                    }
                } guard;
                runLoop(0);
            }

            for (int spin = 0; spin < UNIFIED_POOL_SPIN_ITERS &&
                               m_remainingHelpers.load(std::memory_order_acquire) > 0; ++spin)
            {
                std::this_thread::yield();
            }
            if (m_remainingHelpers.load(std::memory_order_acquire) > 0)
            {
                std::unique_lock<std::mutex> doneLock(m_doneMutex);
                m_cvDone.wait(doneLock, [&] {
                    return m_remainingHelpers.load(std::memory_order_acquire) == 0;
                });
            }

            std::exception_ptr pendingEx = m_exception;
            m_trampoline = nullptr;
            m_fnPtr = nullptr;
            m_exception = nullptr;
            dispatchLock.unlock();
            if (pendingEx)
                std::rethrow_exception(pendingEx);
        }

    private:
        UnifiedThreadPool() = default;

        ~UnifiedThreadPool()
        {
            {
                std::lock_guard<std::mutex> jobLock(m_jobMutex);
                m_stopping = true;
                m_stoppingAtomic.store(true, std::memory_order_release);
            }
            m_cvWake.notify_all();
            for (std::thread & worker : m_workers)
            {
                if (worker.joinable())
                    worker.join();
            }
        }

        void ensureWorkers(int helperCount)
        {
            const std::size_t target = static_cast<std::size_t>(std::max(0, helperCount));
            while (m_workers.size() < target)
            {
                const int workerId = static_cast<int>(m_workers.size()) + 1;
                const std::uint64_t initialGen = m_generation;
                m_workers.emplace_back([this, workerId, initialGen] {
                    workerMain(workerId, initialGen);
                });
            }
        }

        void workerMain(int workerId, std::uint64_t seenGen)
        {
            for (;;)
            {
                // Brief user-space spin avoids Windows kernel futex wakeups between back-to-back actor sweeps.
                bool wokenFast = false;
                for (int spin = 0; spin < UNIFIED_POOL_SPIN_ITERS; ++spin)
                {
                    if (m_stoppingAtomic.load(std::memory_order_acquire))
                        return;
                    const std::uint64_t tok = m_batchToken.load(std::memory_order_acquire);
                    const std::uint64_t curGen = tok >> UNIFIED_BATCH_HELPER_BITS;
                    const int curHelpers = static_cast<int>(tok & UNIFIED_BATCH_HELPER_MASK);
                    if (curGen > seenGen)
                    {
                        if (workerId <= curHelpers)
                        {
                            seenGen = curGen;
                            wokenFast = true;
                        }
                        break;
                    }
                    std::this_thread::yield();
                }
                if (!wokenFast)
                {
                    std::unique_lock<std::mutex> jobLock(m_jobMutex);
                    m_cvWake.wait(jobLock, [&] {
                        return m_stopping || (m_generation > seenGen && workerId <= m_activeHelpers);
                    });
                    if (m_stopping)
                        return;
                    seenGen = m_generation;
                }
                {
                    struct InPoolGuard
                    {
                        bool prev;
                        InPoolGuard()
                            : prev(detail::threadLocalInUnifiedPool())
                        {
                            detail::threadLocalInUnifiedPool() = true;
                        }
                        ~InPoolGuard()
                        {
                            detail::threadLocalInUnifiedPool() = prev;
                        }
                    } guard;
                    runLoop(workerId);
                }
                if (m_remainingHelpers.fetch_sub(1, std::memory_order_acq_rel) == 1)
                {
                    std::lock_guard<std::mutex> doneLock(m_doneMutex);
                    m_cvDone.notify_one();
                }
            }
        }

        void runLoop(int workerIdx)
        {
            for (;;)
            {
                const int idx = m_nextItem.fetch_add(1, std::memory_order_relaxed);
                if (idx >= m_itemCount)
                    break;
                try
                {
                    m_trampoline(m_fnPtr, workerIdx, idx);
                }
                catch (...)
                {
                    std::lock_guard<std::mutex> exLock(m_exceptionMutex);
                    if (!m_exception)
                        m_exception = std::current_exception();
                }
            }
        }

        std::mutex m_dispatchMutex;
        std::mutex m_jobMutex;
        std::mutex m_doneMutex;
        std::mutex m_exceptionMutex;
        std::condition_variable m_cvWake;
        std::condition_variable m_cvDone;
        std::vector<std::thread> m_workers;
        void (*m_trampoline)(void *, int, int){nullptr};
        void * m_fnPtr{nullptr};
        int m_itemCount{0};
        int m_activeHelpers{0};
        std::uint64_t m_generation{0};
        bool m_stopping{false};
        std::atomic<std::uint64_t> m_batchToken{0};
        std::atomic<bool> m_stoppingAtomic{false};
        std::atomic<int> m_nextItem{0};
        std::atomic<int> m_remainingHelpers{0};
        std::exception_ptr m_exception{nullptr};
    };
} // namespace Coordinator
