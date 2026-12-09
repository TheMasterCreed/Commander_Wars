#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <queue>
#include <span>
#include <vector>

#include "ai/coordinator/coordinatorcommon.h"

namespace Coordinator
{
    // Travel direction from the previous tile into the entered tile, as PathFindingSystem::Directions.
    enum class EntryDirection : std::int8_t
    {
        West = 0,
        East = 1,
        South = 2,
        North = 3,
    };

    constexpr std::int32_t ENTRY_DIRECTION_COUNT = 4;

    constexpr std::array<EntryDirection, ENTRY_DIRECTION_COUNT> ENTRY_DIRECTIONS{
        EntryDirection::West,
        EntryDirection::East,
        EntryDirection::South,
        EntryDirection::North,
    };

    constexpr std::int32_t IMPASSABLE_COST = -1;
    constexpr std::int32_t UNREACHABLE = -1;
    constexpr std::int32_t DIAL_MAX_EDGE_COST = 32;
    constexpr std::int32_t ACTIVATION_DIAL_MAX_MP = 32;

    struct StepVector
    {
        std::int32_t dx;
        std::int32_t dy;
    };

    // Only meaningful for a 4-adjacent step.
    constexpr EntryDirection entryDirection(std::int32_t fromX, std::int32_t fromY, std::int32_t toX, std::int32_t toY)
    {
        if (toX < fromX)
        {
            return EntryDirection::West;
        }
        if (toX > fromX)
        {
            return EntryDirection::East;
        }
        if (toY > fromY)
        {
            return EntryDirection::South;
        }
        return EntryDirection::North;
    }

    constexpr StepVector entryStep(EntryDirection direction)
    {
        switch (direction)
        {
            case EntryDirection::West:
                return StepVector{-1, 0};
            case EntryDirection::East:
                return StepVector{1, 0};
            case EntryDirection::South:
                return StepVector{0, 1};
            case EntryDirection::North:
                return StepVector{0, -1};
        }
        return StepVector{0, 0};
    }

    static_assert(entryStep(entryDirection(0, 0, 1, 0)).dx == 1, "east means x increased");
    static_assert(entryStep(entryDirection(0, 1, 0, 0)).dy == -1, "north means y decreased");

    class MobilityCostGrid
    {
    public:
        MobilityCostGrid() = default;

        MobilityCostGrid(std::int32_t width, std::int32_t height);

        std::int32_t width() const
        {
            return m_width;
        }

        std::int32_t height() const
        {
            return m_height;
        }

        bool onGrid(std::int32_t x, std::int32_t y) const
        {
            return x >= 0 && y >= 0 && x < m_width && y < m_height;
        }

        std::int32_t cost(std::int32_t x, std::int32_t y, EntryDirection direction) const
        {
            if (!onGrid(x, y))
            {
                return IMPASSABLE_COST;
            }
            return m_costs[index(x, y, direction)];
        }

        std::int32_t uncheckedCost(std::size_t cellIndex, EntryDirection direction) const
        {
            return m_costs[cellIndex * ENTRY_DIRECTION_COUNT + static_cast<std::size_t>(direction)];
        }

        bool tileEnterable(std::int32_t x, std::int32_t y) const
        {
            if (!onGrid(x, y))
            {
                return false;
            }
            if (m_otherNegativeEntries == 0)
            {
                return m_enterableDirections[static_cast<std::size_t>(y) * static_cast<std::size_t>(m_width) +
                                             static_cast<std::size_t>(x)] != 0;
            }
            const std::size_t base = (static_cast<std::size_t>(y) * static_cast<std::size_t>(m_width) +
                                      static_cast<std::size_t>(x)) * ENTRY_DIRECTION_COUNT;
            for (std::size_t d = 0; d < ENTRY_DIRECTION_COUNT; ++d)
            {
                if (m_costs[base + d] != IMPASSABLE_COST)
                {
                    return true;
                }
            }
            return false;
        }

