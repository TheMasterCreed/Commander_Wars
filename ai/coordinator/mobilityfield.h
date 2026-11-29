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

        MobilityCostGrid(std::int32_t width, std::int32_t height)
            : m_width(std::max(width, 0)),
              m_height(std::max(height, 0)),
              m_costs(static_cast<std::size_t>(m_width) * static_cast<std::size_t>(m_height) * ENTRY_DIRECTION_COUNT,
                      IMPASSABLE_COST)
        {
        }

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

        void setCost(std::int32_t x, std::int32_t y, EntryDirection direction, std::int32_t value)
        {
            if (onGrid(x, y))
            {
                std::int32_t & slot = m_costs[index(x, y, direction)];
                if (slot == 0 && value != 0)
                {
                    --m_zeroCostCount;
                }
                else if (slot != 0 && value == 0)
                {
                    ++m_zeroCostCount;
                }
                slot = value;
                if (value > m_maxCost)
                {
                    m_maxCost = value;
                }
            }
        }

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

        MobilityCostGrid withBlockedTiles(const std::vector<TilePoint> & tiles) const
        {
            MobilityCostGrid grid = *this;
            for (const TilePoint & tile : tiles)
            {
                grid.setTileCost(tile.x, tile.y, IMPASSABLE_COST);
            }
            return grid;
        }

        friend bool operator==(const MobilityCostGrid & lhs, const MobilityCostGrid & rhs)
        {
            return lhs.m_width == rhs.m_width && lhs.m_height == rhs.m_height && lhs.m_costs == rhs.m_costs;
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
    };

    inline std::vector<std::int32_t> computeForwardDistances(const MobilityCostGrid & grid, TilePoint origin)
    {
        const std::int32_t w = grid.width();
        const std::int32_t h = grid.height();
        const std::size_t cells = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
        std::vector<std::int32_t> dist(cells, std::numeric_limits<std::int32_t>::max());
        if (!grid.onGrid(origin.x, origin.y))
        {
            return dist;
        }
        const std::int32_t originIdx = origin.y * w + origin.x;
        dist[static_cast<std::size_t>(originIdx)] = 0;
        if (grid.maxEdgeCost() <= DIAL_MAX_EDGE_COST)
        {
            thread_local std::vector<std::vector<std::int32_t>> buckets;
            const std::size_t numBuckets = static_cast<std::size_t>(std::max<std::int32_t>(0, grid.maxEdgeCost())) + 1;
            if (buckets.size() < numBuckets)
            {
                buckets.resize(numBuckets);
            }
            for (std::size_t b = 0; b < numBuckets; ++b)
            {
                buckets[b].clear();
            }
            buckets[0].push_back(originIdx);
            std::size_t remaining = 1;
            std::int32_t curDist = 0;
            std::size_t curBucket = 0;
            while (remaining > 0)
            {
                while (buckets[curBucket].empty())
                {
                    ++curDist;
                    if (++curBucket == numBuckets)
                    {
                        curBucket = 0;
                    }
                }
                auto & bucket = buckets[curBucket];
                for (std::size_t head = 0; head < bucket.size(); ++head)
                {
                    const std::int32_t curIdx = bucket[head];
                    --remaining;
                    if (curDist > dist[static_cast<std::size_t>(curIdx)])
                    {
                        continue;
                    }
                    const std::int32_t cx = curIdx % w;
                    const std::int32_t cy = curIdx / w;
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        const StepVector step = entryStep(dir);
                        const std::int32_t nx = cx + step.dx;
                        const std::int32_t ny = cy + step.dy;
                        if (nx < 0 || ny < 0 || nx >= w || ny >= h)
                        {
                            continue;
                        }
                        const std::size_t nextIdx = static_cast<std::size_t>(ny * w + nx);
                        const std::int32_t c = grid.uncheckedCost(nextIdx, dir);
                        if (c < 0)
                        {
                            continue;
                        }
                        const std::int32_t nd = curDist + c;
                        if (nd < dist[nextIdx])
                        {
                            dist[nextIdx] = nd;
                            std::size_t nb = curBucket + static_cast<std::size_t>(c);
                            if (nb >= numBuckets)
                            {
                                nb -= numBuckets;
                            }
                            buckets[nb].push_back(static_cast<std::int32_t>(nextIdx));
                            ++remaining;
                        }
                    }
                }
                bucket.clear();
            }
            return dist;
        }
        using Node = std::pair<std::int32_t, std::int32_t>;
        constexpr auto cmp = [](const Node & a, const Node & b) { return a.first > b.first; };
        thread_local std::vector<Node> heap;
        heap.clear();
        heap.push_back({0, originIdx});
        while (!heap.empty())
        {
            std::pop_heap(heap.begin(), heap.end(), cmp);
            const auto [d, curIdx] = heap.back();
            heap.pop_back();
            if (d > dist[static_cast<std::size_t>(curIdx)])
            {
                continue;
            }
            const std::int32_t cx = curIdx % w;
            const std::int32_t cy = curIdx / w;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const std::int32_t nx = cx + step.dx;
                const std::int32_t ny = cy + step.dy;
                if (nx < 0 || ny < 0 || nx >= w || ny >= h)
                {
                    continue;
                }
                const std::size_t nextIdx = static_cast<std::size_t>(ny * w + nx);
                const std::int32_t c = grid.uncheckedCost(nextIdx, dir);
                if (c < 0)
                {
                    continue;
                }
                const std::int32_t nd = d + c;
                if (nd < dist[nextIdx])
                {
                    dist[nextIdx] = nd;
                    heap.push_back({nd, static_cast<std::int32_t>(nextIdx)});
                    std::push_heap(heap.begin(), heap.end(), cmp);
                }
            }
        }
        return dist;
    }

    inline std::vector<std::int32_t> computeReverseDistances(const MobilityCostGrid & grid,
                                                             std::span<const TilePoint> targets,
                                                             std::int32_t minRange,
                                                             std::int32_t maxRange)
    {
        const std::int32_t w = grid.width();
        const std::int32_t h = grid.height();
        const std::size_t cells = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
        std::vector<std::int32_t> dist(cells, std::numeric_limits<std::int32_t>::max());
        if (targets.empty() || w <= 0 || h <= 0)
        {
            return dist;
        }
        const bool useDial = grid.maxEdgeCost() <= DIAL_MAX_EDGE_COST;
        thread_local std::vector<std::vector<std::int32_t>> buckets;
        using Node = std::pair<std::int32_t, std::int32_t>;
        constexpr auto cmp = [](const Node & a, const Node & b) { return a.first > b.first; };
        thread_local std::vector<Node> heap;
        std::size_t numBuckets = 1;
        if (useDial)
        {
            numBuckets = static_cast<std::size_t>(std::max<std::int32_t>(0, grid.maxEdgeCost())) + 1;
            if (buckets.size() < numBuckets)
            {
                buckets.resize(numBuckets);
            }
            for (std::size_t b = 0; b < numBuckets; ++b)
            {
                buckets[b].clear();
            }
        }
        else
        {
            heap.clear();
        }
        std::size_t remaining = 0;
        const auto seedCell = [&](std::int32_t x, std::int32_t y) {
            const std::int32_t idx = y * w + x;
            if (dist[static_cast<std::size_t>(idx)] > 0)
            {
                dist[static_cast<std::size_t>(idx)] = 0;
                if (useDial)
                {
                    buckets[0].push_back(idx);
                    ++remaining;
                }
                else
                {
                    heap.push_back({0, idx});
                    std::push_heap(heap.begin(), heap.end(), cmp);
                }
            }
        };
        for (const TilePoint t : targets)
        {
            if (!grid.onGrid(t.x, t.y))
            {
                continue;
            }
            if (minRange == 0)
            {
                seedCell(t.x, t.y);
            }
            if (maxRange >= 1)
            {
                const std::int32_t x0 = std::max<std::int32_t>(0, t.x - maxRange);
                const std::int32_t x1 = std::min<std::int32_t>(w - 1, t.x + maxRange);
                const std::int32_t y0 = std::max<std::int32_t>(0, t.y - maxRange);
                const std::int32_t y1 = std::min<std::int32_t>(h - 1, t.y + maxRange);
                for (std::int32_t y = y0; y <= y1; ++y)
                {
                    for (std::int32_t x = x0; x <= x1; ++x)
                    {
                        const std::int32_t d = std::abs(x - t.x) + std::abs(y - t.y);
                        if (d < minRange || d > maxRange || !grid.tileEnterable(x, y))
                        {
                            continue;
                        }
                        seedCell(x, y);
                    }
                }
            }
        }
        if (useDial)
        {
            std::int32_t curDist = 0;
            std::size_t curBucket = 0;
            while (remaining > 0)
            {
                while (buckets[curBucket].empty())
                {
                    ++curDist;
                    if (++curBucket == numBuckets)
                    {
                        curBucket = 0;
                    }
                }
                auto & bucket = buckets[curBucket];
                for (std::size_t head = 0; head < bucket.size(); ++head)
                {
                    const std::int32_t curIdx = bucket[head];
                    --remaining;
                    if (curDist > dist[static_cast<std::size_t>(curIdx)])
                    {
                        continue;
                    }
                    const std::int32_t cx = curIdx % w;
                    const std::int32_t cy = curIdx / w;
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        const StepVector step = entryStep(dir);
                        const std::int32_t px = cx - step.dx;
                        const std::int32_t py = cy - step.dy;
                        if (px < 0 || py < 0 || px >= w || py >= h)
                        {
                            continue;
                        }
                        const std::int32_t c = grid.uncheckedCost(static_cast<std::size_t>(curIdx), dir);
                        if (c < 0)
                        {
                            continue;
                        }
                        const std::size_t prevIdx = static_cast<std::size_t>(py * w + px);
                        const std::int32_t nd = curDist + c;
                        if (nd < dist[prevIdx])
                        {
                            dist[prevIdx] = nd;
                            std::size_t nb = curBucket + static_cast<std::size_t>(c);
                            if (nb >= numBuckets)
                            {
                                nb -= numBuckets;
                            }
                            buckets[nb].push_back(static_cast<std::int32_t>(prevIdx));
                            ++remaining;
                        }
                    }
                }
                bucket.clear();
            }
            return dist;
        }
        while (!heap.empty())
        {
            std::pop_heap(heap.begin(), heap.end(), cmp);
            const auto [d, curIdx] = heap.back();
            heap.pop_back();
            if (d > dist[static_cast<std::size_t>(curIdx)])
            {
                continue;
            }
            const std::int32_t cx = curIdx % w;
            const std::int32_t cy = curIdx / w;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const std::int32_t px = cx - step.dx;
                const std::int32_t py = cy - step.dy;
                if (px < 0 || py < 0 || px >= w || py >= h)
                {
                    continue;
                }
                const std::int32_t c = grid.uncheckedCost(static_cast<std::size_t>(curIdx), dir);
                if (c < 0)
                {
                    continue;
                }
                const std::size_t prevIdx = static_cast<std::size_t>(py * w + px);
                const std::int32_t nd = d + c;
                if (nd < dist[prevIdx])
                {
                    dist[prevIdx] = nd;
                    heap.push_back({nd, static_cast<std::int32_t>(prevIdx)});
                    std::push_heap(heap.begin(), heap.end(), cmp);
                }
            }
        }
        return dist;
    }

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
                                   FieldExpansion expansion, std::int32_t maxDistance = UNBOUNDED_DISTANCE)
        {
            DistanceField field(grid.width(), grid.height());
            const bool bounded = maxDistance != UNBOUNDED_DISTANCE;
            if (bounded && maxDistance < 0)
            {
                return field;
            }
            if (bounded && maxDistance == 0 && !grid.hasZeroCost())
            {
                for (const TilePoint & source : sources)
                {
                    if (grid.onGrid(source.x, source.y))
                    {
                        field.m_distances[field.index(source.x, source.y)] = 0;
                    }
                }
                return field;
            }
            if (grid.maxEdgeCost() <= DIAL_MAX_EDGE_COST)
            {
                const std::int32_t w = grid.width();
                const std::int32_t h = grid.height();
                thread_local std::vector<std::vector<std::int32_t>> buckets;
                const std::size_t numBuckets = static_cast<std::size_t>(std::max<std::int32_t>(0, grid.maxEdgeCost())) + 1;
                if (buckets.size() < numBuckets)
                {
                    buckets.resize(numBuckets);
                }
                for (std::size_t b = 0; b < numBuckets; ++b)
                {
                    buckets[b].clear();
                }
                std::size_t remaining = 0;
                for (const TilePoint & source : sources)
                {
                    if (!grid.onGrid(source.x, source.y))
                    {
                        continue;
                    }
                    const std::int32_t srcIdx = source.y * w + source.x;
                    if (field.m_distances[static_cast<std::size_t>(srcIdx)] != 0)
                    {
                        field.m_distances[static_cast<std::size_t>(srcIdx)] = 0;
                        buckets[0].push_back(srcIdx);
                        ++remaining;
                    }
                }
                std::int32_t curDist = 0;
                std::size_t curBucket = 0;
                while (remaining > 0)
                {
                    while (buckets[curBucket].empty())
                    {
                        ++curDist;
                        if (++curBucket == numBuckets)
                        {
                            curBucket = 0;
                        }
                    }
                    auto & bucket = buckets[curBucket];
                    for (std::size_t head = 0; head < bucket.size(); ++head)
                    {
                        const std::int32_t curIdx = bucket[head];
                        --remaining;
                        if (curDist > field.m_distances[static_cast<std::size_t>(curIdx)])
                        {
                            continue;
                        }
                        const std::int32_t cx = curIdx % w;
                        const std::int32_t cy = curIdx / w;
                        for (const EntryDirection direction : EXPANSION_ORDER)
                        {
                            const StepVector step = entryStep(direction);
                            const std::int32_t neighbourX = cx + step.dx;
                            const std::int32_t neighbourY = cy + step.dy;
                            if (neighbourX < 0 || neighbourY < 0 || neighbourX >= w || neighbourY >= h)
                            {
                                continue;
                            }
                            const std::size_t neighbourIndex = static_cast<std::size_t>(neighbourY * w + neighbourX);
                            const std::int32_t cost = expansion == FieldExpansion::FromSources
                                ? grid.uncheckedCost(neighbourIndex, direction)
                                : grid.uncheckedCost(static_cast<std::size_t>(curIdx), oppositeDirection(direction));
                            if (cost < 0)
                            {
                                continue;
                            }
                            const std::int32_t candidate = curDist + cost;
                            if (bounded && candidate > maxDistance)
                            {
                                continue;
                            }
                            const std::int32_t known = field.m_distances[neighbourIndex];
                            if (known == UNREACHABLE || candidate < known)
                            {
                                field.m_distances[neighbourIndex] = candidate;
                                std::size_t nb = curBucket + static_cast<std::size_t>(cost);
                                if (nb >= numBuckets)
                                {
                                    nb -= numBuckets;
                                }
                                buckets[nb].push_back(static_cast<std::int32_t>(neighbourIndex));
                                ++remaining;
                            }
                        }
                    }
                    bucket.clear();
                }
                return field;
            }
            std::vector<bool> settledTiles(field.m_distances.size(), false);
            std::priority_queue<HeapEntry, std::vector<HeapEntry>, HeapOrder> open;
            std::int64_t sequence = 0;
            for (const TilePoint & source : sources)
            {
                if (!grid.onGrid(source.x, source.y))
                {
                    continue;
                }
                // A mover already stands on a source, so its entry cost never applies.
                field.m_distances[field.index(source.x, source.y)] = 0;
                ++sequence;
                open.push(HeapEntry{0, sequence, source.x, source.y});
            }
            while (!open.empty())
            {
                const HeapEntry current = open.top();
                open.pop();
                const std::size_t currentIndex = field.index(current.x, current.y);
                if (settledTiles[currentIndex])
                {
                    continue;
                }
                settledTiles[currentIndex] = true;
                for (const EntryDirection direction : EXPANSION_ORDER)
                {
                    const StepVector step = entryStep(direction);
                    const std::int32_t neighbourX = current.x + step.dx;
                    const std::int32_t neighbourY = current.y + step.dy;
                    if (!grid.onGrid(neighbourX, neighbourY))
                    {
                        continue;
                    }
                    const std::size_t neighbourIndex = field.index(neighbourX, neighbourY);
                    if (settledTiles[neighbourIndex])
                    {
                        continue;
                    }
                    const std::int32_t cost = stepCost(grid, expansion, TilePoint{current.x, current.y}, TilePoint{neighbourX, neighbourY});
                    if (cost < 0)
                    {
                        continue;
                    }
                    const std::int32_t candidate = current.distance + cost;
                    if (bounded && candidate > maxDistance)
                    {
                        continue;
                    }
                    const std::int32_t known = field.m_distances[neighbourIndex];
                    if (known == UNREACHABLE || candidate < known)
                    {
                        field.m_distances[neighbourIndex] = candidate;
                        ++sequence;
                        open.push(HeapEntry{candidate, sequence, neighbourX, neighbourY});
                    }
                }
            }
            return field;
        }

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
        static std::int32_t stepCost(const MobilityCostGrid & grid, FieldExpansion expansion, const TilePoint & settled, const TilePoint & neighbour)
        {
            if (expansion == FieldExpansion::FromSources)
            {
                return grid.cost(neighbour.x, neighbour.y, entryDirection(settled.x, settled.y, neighbour.x, neighbour.y));
            }
            return grid.cost(settled.x, settled.y, entryDirection(neighbour.x, neighbour.y, settled.x, settled.y));
        }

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
        // An empty read set settles at once, since nothing is read from the result.
        void build(const MobilityCostGrid & grid, const TilePoint & origin, std::int32_t movementPoints,
                   std::int32_t activationLimit, const std::vector<TilePoint> & readTiles)
        {
            resize(grid.width(), grid.height());
            ++m_generation;
            m_heap.clear();
            m_origin = origin;
            if (!grid.onGrid(origin.x, origin.y))
            {
                return;
            }
            std::int32_t unsettledReadTiles = 0;
            for (const TilePoint & tile : readTiles)
            {
                if (!grid.onGrid(tile.x, tile.y))
                {
                    continue;
                }
                TileState & state = freshState(index(tile.x, tile.y));
                if (state.read)
                {
                    continue;
                }
                state.read = true;
                ++unsettledReadTiles;
            }
            freshState(index(origin.x, origin.y)).label = ActivationLabel{0, 0, 0};
            if (movementPoints > 0 && movementPoints <= ACTIVATION_DIAL_MAX_MP)
            {
                const std::int32_t stride = movementPoints + 1;
                const std::size_t numBuckets = static_cast<std::size_t>(movementPoints) * 2 + 1;
                if (m_dialBuckets.size() < numBuckets)
                {
                    m_dialBuckets.resize(numBuckets);
                }
                for (std::size_t b = 0; b < numBuckets; ++b)
                {
                    m_dialBuckets[b].clear();
                }
                m_dialBuckets[0].push_back(DialEntry{0, origin.x, origin.y});
                std::size_t remaining = 1;
                std::int64_t curL = 0;
                std::size_t curBucket = 0;
                while (remaining > 0 && unsettledReadTiles > 0)
                {
                    while (m_dialBuckets[curBucket].empty())
                    {
                        ++curL;
                        if (++curBucket == numBuckets)
                        {
                            curBucket = 0;
                        }
                    }
                    const std::int32_t curBoundaries = static_cast<std::int32_t>(curL / stride);
                    const std::int32_t curSpent = static_cast<std::int32_t>(curL % stride);
                    auto & bucket = m_dialBuckets[curBucket];
                    // Value-copy by index cursor so cost == 0 pushes into the active bucket stay valid.
                    for (std::size_t head = 0; head < bucket.size() && unsettledReadTiles > 0; ++head)
                    {
                        const DialEntry current = bucket[head];
                        --remaining;
                        TileState & settled = freshState(index(current.x, current.y));
                        if (settled.settled)
                        {
                            continue;
                        }
                        settled.settled = true;
                        if (settled.read)
                        {
                            --unsettledReadTiles;
                        }
                        for (const EntryDirection direction : EXPANSION_ORDER)
                        {
                            const StepVector step = entryStep(direction);
                            const std::int32_t neighbourX = current.x + step.dx;
                            const std::int32_t neighbourY = current.y + step.dy;
                            if (!grid.onGrid(neighbourX, neighbourY))
                            {
                                continue;
                            }
                            const std::size_t neighbourIdx = index(neighbourX, neighbourY);
                            const std::int32_t cost = grid.uncheckedCost(neighbourIdx, direction);
                            if (cost < 0 || cost > movementPoints)
                            {
                                continue;
                            }
                            TileState & neighbour = freshState(neighbourIdx);
                            if (neighbour.settled)
                            {
                                continue;
                            }
                            const ActivationLabel candidate =
                                enteredLabel(ActivationLabel{curBoundaries, curSpent, current.cost}, cost,
                                             movementPoints);
                            if (beyondActivationLimit(arrivalActivationsOf(candidate.boundaries), activationLimit))
                            {
                                continue;
                            }
                            if (neighbour.label.boundaries != UNREACHABLE && !isEarlier(candidate, neighbour.label))
                            {
                                continue;
                            }
                            neighbour.label = candidate;
                            const std::int64_t nextL =
                                static_cast<std::int64_t>(candidate.boundaries) * stride + candidate.spent;
                            std::size_t nextBucket = curBucket + static_cast<std::size_t>(nextL - curL);
                            if (nextBucket >= numBuckets)
                            {
                                nextBucket -= numBuckets;
                            }
                            m_dialBuckets[nextBucket].push_back(DialEntry{candidate.cost, neighbourX, neighbourY});
                            ++remaining;
                        }
                    }
                    bucket.clear();
                }
                return;
            }
            std::int64_t sequence = 0;
            push(HeapEntry{0, 0, 0, sequence, origin.x, origin.y});
            while (!m_heap.empty() && unsettledReadTiles > 0)
            {
                const HeapEntry current = pop();
                TileState & settled = freshState(index(current.x, current.y));
                if (settled.settled)
                {
                    continue;
                }
                settled.settled = true;
                if (settled.read)
                {
                    --unsettledReadTiles;
                }
                for (const EntryDirection direction : EXPANSION_ORDER)
                {
                    const StepVector step = entryStep(direction);
                    const std::int32_t neighbourX = current.x + step.dx;
                    const std::int32_t neighbourY = current.y + step.dy;
                    if (!grid.onGrid(neighbourX, neighbourY))
                    {
                        continue;
                    }
                    const std::int32_t cost = grid.cost(neighbourX, neighbourY, direction);
                    // A tile costing more than a whole allowance is never enterable, at any turn count.
                    if (cost < 0 || cost > movementPoints)
                    {
                        continue;
                    }
                    TileState & neighbour = freshState(index(neighbourX, neighbourY));
                    if (neighbour.settled)
                    {
                        continue;
                    }
                    const ActivationLabel candidate =
                        enteredLabel(ActivationLabel{current.boundaries, current.spent, current.cost}, cost,
                                     movementPoints);
                    if (beyondActivationLimit(arrivalActivationsOf(candidate.boundaries), activationLimit))
                    {
                        continue;
                    }
                    if (neighbour.label.boundaries != UNREACHABLE && !isEarlier(candidate, neighbour.label))
                    {
                        continue;
                    }
                    neighbour.label = candidate;
                    ++sequence;
                    push(HeapEntry{candidate.boundaries, candidate.spent, candidate.cost, sequence, neighbourX,
                                   neighbourY});
                }
            }
        }

        // UNREACHABLE also covers a tile the activation limit cut off, which books the same exact zero.
        // A read limit masks a wider build exactly as a build with that limit would have left the tile.
        std::int32_t activations(std::int32_t x, std::int32_t y,
                                 std::int32_t readLimit = UNBOUNDED_ACTIVATIONS) const
        {
            const ActivationLabel* pLabel = reachedLabel(x, y, readLimit);
            return pLabel == nullptr ? UNREACHABLE : arrivalActivationsOf(pLabel->boundaries);
        }

        std::int32_t spent(std::int32_t x, std::int32_t y, std::int32_t readLimit = UNBOUNDED_ACTIVATIONS) const
        {
            const ActivationLabel* pLabel = reachedLabel(x, y, readLimit);
            return pLabel == nullptr ? UNREACHABLE : pLabel->spent;
        }

        // Summed entry cost of the very route this arrival was credited to, not the cheapest route.
        std::int32_t routeCost(std::int32_t x, std::int32_t y) const
        {
            const ActivationLabel* pLabel = reachedLabel(x, y, UNBOUNDED_ACTIVATIONS);
            return pLabel == nullptr ? UNREACHABLE : pLabel->cost;
        }

