#pragma once

#include <algorithm>
#include <utility>

namespace Coordinator
{
    inline constexpr int UNIFIED_DEFAULT_MAX_THREADS = 8;
    inline constexpr int UNIFIED_HARD_MAX_THREADS = 16;

    namespace detail
    {
        bool & threadLocalInUnifiedPool();
    }

    class ScopedUnifiedThreadOverride
    {
    public:
        explicit ScopedUnifiedThreadOverride(int threads);
        ~ScopedUnifiedThreadOverride();

        ScopedUnifiedThreadOverride(const ScopedUnifiedThreadOverride &) = delete;
        ScopedUnifiedThreadOverride & operator=(const ScopedUnifiedThreadOverride &) = delete;

    private:
        int m_previous{0};
    };

    int resolvedUnifiedThreadCount(int requestedOverride = 0);

    class UnifiedThreadPool
    {
    public:
        static UnifiedThreadPool & instance();

        UnifiedThreadPool(const UnifiedThreadPool &) = delete;
        UnifiedThreadPool & operator=(const UnifiedThreadPool &) = delete;

        template <typename Fn>
        void parallelFor(int count, int maxThreads, Fn && fn)
        {
            if (count <= 0)
            {
                return;
            }
            const int effThreads = std::clamp(maxThreads, 1, UNIFIED_HARD_MAX_THREADS);
            using FnDecay = std::remove_reference_t<Fn>;
            auto trampoline = [](void * rawFn, int threadIdx, int itemIdx) {
                (*static_cast<FnDecay *>(rawFn))(threadIdx, itemIdx);
            };
            executeParallel(count, effThreads, trampoline, static_cast<void *>(&fn));
        }

    private:
        UnifiedThreadPool() = default;
        ~UnifiedThreadPool();

        void executeParallel(int count, int effThreads, void (*trampoline)(void *, int, int), void * fnPtr);
    };
}