        void setCost(std::int32_t x, std::int32_t y, EntryDirection direction, std::int32_t value);
        bool hasSelfPassable() const;
        bool selfPassable(std::int32_t x, std::int32_t y) const;
        void setSelfPassable(std::int32_t x, std::int32_t y, bool passable);

        std::int32_t uniformStepCost() const;
        std::span<const std::uint64_t> openTileWords() const;
        std::size_t rowWordCount() const;
        std::int32_t bitboardMaxCost() const
        {
            return m_bitboardMaxCost;
        }
        std::span<const std::uint64_t> dirCostWords(EntryDirection direction, std::int32_t cost) const;

        bool hasZeroCost() const
        {
            return m_zeroCostCount > 0;
        }

        std::int32_t maxEdgeCost() const
        {
            return m_maxCost;
        }

        void setTileCost(std::int32_t x, std::int32_t y, std::int32_t value)
        {
            for (const EntryDirection direction : ENTRY_DIRECTIONS)
            {
                setCost(x, y, direction, value);
            }
        }

        MobilityCostGrid withBlockedTiles(const std::vector<TilePoint> & tiles) const;

        friend bool operator==(const MobilityCostGrid & lhs, const MobilityCostGrid & rhs)
        {
            return lhs.m_width == rhs.m_width && lhs.m_height == rhs.m_height && lhs.m_costs == rhs.m_costs &&
                   lhs.m_hasSelfPassable == rhs.m_hasSelfPassable && lhs.m_selfPassableWords == rhs.m_selfPassableWords;
        }

    private:
        std::size_t index(std::int32_t x, std::int32_t y, EntryDirection direction) const
        {
            const std::size_t tile = static_cast<std::size_t>(y) * static_cast<std::size_t>(m_width) + static_cast<std::size_t>(x);
            return tile * ENTRY_DIRECTION_COUNT + static_cast<std::size_t>(direction);
        }

        std::int32_t m_width{0};
        std::int32_t m_height{0};
        std::vector<std::int32_t> m_costs;
        std::int32_t m_zeroCostCount{0};
        std::int32_t m_maxCost{0};
        std::size_t m_rowWordCount{0};
        std::vector<std::uint8_t> m_enterableDirections;
        std::vector<std::uint64_t> m_openTileWords;
        bool m_hasSelfPassable{false};
        std::vector<std::uint64_t> m_selfPassableWords;
        std::int32_t m_bitboardMaxCost{0};
        std::vector<std::uint64_t> m_dirCostWords;
        std::size_t m_directionalTiles{0};
        std::size_t m_otherNegativeEntries{0};
        std::size_t m_passableEntries{0};
        unsigned __int128 m_entryCostSum{0};
        unsigned __int128 m_entryCostSquareSum{0};
    };

    std::vector<std::int32_t> computeForwardDistances(const MobilityCostGrid & grid, TilePoint origin);

    // Hop-count helpers require a positive uniformStepCost() on the input grid.
    std::vector<std::int32_t> computeUniformForwardSteps(const MobilityCostGrid & grid, TilePoint origin);
    std::vector<std::int32_t> computeUniformForwardSteps(const MobilityCostGrid & grid,
                                                        std::span<const TilePoint> sources);
    std::vector<std::int32_t> computeUniformReverseSteps(const MobilityCostGrid & grid, std::span<const TilePoint> targets,
                                                        std::int32_t minRange, std::int32_t maxRange);

    std::vector<std::int32_t> seedReverseMobilityTargets(
        const MobilityCostGrid & grid, std::span<const TilePoint> targets,
        std::int32_t minRange, std::int32_t maxRange, std::span<std::int32_t> distances);

    std::vector<std::int32_t> computeReverseDistances(const MobilityCostGrid & grid,
                                                      std::span<const TilePoint> targets,
                                                      std::int32_t minRange,
                                                      std::int32_t maxRange);

    constexpr std::int32_t UNBOUNDED_DISTANCE = -1;

