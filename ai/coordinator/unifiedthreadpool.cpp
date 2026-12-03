#include "ai/coordinator/unifiedthreadpool.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

#include <QtDebug>
#include <QtEnvironmentVariables>

namespace Coordinator
{
    namespace detail
    {
        bool & threadLocalInUnifiedPool()
        {
            thread_local bool inPool = false;
            return inPool;
        }
    }

namespace
{
    constexpr int UNIFIED_ENV_PARSE_BASE = 10;

    int & threadLocalUnifiedThreadOverride()
    {
        thread_local int value = 0;
        return value;
    }

    class InPoolGuard
    {
    public:
        InPoolGuard()
            : m_prev(detail::threadLocalInUnifiedPool())
        {
            detail::threadLocalInUnifiedPool() = true;
        }

        ~InPoolGuard()
        {
            detail::threadLocalInUnifiedPool() = m_prev;
        }

        InPoolGuard(const InPoolGuard &) = delete;
        InPoolGuard & operator=(const InPoolGuard &) = delete;

    private:
        bool m_prev{false};
    };

    struct PoolRuntime
    {
        std::mutex mutex;
        std::condition_variable workerCv;
        std::condition_variable doneCv;
        std::mutex excMutex;
        std::exception_ptr firstException;
        std::vector<std::thread> workers;
        void (*trampoline)(void *, int, int){nullptr};
        void * fnPtr{nullptr};
        std::atomic<int> nextIdx{0};
        int itemCount{0};
        int activeHelpers{0};
        int doneHelpers{0};
        int sleepingHelpers{0};
        std::uint64_t generation{0};
        bool stopping{false};

        ~PoolRuntime()
        {
            std::vector<std::thread> toJoin;
            {
                std::lock_guard<std::mutex> lock(mutex);
                stopping = true;
                workerCv.notify_all();
                toJoin.swap(workers);
            }
            for (std::thread & worker : toJoin)
            {
                if (worker.joinable())
                {
                    worker.join();
                }
            }
        }

        void recordException(std::exception_ptr exc, int workerIdx)
        {
            std::lock_guard<std::mutex> lock(excMutex);
            if (!firstException)
            {
                firstException = exc;
                return;
            }
            try
            {
                std::rethrow_exception(exc);
            }
            catch (const std::exception & e)
            {
                qWarning("UnifiedThreadPool secondary worker %d exception: %s", workerIdx, e.what());
            }
            catch (...)
            {
                qWarning("UnifiedThreadPool secondary worker %d threw unknown exception", workerIdx);
            }
        }

        void runWorkerLoop(int workerIdx)
        {
            while (true)
            {
                const int idx = nextIdx.fetch_add(1, std::memory_order_relaxed);
                if (idx >= itemCount)
                {
                    break;
                }
                try
                {
                    trampoline(fnPtr, workerIdx, idx);
                }
                catch (...)
                {
                    recordException(std::current_exception(), workerIdx);
                }
            }
        }

        void workerMain(int workerId, std::uint64_t seenGen)
        {
            for (;;)
            {
                int batchHelpers = 0;
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    while (!stopping && generation == seenGen)
                    {
                        ++sleepingHelpers;
                        workerCv.wait(lock);
                        --sleepingHelpers;
                    }
                    if (stopping)
                    {
                        return;
                    }
                    seenGen = generation;
                    if (workerId > activeHelpers)
                    {
                        continue;
                    }
                    batchHelpers = activeHelpers;
                }

                {
                    InPoolGuard guard;
                    runWorkerLoop(workerId);
                }

                {
                    std::lock_guard<std::mutex> lock(mutex);
                    ++doneHelpers;
                    if (doneHelpers == batchHelpers)
                    {
                        doneCv.notify_one();
                    }
                }
            }
        }

        void ensureWorkersLocked(int targetHelpers)
        {
            const int current = static_cast<int>(workers.size());
            if (targetHelpers <= current)
            {
                return;
            }
            const std::uint64_t startGen = generation;
            for (int i = current; i < targetHelpers; ++i)
            {
                const int workerId = i + 1;
                workers.emplace_back([this, workerId, startGen]() {
                    workerMain(workerId, startGen);
                });
            }
        }
    };

