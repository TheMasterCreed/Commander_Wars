#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

class QThread;

namespace Coordinator
{
    constexpr std::int32_t NO_OWNER = -1;
    constexpr std::int32_t NO_TEAM = -1;
    constexpr std::int32_t NO_UNIT = -1;
    constexpr std::int32_t TERRAIN_TARGET_ID_BASE = 100'000'000;
    constexpr std::int32_t TERRAIN_TARGET_STRIDE = 10'000;
    constexpr std::int32_t TERRAIN_HP_PER_STEP = 10;
    inline constexpr double UNSET_REAL_HP = -1.0;
    constexpr char SILO_ROCKET_BUILDING_ID[] = "SILO_ROCKET";

    struct TilePoint
    {
        std::int32_t x;
        std::int32_t y;

        friend constexpr bool operator==(const TilePoint &, const TilePoint &) = default;
    };

    constexpr TilePoint INVALID_TILE{-1, -1};

    constexpr bool isTerrainTargetId(std::int32_t id)
    {
        return id >= TERRAIN_TARGET_ID_BASE;
    }

    constexpr std::int32_t encodeTerrainTargetId(TilePoint tile)
    {
        return TERRAIN_TARGET_ID_BASE + tile.y * TERRAIN_TARGET_STRIDE + tile.x;
    }

    constexpr TilePoint decodeTerrainTargetTile(std::int32_t id)
    {
        if (!isTerrainTargetId(id))
            return INVALID_TILE;
        const std::int32_t offset = id - TERRAIN_TARGET_ID_BASE;
        return TilePoint{offset % TERRAIN_TARGET_STRIDE, offset / TERRAIN_TARGET_STRIDE};
    }

    enum class ComponentKind : std::int8_t
    {
        Fire,
        Capture,
        Service,
    };

    enum class PlanBundleKind : std::int8_t
    {
        Wait,
        Move,
        Fire,
        MoveAndFire,
        Capture,
        MoveAndCapture,
        Service,
        MoveAndService,
        Compound,
    };

    enum class ServiceActionKind : std::int8_t
    {
        None,
        Repair,
        Load,
        Unload,
        SupportAll,
        SupportSingle,
        Missile,
    };

    enum class SupportActionCode : std::int8_t
    {
        None,
        Ration,
        RationMoney,
        SingleSupply,
        SingleRepair,
        SingleFreeRepair,
    };

    inline constexpr const char ACTION_ID_LOAD[] = "ACTION_LOAD";
    inline constexpr const char ACTION_ID_UNLOAD[] = "ACTION_UNLOAD";
    inline constexpr const char ACTION_ID_MISSILE[] = "ACTION_MISSILE";
    inline constexpr const char ACTION_ID_SUPPORTALL_RATION[] = "ACTION_SUPPORTALL_RATION";
    inline constexpr const char ACTION_ID_SUPPORTALL_RATION_MONEY[] = "ACTION_SUPPORTALL_RATION_MONEY";
    inline constexpr const char ACTION_ID_SUPPORTSINGLE_SUPPLY[] = "ACTION_SUPPORTSINGLE_SUPPLY";
    inline constexpr const char ACTION_ID_SUPPORTSINGLE_REPAIR[] = "ACTION_SUPPORTSINGLE_REPAIR";
    inline constexpr const char ACTION_ID_SUPPORTSINGLE_FREEREPAIR[] = "ACTION_SUPPORTSINGLE_FREEREPAIR";

    constexpr std::uint64_t COORDINATOR_HASH_GOLDEN_RATIO = 0x9e3779b97f4a7c15ULL;
    constexpr unsigned COORDINATOR_HASH_LSHIFT = 6U;
    constexpr unsigned COORDINATOR_HASH_RSHIFT = 2U;

    constexpr std::size_t hashCombine(std::size_t seed, std::size_t value)
    {
        return seed ^ (value + static_cast<std::size_t>(COORDINATOR_HASH_GOLDEN_RATIO) +
                       (seed << COORDINATOR_HASH_LSHIFT) + (seed >> COORDINATOR_HASH_RSHIFT));
    }

    using UiEventPumpFn = void (*)();

    inline std::atomic<UiEventPumpFn> & uiEventPumpHook()
    {
        static std::atomic<UiEventPumpFn> hook{nullptr};
        return hook;
    }

    inline void pumpUiEventsIfDue()
    {
        if (const UiEventPumpFn hook = uiEventPumpHook().load(std::memory_order_relaxed); hook != nullptr)
            hook();
    }

    inline std::atomic<QThread *> & uiMainThread()
    {
        static std::atomic<QThread *> thread{nullptr};
        return thread;
    }

    using OffMainThreadRunFn = void (*)(void *);

    void runOffMainThreadWithUiPumpImpl(OffMainThreadRunFn fn, void * ctx);
    void runOnUiMainThreadSyncImpl(OffMainThreadRunFn fn, void * ctx);

    template <typename Fn>
    void runOffMainThreadWithUiPump(Fn && fn)
    {
        using FnDecay = std::remove_reference_t<Fn>;
        auto trampoline = [](void * raw) {
            (*static_cast<FnDecay *>(raw))();
        };
        runOffMainThreadWithUiPumpImpl(trampoline, static_cast<void *>(&fn));
    }

    template <typename Fn>
    void runOnUiMainThreadSync(Fn && fn)
    {
        using FnDecay = std::remove_reference_t<Fn>;
        auto trampoline = [](void * raw) {
            (*static_cast<FnDecay *>(raw))();
        };
        runOnUiMainThreadSyncImpl(trampoline, static_cast<void *>(&fn));
    }
}