    enum class FieldExpansion
    {
        FromSources,
        ToTargets,
    };

    class DistanceField
    {
    public:
        static DistanceField build(const MobilityCostGrid & grid, const std::vector<TilePoint> & sources,
                                   FieldExpansion expansion, std::int32_t maxDistance = UNBOUNDED_DISTANCE);

        std::int32_t distance(std::int32_t x, std::int32_t y) const
        {
            if (x < 0 || y < 0 || x >= m_width || y >= m_height)
            {
                return UNREACHABLE;
            }
            return m_distances[index(x, y)];
        }

        bool reachable(std::int32_t x, std::int32_t y, std::int32_t allowance) const
        {
            const std::int32_t value = distance(x, y);
            return value >= 0 && value <= allowance;
        }

    private:
        struct HeapEntry
        {
            std::int32_t distance;
            std::int64_t sequence;
            std::int32_t x;
            std::int32_t y;
        };

        // Push order breaks distance ties.
        struct HeapOrder
        {
            bool operator()(const HeapEntry & lhs, const HeapEntry & rhs) const
            {
                if (lhs.distance != rhs.distance)
                {
                    return lhs.distance > rhs.distance;
                }
                return lhs.sequence > rhs.sequence;
            }
        };

        static constexpr EntryDirection oppositeDirection(EntryDirection direction)
        {
            switch (direction)
            {
                case EntryDirection::West:
                    return EntryDirection::East;
                case EntryDirection::East:
                    return EntryDirection::West;
                case EntryDirection::South:
                    return EntryDirection::North;
                case EntryDirection::North:
                    return EntryDirection::South;
            }
            return EntryDirection::North;
        }

        // Both charge the tile being entered; ToTargets enters the settled tile, FromSources the neighbour.
        static std::int32_t stepCost(const MobilityCostGrid & grid, FieldExpansion expansion,
                                     const TilePoint & settled, const TilePoint & neighbour);

        static constexpr std::array<EntryDirection, ENTRY_DIRECTION_COUNT> EXPANSION_ORDER{
            EntryDirection::East,
            EntryDirection::West,
            EntryDirection::South,
            EntryDirection::North,
        };

        DistanceField(std::int32_t width, std::int32_t height)
            : m_width(std::max(width, 0)),
              m_height(std::max(height, 0)),
              m_distances(static_cast<std::size_t>(m_width) * static_cast<std::size_t>(m_height), UNREACHABLE)
        {
        }

        std::size_t index(std::int32_t x, std::int32_t y) const
        {
            return static_cast<std::size_t>(y) * static_cast<std::size_t>(m_width) + static_cast<std::size_t>(x);
        }

        std::int32_t m_width{0};
        std::int32_t m_height{0};
        std::vector<std::int32_t> m_distances;
    };

    // Expand until the read set settles rather than until a turn count is reached.
    constexpr std::int32_t UNBOUNDED_ACTIVATIONS = -1;

    constexpr std::int32_t arrivalActivationsOf(std::int32_t completedBoundaries)
    {
        return completedBoundaries + 1;
    }

    // Strictly greater, so an arrival exactly on the limit still gets a label to be priced.
    constexpr bool beyondActivationLimit(std::int32_t arrivalActivations, std::int32_t activationLimit)
    {
        return activationLimit != UNBOUNDED_ACTIVATIONS && arrivalActivations > activationLimit;
    }

