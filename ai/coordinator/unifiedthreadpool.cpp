#include "ai/coordinator/unifiedthreadpool.h"
#include "ai/coordinator/coordinatorcommon.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

#if defined(__i386__) || defined(__x86_64__) || defined(_M_IX86) || defined(_M_X64)
#include <immintrin.h>
#elif defined(_M_ARM64)
#include <intrin.h>
#endif

#include <QCoreApplication>
#include <QEventLoop>
#include <QThread>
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
    constexpr std::chrono::milliseconds UI_PUMP_WAIT_INTERVAL{16};
    constexpr int UI_PUMP_MAX_EVENT_SLICE_MS = 5;

    struct ActiveUiPumpSession
    {
        std::mutex mtx;
        std::condition_variable mainCv;
        std::condition_variable callDoneCv;
        bool done{false};
        OffMainThreadRunFn pendingFn{nullptr};
        void * pendingCtx{nullptr};
        std::exception_ptr pendingExc;
        bool pendingComplete{false};
    };

    std::atomic<ActiveUiPumpSession *> g_activeUiPumpSession{nullptr};
    std::mutex g_uiMarshalCallMutex;

    bool & threadLocalInOffMainThreadPump()
    {
        thread_local bool active = false;
        return active;
    }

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
        std::atomic<bool> batchBusy{false};
        int itemCount{0};
        int activeHelpers{0};
        int doneHelpers{0};
        int sleepingHelpers{0};
        std::atomic<std::uint64_t> generation{0};
        bool stopping{false};

        ~PoolRuntime()
        {
            std::vector<std::thread> toJoin;
            {
                std::lock_guard<std::mutex> lock(mutex);
                stopping = true;
                generation.fetch_add(1, std::memory_order_release);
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
#if defined(__i386__) || defined(__x86_64__) || defined(_M_IX86) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
            using Clock = std::chrono::steady_clock;
            static constexpr auto FAST_BATCH_INTERVAL = std::chrono::microseconds{64};
            Clock::time_point lastBatchEnd{};
            bool rapidBatch = false;
#endif
            for (;;)
            {
#if defined(__i386__) || defined(__x86_64__) || defined(_M_IX86) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
                if (rapidBatch)
                {
                    const auto deadline = lastBatchEnd + FAST_BATCH_INTERVAL;
                    while (generation.load(std::memory_order_acquire) == seenGen && Clock::now() < deadline)
                    {
#if defined(__i386__) || defined(__x86_64__) || defined(_M_IX86) || defined(_M_X64)
                        _mm_pause();
#elif defined(_M_ARM64)
                        __yield();
#elif defined(__aarch64__)
                        __asm__ __volatile__("yield");
#endif
                    }
                }
#endif
                int batchHelpers = 0;
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    while (!stopping && generation.load(std::memory_order_relaxed) == seenGen)
                    {
                        ++sleepingHelpers;
                        workerCv.wait(lock);
                        --sleepingHelpers;
                    }
                    if (stopping)
                    {
                        return;
                    }
                    seenGen = generation.load(std::memory_order_relaxed);
#if defined(__i386__) || defined(__x86_64__) || defined(_M_IX86) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
                    rapidBatch = lastBatchEnd != Clock::time_point{} && Clock::now() - lastBatchEnd < FAST_BATCH_INTERVAL;
#endif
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
#if defined(__i386__) || defined(__x86_64__) || defined(_M_IX86) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
                    lastBatchEnd = Clock::now();
#endif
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
            const std::uint64_t startGen = generation.load(std::memory_order_relaxed);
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
        // Construct PoolRuntime first so ~UnifiedThreadPool always joins workers before ~PoolRuntime destroys mutexes.
        (void)poolRuntime();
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
            rt.generation.fetch_add(1, std::memory_order_release);
            rt.workerCv.notify_all();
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
        bool expectedBusy = false;
        if (!rt.batchBusy.compare_exchange_strong(expectedBusy, true, std::memory_order_acq_rel))
        {
            InPoolGuard guard;
            for (int i = 0; i < count; ++i)
            {
                trampoline(fnPtr, 0, i);
            }
            return;
        }
        struct BatchBusyGuard
        {
            std::atomic<bool> & flag;
            ~BatchBusyGuard() { flag.store(false, std::memory_order_release); }
        } batchGuard{rt.batchBusy};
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
            rt.generation.fetch_add(1, std::memory_order_release);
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

    void runOffMainThreadWithUiPumpImpl(OffMainThreadRunFn fn, void * ctx)
    {
        if (fn == nullptr)
        {
            return;
        }
        QThread * const uiThr = uiMainThread().load(std::memory_order_relaxed);
        QCoreApplication * const app = QCoreApplication::instance();
        const bool canOffload = uiThr != nullptr && app != nullptr && !QCoreApplication::closingDown() &&
            QThread::currentThread() == uiThr && !detail::threadLocalInUnifiedPool() &&
            !threadLocalInOffMainThreadPump() &&
            g_activeUiPumpSession.load(std::memory_order_acquire) == nullptr;
        if (!canOffload)
        {
            fn(ctx);
            return;
        }
        struct ReentryGuard
        {
            bool & flag;
            explicit ReentryGuard(bool & f) : flag(f) { flag = true; }
            ~ReentryGuard() { flag = false; }
        } guard(threadLocalInOffMainThreadPump());

        const int inheritedThreadOverride = threadLocalUnifiedThreadOverride();
        ActiveUiPumpSession session;
        struct SessionGuard
        {
            explicit SessionGuard(ActiveUiPumpSession * s)
            {
                g_activeUiPumpSession.store(s, std::memory_order_release);
            }
            ~SessionGuard() { g_activeUiPumpSession.store(nullptr, std::memory_order_release); }
        } sessionGuard(&session);
        std::exception_ptr workerExc;
        std::thread worker([&]() {
            if (inheritedThreadOverride > 0)
                threadLocalUnifiedThreadOverride() = inheritedThreadOverride;
            try { fn(ctx); }
            catch (...) { workerExc = std::current_exception(); }
            {
                std::lock_guard<std::mutex> lock(session.mtx);
                session.done = true;
            }
            session.mainCv.notify_one();
        });
        auto lastPump = std::chrono::steady_clock::now();
        for (;;)
        {
            OffMainThreadRunFn callFn = nullptr;
            void * callCtx = nullptr;
            {
                std::unique_lock<std::mutex> lock(session.mtx);
                session.mainCv.wait_for(lock, UI_PUMP_WAIT_INTERVAL, [&]() {
                    return session.done || session.pendingFn != nullptr;
                });
                if (session.pendingFn != nullptr)
                {
                    callFn = session.pendingFn;
                    callCtx = session.pendingCtx;
                    session.pendingFn = nullptr;
                    session.pendingCtx = nullptr;
                }
                else if (session.done)
                {
                    break;
                }
            }
            if (callFn != nullptr)
            {
                std::exception_ptr callExc;
                try { callFn(callCtx); }
                catch (...) { callExc = std::current_exception(); }
                {
                    std::lock_guard<std::mutex> lock(session.mtx);
                    session.pendingExc = callExc;
                    session.pendingComplete = true;
                }
                session.callDoneCv.notify_one();
                const auto now = std::chrono::steady_clock::now();
                if (now - lastPump >= UI_PUMP_WAIT_INTERVAL && !QCoreApplication::closingDown())
                {
                    lastPump = now;
                    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, UI_PUMP_MAX_EVENT_SLICE_MS);
                }
                continue;
            }
            // Keep Win32 paint and window heartbeat alive while blocking re-entrant clicks/hotkeys mid-worker.
            if (!QCoreApplication::closingDown())
            {
                lastPump = std::chrono::steady_clock::now();
                QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, UI_PUMP_MAX_EVENT_SLICE_MS);
            }
        }
        worker.join();
        if (workerExc)
        {
            std::rethrow_exception(workerExc);
        }
    }

    void runOnUiMainThreadSyncImpl(OffMainThreadRunFn fn, void * ctx)
    {
        if (fn == nullptr)
        {
            return;
        }
        QThread * const uiThr = uiMainThread().load(std::memory_order_relaxed);
        if (uiThr == nullptr || QThread::currentThread() == uiThr)
        {
            fn(ctx);
            return;
        }
        ActiveUiPumpSession * const session = g_activeUiPumpSession.load(std::memory_order_acquire);
        Q_ASSERT(session != nullptr);
        if (session == nullptr)
        {
            fn(ctx);
            return;
        }
        std::lock_guard<std::mutex> marshalLock(g_uiMarshalCallMutex);
        std::exception_ptr exc;
        {
            std::unique_lock<std::mutex> lock(session->mtx);
            session->pendingFn = fn;
            session->pendingCtx = ctx;
            session->pendingExc = nullptr;
            session->pendingComplete = false;
            session->mainCv.notify_one();
            session->callDoneCv.wait(lock, [&]() { return session->pendingComplete; });
            exc = session->pendingExc;
            session->pendingExc = nullptr;
        }
        if (exc)
        {
            std::rethrow_exception(exc);
        }
    }
}