#ifdef COW_COORDINATED_REFINEMENT_TESTING
        // Tiles the last build settled whose label a build with this limit would also have settled.
        std::int64_t settledTiles(std::int32_t activationLimit) const
        {
            std::int64_t settled = 0;
            for (std::size_t slot = 0; slot < m_states.size(); ++slot)
            {
                const TileState & state = m_states[slot];
                if (state.generation == m_generation && state.settled &&
                    !clippedAway(slot, state.label, activationLimit))
                {
                    ++settled;
                }
            }
            return settled;
        }
#endif

    private:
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
        static ActivationLabel enteredLabel(const ActivationLabel & from, std::int32_t cost, std::int32_t movementPoints)
        {
            const std::int32_t routeCost = static_cast<std::int32_t>(std::min<std::int64_t>(
                static_cast<std::int64_t>(from.cost) + cost, std::numeric_limits<std::int32_t>::max()));
            if (static_cast<std::int64_t>(from.spent) + cost <= movementPoints)
            {
                return ActivationLabel{from.boundaries, from.spent + cost, routeCost};
            }
            return ActivationLabel{from.boundaries + 1, cost, routeCost};
        }

        static constexpr std::array<EntryDirection, ENTRY_DIRECTION_COUNT> EXPANSION_ORDER{
            EntryDirection::East,
            EntryDirection::West,
            EntryDirection::South,
            EntryDirection::North,
        };

        void resize(std::int32_t width, std::int32_t height)
        {
            if (width == m_width && height == m_height)
            {
                return;
            }
            m_width = std::max(width, 0);
            m_height = std::max(height, 0);
            m_states.assign(static_cast<std::size_t>(m_width) * static_cast<std::size_t>(m_height), TileState{});
        }

        // A stale stamp means the tile was last touched by an older build, so it reads as untouched.
        TileState & freshState(std::size_t slot)
        {
            TileState & state = m_states[slot];
            if (state.generation != m_generation)
            {
                state = TileState{m_generation, ActivationLabel{UNREACHABLE, 0, 0}, false, false};
            }
            return state;
        }

        // The origin's label is written before any limit test, so no read limit hides it.
        bool clippedAway(std::size_t slot, const ActivationLabel & label, std::int32_t readLimit) const
        {
            return slot != index(m_origin.x, m_origin.y) &&
                beyondActivationLimit(arrivalActivationsOf(label.boundaries), readLimit);
        }

        const ActivationLabel* reachedLabel(std::int32_t x, std::int32_t y, std::int32_t readLimit) const
        {
            const TileState* pState = readTileState(x, y);
            if (pState == nullptr || pState->label.boundaries == UNREACHABLE ||
                clippedAway(index(x, y), pState->label, readLimit))
            {
                return nullptr;
            }
            return &pState->label;
        }

        // Only tiles the caller asked for are settled when the loop stops, so nothing else may be read.
        const TileState* readTileState(std::int32_t x, std::int32_t y) const
        {
            if (x < 0 || y < 0 || x >= m_width || y >= m_height)
            {
                return nullptr;
            }
            const TileState & state = m_states[index(x, y)];
            if (state.generation != m_generation || !state.read)
            {
                return nullptr;
            }
            return &state;
        }

        void push(const HeapEntry & entry)
        {
            m_heap.push_back(entry);
            std::push_heap(m_heap.begin(), m_heap.end(), HeapOrder{});
        }

        HeapEntry pop()
        {
            std::pop_heap(m_heap.begin(), m_heap.end(), HeapOrder{});
            const HeapEntry entry = m_heap.back();
            m_heap.pop_back();
            return entry;
        }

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
        std::int64_t m_generation{0};
        std::vector<TileState> m_states;
        std::vector<HeapEntry> m_heap;
        std::vector<std::vector<DialEntry>> m_dialBuckets;
    };
}