    // Turn boundaries, not summed cost. One instance is reused across builds; a generation stamp replaces clearing.
    class ActivationField
    {
    public:
        struct Limits
        {
            // Empty occupancy represents unhindered travel.
            std::span<const std::uint32_t> occupancy;
            std::uint32_t generation{0};
            std::int64_t * workLeft{nullptr};
            // Legal pass-through tiles occupied by allies cannot be used as turn endpoints.
            std::span<const std::uint32_t> occupiedStops;
            std::uint32_t stopGeneration{0};
            TilePoint moverSnapshotTile{INVALID_TILE};
            // A collision bypass allows enemy transit while preserving the occupied endpoint rule.
            std::span<const std::uint32_t> transitOnlyOpponents;
            // Optional inspected-cell bitmask populated during build for exact local cache validation.
            std::vector<std::uint64_t> * visitedMask{nullptr};
            // False lets multi-turn occupied-stop builds use word-parallel bitboards without tracking summed routeCost.
            bool trackRouteCost{true};
            // True restricts Turn-0 opposing occupancy blocking to activation == 1 so bodies never form eternal multi-turn walls.
            bool occupancyOnlyFirstActivation{false};
        };

        // An empty read set settles at once, since nothing is read from the result.
        void build(const MobilityCostGrid & grid, const TilePoint & origin, std::int32_t movementPoints,
                   std::int32_t activationLimit, const std::vector<TilePoint> & readTiles);
        // False marks an incomplete field whose labels must not be used as a quote.
        bool build(const MobilityCostGrid & grid, const TilePoint & origin, std::int32_t movementPoints,
                   std::int32_t activationLimit, std::span<const TilePoint> readTiles,
                   const Limits & limits);

        // UNREACHABLE also covers a tile the activation limit cut off, which books the same exact zero.
        std::int32_t activations(std::int32_t x, std::int32_t y,
                                 std::int32_t readLimit = UNBOUNDED_ACTIVATIONS) const;

        std::int32_t spent(std::int32_t x, std::int32_t y, std::int32_t readLimit = UNBOUNDED_ACTIVATIONS) const;

        // Summed entry cost of the very route this arrival was credited to, not the cheapest route.
        std::int32_t routeCost(std::int32_t x, std::int32_t y) const;

        // Tiles the last build settled whose label a build with this limit would also have settled.
        std::int64_t settledTiles(std::int32_t activationLimit) const;

    private:
        bool buildWithOccupiedStops(const MobilityCostGrid & grid, std::int32_t movementPoints,
                                    std::int32_t activationLimit, std::int32_t unsettledReadTiles,
                                    std::span<const TilePoint> readTiles, const Limits & limits);
        bool buildWithOccupiedStopsBitboard(const MobilityCostGrid & grid, std::int32_t movementPoints,
                                            std::int32_t activationLimit, std::int32_t unsettledReadTiles,
                                            std::span<const TilePoint> readTiles, const Limits & limits);
        void expandOccupiedStopsWave(const MobilityCostGrid & grid, std::size_t word, std::uint64_t wave,
                                     std::int32_t spent, std::int32_t movementPoints, std::int32_t maxCost,
                                     std::size_t rowWords, std::size_t totalWords, std::uint64_t tailMask);

        struct ActivationLabel
        {
            std::int32_t boundaries;
            std::int32_t spent;
            // Carried for diagnostics; it takes no part in the ordering.
            std::int32_t cost;
        };

        struct TileState
        {
            std::int64_t generation{0};
            ActivationLabel label{UNREACHABLE, 0, 0};
            bool settled{false};
            bool read{false};
        };

        struct HeapEntry
        {
            std::int32_t boundaries;
            std::int32_t spent;
            std::int32_t cost;
            std::int64_t sequence;
            std::int32_t x;
            std::int32_t y;
        };

        // Push order breaks label ties.
        struct HeapOrder
        {
            bool operator()(const HeapEntry & lhs, const HeapEntry & rhs) const
            {
                if (lhs.boundaries != rhs.boundaries)
                {
                    return lhs.boundaries > rhs.boundaries;
                }
                if (lhs.spent != rhs.spent)
                {
                    return lhs.spent > rhs.spent;
                }
                return lhs.sequence > rhs.sequence;
            }
        };

        static bool isEarlier(const ActivationLabel & candidate, const ActivationLabel & known)
        {
            if (candidate.boundaries != known.boundaries)
            {
                return candidate.boundaries < known.boundaries;
            }
            return candidate.spent < known.spent;
        }