    PoolRuntime & poolRuntime()
    {
        static PoolRuntime runtime;
        return runtime;
    }
}

    ScopedUnifiedThreadOverride::ScopedUnifiedThreadOverride(int threads)
        : m_previous(threadLocalUnifiedThreadOverride())
    {
        threadLocalUnifiedThreadOverride() = threads;
    }

    ScopedUnifiedThreadOverride::~ScopedUnifiedThreadOverride()
    {
        threadLocalUnifiedThreadOverride() = m_previous;
    }

    int resolvedUnifiedThreadCount(int requestedOverride)
    {
        if (requestedOverride > 0)
        {
            return std::clamp(requestedOverride, 1, UNIFIED_HARD_MAX_THREADS);
        }
        const int scoped = threadLocalUnifiedThreadOverride();
        if (scoped > 0)
        {
            return std::clamp(scoped, 1, UNIFIED_HARD_MAX_THREADS);
        }
        const QString env = qEnvironmentVariable("COW_UNIFIED_THREADS");
        if (!env.isEmpty())
        {
            bool ok = false;
            const int parsed = env.toInt(&ok, UNIFIED_ENV_PARSE_BASE);
            if (ok && parsed > 0)
            {
                return std::clamp(parsed, 1, UNIFIED_HARD_MAX_THREADS);
            }
        }
        const int hwCount = static_cast<int>(std::thread::hardware_concurrency());
        return std::clamp(hwCount, 1, UNIFIED_DEFAULT_MAX_THREADS);
    }

    UnifiedThreadPool & UnifiedThreadPool::instance()
    {
        static UnifiedThreadPool pool;
        return pool;
    }

    UnifiedThreadPool::~UnifiedThreadPool()
    {
        PoolRuntime & rt = poolRuntime();
        std::vector<std::thread> toJoin;
        {
            std::lock_guard<std::mutex> lock(rt.mutex);
            rt.stopping = true;
            if (rt.sleepingHelpers > 0)
            {
                rt.workerCv.notify_all();
            }
            toJoin.swap(rt.workers);
        }
        for (std::thread & worker : toJoin)
        {
            if (worker.joinable())
            {
                worker.join();
            }
        }
    }

    void UnifiedThreadPool::executeParallel(
        int count, int effThreads, void (*trampoline)(void *, int, int), void * fnPtr)
    {
        if (count <= 0 || trampoline == nullptr)
        {
            return;
        }
        if (count == 1 || effThreads <= 1 || detail::threadLocalInUnifiedPool())
        {
            InPoolGuard guard;
            for (int i = 0; i < count; ++i)
            {
                trampoline(fnPtr, 0, i);
            }
            return;
        }

        PoolRuntime & rt = poolRuntime();
        const int helpers = std::min(effThreads, count) - 1;
        {
            std::lock_guard<std::mutex> lock(rt.mutex);
            rt.ensureWorkersLocked(helpers);
            rt.trampoline = trampoline;
            rt.fnPtr = fnPtr;
            rt.itemCount = count;
            rt.activeHelpers = helpers;
            rt.doneHelpers = 0;
            rt.firstException = nullptr;
            rt.nextIdx.store(0, std::memory_order_relaxed);
            ++rt.generation;
            if (rt.sleepingHelpers > 0)
            {
                rt.workerCv.notify_all();
            }
        }

        {
            InPoolGuard guard;
            rt.runWorkerLoop(0);
        }

        std::exception_ptr rethrowExc;
        {
            std::unique_lock<std::mutex> lock(rt.mutex);
            rt.doneCv.wait(lock, [&]() {
                return rt.doneHelpers == helpers;
            });
            rt.trampoline = nullptr;
            rt.fnPtr = nullptr;
            rt.activeHelpers = 0;
            std::lock_guard<std::mutex> excLock(rt.excMutex);
            rethrowExc = rt.firstException;
            rt.firstException = nullptr;
        }

        if (rethrowExc)
        {
            std::rethrow_exception(rethrowExc);
        }
    }
}
