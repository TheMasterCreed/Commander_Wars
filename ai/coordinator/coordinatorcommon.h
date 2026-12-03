#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Coordinator
{
    constexpr std::int32_t NO_OWNER = -1;
    constexpr std::int32_t NO_TEAM = -1;
    constexpr std::int32_t NO_UNIT = -1;
    constexpr std::int32_t TERRAIN_TARGET_ID_BASE = 100'000'000;
    constexpr std::int32_t TERRAIN_TARGET_STRIDE = 10'000;
    constexpr std::int32_t TERRAIN_HP_PER_STEP = 10;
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
}