        // Route cost only feeds diagnostics, so it saturates instead of widening the label.
        static ActivationLabel enteredLabel(const ActivationLabel & from, std::int32_t cost,
                                            std::int32_t movementPoints);

        static constexpr std::array<EntryDirection, ENTRY_DIRECTION_COUNT> EXPANSION_ORDER{
            EntryDirection::East,
            EntryDirection::West,
            EntryDirection::South,
            EntryDirection::North,
        };

        void resize(std::int32_t width, std::int32_t height);

        // A stale stamp means the tile was last touched by an older build, so it reads as untouched.
        TileState & freshState(std::size_t slot);

        // The origin's label is written before any limit test, so no read limit hides it.
        bool clippedAway(std::size_t slot, const ActivationLabel & label, std::int32_t readLimit) const;

        const ActivationLabel* reachedLabel(std::int32_t x, std::int32_t y, std::int32_t readLimit) const;

        // Only tiles the caller asked for are settled when the loop stops, so nothing else may be read.
        const TileState* readTileState(std::int32_t x, std::int32_t y) const;

        void push(const HeapEntry & entry);

        HeapEntry pop();

        std::size_t index(std::int32_t x, std::int32_t y) const
        {
            return static_cast<std::size_t>(y) * static_cast<std::size_t>(m_width) + static_cast<std::size_t>(x);
        }

        struct DialEntry
        {
            std::int32_t cost;
            std::int32_t x;
            std::int32_t y;
        };

        std::int32_t m_width{0};
        std::int32_t m_height{0};
        TilePoint m_origin{INVALID_TILE};
        struct StopDistance
        {
            std::uint64_t generation{0};
            std::int32_t spent{0};
        };
        std::uint64_t m_stopGeneration{0};
        std::vector<StopDistance> m_stopDistance;
        std::vector<TilePoint> m_stopFrontier;
        std::vector<TilePoint> m_nextStopFrontier;
        std::int64_t m_generation{0};
        bool m_routeCostTracked{true};
        std::vector<TileState> m_states;
        std::vector<HeapEntry> m_heap;
        std::vector<std::vector<DialEntry>> m_dialBuckets;
        struct BitFrontierBuf
        {
            std::vector<std::uint64_t> words;
            std::vector<std::size_t> activeWords;
        };
        std::vector<std::uint64_t> m_bbBlocked;
        std::vector<std::uint64_t> m_bbOccupied;
        std::vector<std::uint64_t> m_bbUnread;
        std::vector<std::uint64_t> m_bbEverSettled;
        std::vector<std::uint64_t> m_bbTurnSeen;
        BitFrontierBuf m_bbFrontier;
        BitFrontierBuf m_bbNextFrontier;
        std::vector<BitFrontierBuf> m_bbDialBuckets;
    };

    // Exact single-turn pathfinder matching UnitPathFindingSystem tie-breaking and column-major node order.
    class SingleTurnPathField
    {
    public:
        SingleTurnPathField() = default;

        void explore(const MobilityCostGrid & grid,
                     TilePoint origin,
                     std::int32_t movementPoints,
                     std::span<const std::uint64_t> blockedTileWords = {});

        std::int32_t targetCost(std::int32_t x, std::int32_t y) const;
        bool isReachable(std::int32_t x, std::int32_t y) const;
        std::vector<TilePoint> reachableNodes(std::int32_t exclusiveCostBound) const;
        std::vector<TilePoint> pathReversed(std::int32_t x, std::int32_t y) const;

    private:
        struct ReachedNode
        {
            std::int32_t x{0};
            std::int32_t y{0};
            std::int32_t cost{0};
        };

        std::int32_t m_width{0};
        std::int32_t m_height{0};
        TilePoint m_origin{INVALID_TILE};
        std::vector<std::int32_t> m_costs;
        std::vector<std::int8_t> m_enterDir;
        std::vector<ReachedNode> m_reached;
    };
}
