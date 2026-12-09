#include "ai/coordinator/mobilityfield.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstdlib>
#include <limits>
#include <queue>

namespace Coordinator
{
    namespace
    {
        constexpr std::size_t GRID_WORD_BITS = std::numeric_limits<std::uint64_t>::digits;
        constexpr std::size_t GRID_WORD_LAST_BIT = GRID_WORD_BITS - 1;
        constexpr std::uint8_t ALL_ENTRY_BITS = (std::uint8_t{1} << ENTRY_DIRECTION_COUNT) - 1;

        std::uint64_t rowTailMask(std::size_t width)
        {
            const auto tailBits = width % GRID_WORD_BITS;
            return tailBits == 0 ? std::numeric_limits<std::uint64_t>::max() : (std::uint64_t{1} << tailBits) - 1;
        }

        void markLinearBit(std::vector<std::uint64_t> & mask, std::size_t cell)
        {
            mask[cell / GRID_WORD_BITS] |= (std::uint64_t{1} << (cell % GRID_WORD_BITS));
        }

        void markVisitedTileAndNeighbors(std::vector<std::uint64_t> & mask,
                                         std::int32_t x, std::int32_t y, std::int32_t w, std::int32_t h)
        {
            const auto uw = static_cast<std::size_t>(w);
            const auto cell = static_cast<std::size_t>(y) * uw + static_cast<std::size_t>(x);
            markLinearBit(mask, cell);
            if (x > 0)
                markLinearBit(mask, cell - 1);
            if (x + 1 < w)
                markLinearBit(mask, cell + 1);
            if (y > 0)
                markLinearBit(mask, cell - uw);
            if (y + 1 < h)
                markLinearBit(mask, cell + uw);
        }

        struct GridBitFrontier
        {
            explicit GridBitFrontier(std::size_t wordCount) : words(wordCount) {}

            void add(std::size_t word, std::uint64_t bits)
            {
                if (words[word] == 0)
                    activeWords.push_back(word);
                words[word] |= bits;
            }

            void clear()
            {
                for (const auto word : activeWords)
                    words[word] = 0;
                activeWords.clear();
            }

            std::vector<std::uint64_t> words;
            std::vector<std::size_t> activeWords;
        };

        template<bool Reverse>
        void runUniformGridDistances(const MobilityCostGrid & grid, std::int32_t stepCost,
                                     std::vector<std::int32_t> & dist, std::span<const std::int32_t> seedIndices)
        {
            const auto width = static_cast<std::size_t>(grid.width());
            const auto wordsPerRow = grid.rowWordCount();
            const auto open = grid.openTileWords();
            const auto tailBits = width % GRID_WORD_BITS;
            const auto tailMask = tailBits == 0
                ? std::numeric_limits<std::uint64_t>::max() : (std::uint64_t{1} << tailBits) - 1;
            std::vector<std::uint64_t> seen(open.size());
            GridBitFrontier current(open.size());
            GridBitFrontier next(open.size());
            for (const auto cell : seedIndices)
            {
                const auto index = static_cast<std::size_t>(cell);
                const auto x = index % width;
                const auto word = index / width * wordsPerRow + x / GRID_WORD_BITS;
                const auto bit = std::uint64_t{1} << (x % GRID_WORD_BITS);
                seen[word] |= bit;
                current.add(word, bit);
            }
            std::int64_t nextDistance = stepCost;
            const auto discover = [&](std::size_t word, std::uint64_t bits) {
                const auto column = word % wordsPerRow;
                if (column + 1 == wordsPerRow)
                    bits &= tailMask;
                if constexpr (!Reverse)
                    bits &= open[word];
                bits &= ~seen[word];
                if (bits == 0)
                    return;
                seen[word] |= bits;
                next.add(word, bits);
                const auto cellBase = word / wordsPerRow * width + column * GRID_WORD_BITS;
                while (bits != 0)
                {
                    const auto offset = static_cast<std::size_t>(std::countr_zero(bits));
                    dist[cellBase + offset] = static_cast<std::int32_t>(nextDistance);
                    bits &= bits - 1;
                }
            };
            while (!current.activeWords.empty())
            {
                for (const auto word : current.activeWords)
                {
                    auto bits = current.words[word];
                    // Reverse traversal tests the tile entered by the forward edge.
                    if constexpr (Reverse)
                        bits &= open[word];
                    if (bits == 0)
                        continue;
                    const auto column = word % wordsPerRow;
                    discover(word, (bits << 1) | (bits >> 1));
                    if (column > 0)
                        discover(word - 1, bits << (GRID_WORD_BITS - 1));
                    if (column + 1 < wordsPerRow)
                        discover(word + 1, bits >> (GRID_WORD_BITS - 1));
                    if (word >= wordsPerRow)
                        discover(word - wordsPerRow, bits);
                    if (word + wordsPerRow < open.size())
                        discover(word + wordsPerRow, bits);
                }
                current.clear();
                std::swap(current, next);
                nextDistance += stepCost;
            }
        }

        template<bool Reverse, typename PushNext>
        void relaxGridNeighbors(const MobilityCostGrid & grid,
                                std::int32_t w,
                                std::int32_t h,
                                std::vector<std::int32_t> & dist,
                                std::int32_t curIdx,
                                std::int32_t curDist,
                                PushNext & pushNext)
        {
            const std::int32_t cx = curIdx % w;
            const std::int32_t cy = curIdx / w;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const std::int32_t nx = Reverse ? (cx - step.dx) : (cx + step.dx);
                const std::int32_t ny = Reverse ? (cy - step.dy) : (cy + step.dy);
                if (nx < 0 || ny < 0 || nx >= w || ny >= h)
                {
                    continue;
                }
                const std::size_t nextIdx =
                    static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) + static_cast<std::size_t>(nx);
                const std::int32_t c = Reverse
                    ? grid.uncheckedCost(static_cast<std::size_t>(curIdx), dir)
                    : grid.uncheckedCost(nextIdx, dir);
                if (c < 0)
                {
                    continue;
                }
                const auto nextDistance = static_cast<std::int64_t>(curDist) + c;
                if (nextDistance < dist[nextIdx])
                {
                    const auto nd = static_cast<std::int32_t>(nextDistance);
                    dist[nextIdx] = nd;
                    pushNext(static_cast<std::int32_t>(nextIdx), nd, c);
                }
            }
        }

        struct DialBucketPusher
        {
            std::vector<std::vector<std::int32_t>> & buckets;
            std::size_t curBucket;
            std::size_t numBuckets;
            std::size_t & remaining;

            void operator()(std::int32_t nextIdx, std::int32_t, std::int32_t c) const
            {
                std::size_t nb = curBucket + static_cast<std::size_t>(c);
                if (nb >= numBuckets)
                {
                    nb -= numBuckets;
                }
                buckets[nb].push_back(nextIdx);
                ++remaining;
            }
        };

        using DistanceHeapNode = std::pair<std::int32_t, std::int32_t>;

        bool compareDistanceNodeMin(const DistanceHeapNode & a, const DistanceHeapNode & b)
        {
            return a.first > b.first;
        }

        struct HeapDistancePusher
        {
            std::vector<DistanceHeapNode> & heap;

            void operator()(std::int32_t nextIdx, std::int32_t nd, std::int32_t) const
            {
                heap.push_back({nd, nextIdx});
                std::push_heap(heap.begin(), heap.end(), compareDistanceNodeMin);
            }
        };

        template<bool Reverse>
        void expandBitboardWord(const MobilityCostGrid & grid,
                                std::size_t word,
                                std::uint64_t settled,
                                std::size_t rowWords,
                                std::size_t totalWords,
                                std::uint64_t tailMask,
                                std::int32_t maxCost,
                                std::int32_t remainingCap,
                                std::size_t curBucket,
                                std::size_t numBuckets,
                                std::span<const std::uint64_t> seen,
                                std::span<const std::uint64_t> blocked,
                                std::vector<GridBitFrontier> & buckets,
                                std::uint64_t & activeBucketsMask)
        {
            const std::size_t col = word % rowWords;
            const std::uint64_t sameTail = (col + 1 == rowWords) ? tailMask : std::numeric_limits<std::uint64_t>::max();
            const std::int32_t limitC = std::min(maxCost, remainingCap);
            const auto pushTo = [&](std::size_t dstWord, std::uint64_t bits, std::int32_t cost) {
                if (bits == 0)
                    return;
                bits &= ~seen[dstWord];
                if (!blocked.empty())
                    bits &= ~blocked[dstWord];
                if (bits == 0)
                    return;
                std::size_t nb = curBucket + static_cast<std::size_t>(cost);
                if (nb >= numBuckets)
                    nb -= numBuckets;
                buckets[nb].add(dstWord, bits);
                activeBucketsMask |= (std::uint64_t{1} << nb);
            };
            if constexpr (!Reverse)
            {
                const std::uint64_t eastSame = (settled << 1) & sameTail;
                const std::uint64_t eastNext = (col + 1 < rowWords) ? (settled >> GRID_WORD_LAST_BIT) : 0;
                const std::uint64_t westSame = settled >> 1;
                const std::uint64_t westPrev = (col > 0) ? (settled << GRID_WORD_LAST_BIT) : 0;
                for (std::int32_t c = 1; c <= limitC; ++c)
                {
                    const auto eastM = grid.dirCostWords(EntryDirection::East, c);
                    pushTo(word, eastSame & eastM[word], c);
                    if (eastNext != 0)
                        pushTo(word + 1, eastNext & eastM[word + 1], c);
                    const auto westM = grid.dirCostWords(EntryDirection::West, c);
                    pushTo(word, westSame & westM[word], c);
                    if (westPrev != 0)
                        pushTo(word - 1, westPrev & westM[word - 1], c);
                    if (word + rowWords < totalWords)
                    {
                        const auto southM = grid.dirCostWords(EntryDirection::South, c);
                        pushTo(word + rowWords, settled & southM[word + rowWords], c);
                    }
                    if (word >= rowWords)
                    {
                        const auto northM = grid.dirCostWords(EntryDirection::North, c);
                        pushTo(word - rowWords, settled & northM[word - rowWords], c);
                    }
                }
            }
            else
            {
                for (std::int32_t c = 1; c <= limitC; ++c)
                {
                    if (const std::uint64_t mW = settled & grid.dirCostWords(EntryDirection::West, c)[word]; mW != 0)
                    {
                        pushTo(word, (mW << 1) & sameTail, c);
                        if (col + 1 < rowWords)
                            pushTo(word + 1, mW >> GRID_WORD_LAST_BIT, c);
                    }
                    if (const std::uint64_t mE = settled & grid.dirCostWords(EntryDirection::East, c)[word]; mE != 0)
                    {
                        pushTo(word, mE >> 1, c);
                        if (col > 0)
                            pushTo(word - 1, mE << GRID_WORD_LAST_BIT, c);
                    }
                    if (word >= rowWords)
                    {
                        const std::uint64_t mS = settled & grid.dirCostWords(EntryDirection::South, c)[word];
                        pushTo(word - rowWords, mS, c);
                    }
                    if (word + rowWords < totalWords)
                    {
                        const std::uint64_t mN = settled & grid.dirCostWords(EntryDirection::North, c)[word];
                        pushTo(word + rowWords, mN, c);
                    }
                }
            }
        }

        template<bool Reverse>
        void runBitboardDialGrid(const MobilityCostGrid & grid,
                                 std::vector<std::int32_t> & dist,
                                 std::span<const std::int32_t> seedIndices,
                                 std::int32_t maxDistance)
        {
            const auto width = static_cast<std::size_t>(grid.width());
            const auto rowWords = grid.rowWordCount();
            const auto totalWords = grid.openTileWords().size();
            const auto tailMask = rowTailMask(width);
            const std::int32_t maxCost = grid.maxEdgeCost();
            const std::size_t numBuckets = static_cast<std::size_t>(maxCost) + 1;
            const bool bounded = maxDistance != UNBOUNDED_DISTANCE;

            std::vector<std::uint64_t> seen(totalWords, 0);
            std::vector<GridBitFrontier> buckets;
            buckets.reserve(numBuckets);
            for (std::size_t b = 0; b < numBuckets; ++b)
                buckets.emplace_back(totalWords);

            std::uint64_t activeBucketsMask = 0;
            for (const std::int32_t cell : seedIndices)
            {
                const auto index = static_cast<std::size_t>(cell);
                const auto x = index % width;
                const auto word = (index / width) * rowWords + x / GRID_WORD_BITS;
                const auto bit = std::uint64_t{1} << (x % GRID_WORD_BITS);
                buckets[0].add(word, bit);
                activeBucketsMask |= 1;
            }

            std::int32_t curDist = 0;
            std::size_t curBucket = 0;
            const std::span<const std::uint64_t> emptyBlocked;
            while (activeBucketsMask != 0)
            {
                while ((activeBucketsMask & (std::uint64_t{1} << curBucket)) == 0)
                {
                    ++curDist;
                    if (++curBucket == numBuckets)
                        curBucket = 0;
                }
                if (bounded && curDist > maxDistance)
                    break;
                auto & bucket = buckets[curBucket];
                activeBucketsMask &= ~(std::uint64_t{1} << curBucket);
                const std::int32_t remCap = bounded ? (maxDistance - curDist) : maxCost;
                for (const std::size_t word : bucket.activeWords)
                {
                    const std::uint64_t settled = bucket.words[word] & ~seen[word];
                    if (settled == 0)
                        continue;
                    seen[word] |= settled;
                    const std::size_t col = word % rowWords;
                    const std::size_t cellBase = (word / rowWords) * width + col * GRID_WORD_BITS;
                    std::uint64_t bits = settled;
                    while (bits != 0)
                    {
                        const auto offset = static_cast<std::size_t>(std::countr_zero(bits));
                        dist[cellBase + offset] = curDist;
                        bits &= bits - 1;
                    }
                    if (remCap >= 1)
                    {
                        expandBitboardWord<Reverse>(
                            grid, word, settled, rowWords, totalWords, tailMask, maxCost, remCap,
                            curBucket, numBuckets, seen, emptyBlocked, buckets, activeBucketsMask);
                    }
                }
                bucket.clear();
            }
        }

        template<bool Reverse>
        void runGridDijkstra(const MobilityCostGrid & grid,
                             std::vector<std::int32_t> & dist,
                             std::span<const std::int32_t> seedIndices)
        {
            const std::int32_t w = grid.width();
            const std::int32_t h = grid.height();
            const auto uniformCost = grid.uniformStepCost();
            if (uniformCost > 0 && dist.size() <=
                static_cast<std::size_t>((std::numeric_limits<std::int32_t>::max() - 1) / uniformCost) + 1)
            {
                runUniformGridDistances<Reverse>(grid, uniformCost, dist, seedIndices);
                return;
            }
            if (!grid.hasZeroCost() && grid.maxEdgeCost() >= 1 && grid.maxEdgeCost() <= DIAL_MAX_EDGE_COST &&
                grid.bitboardMaxCost() >= grid.maxEdgeCost())
            {
                runBitboardDialGrid<Reverse>(grid, dist, seedIndices, UNBOUNDED_DISTANCE);
                return;
            }
            if (grid.maxEdgeCost() <= DIAL_MAX_EDGE_COST)
            {
                const std::size_t numBuckets =
                    static_cast<std::size_t>(std::max<std::int32_t>(0, grid.maxEdgeCost())) + 1;
                std::vector<std::vector<std::int32_t>> buckets(numBuckets);
                buckets[0].assign(seedIndices.begin(), seedIndices.end());
                std::size_t remaining = seedIndices.size();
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
                    DialBucketPusher pushDial{buckets, curBucket, numBuckets, remaining};
                    for (std::size_t head = 0; head < bucket.size(); ++head)
                    {
                        const std::int32_t curIdx = bucket[head];
                        --remaining;
                        if (curDist > dist[static_cast<std::size_t>(curIdx)])
                        {
                            continue;
                        }
                        relaxGridNeighbors<Reverse>(grid, w, h, dist, curIdx, curDist, pushDial);
                    }
                    bucket.clear();
                }
                return;
            }

            std::vector<DistanceHeapNode> heap;
            heap.reserve(seedIndices.size());
            for (const std::int32_t idx : seedIndices)
            {
                heap.push_back({0, idx});
            }
            std::make_heap(heap.begin(), heap.end(), compareDistanceNodeMin);
            HeapDistancePusher pushHeap{heap};
            while (!heap.empty())
            {
                std::pop_heap(heap.begin(), heap.end(), compareDistanceNodeMin);
                const auto [d, curIdx] = heap.back();
                heap.pop_back();
                if (d > dist[static_cast<std::size_t>(curIdx)])
                {
                    continue;
                }
                relaxGridNeighbors<Reverse>(grid, w, h, dist, curIdx, d, pushHeap);
            }
        }
    }

    std::vector<std::int32_t> seedReverseMobilityTargets(
        const MobilityCostGrid & grid, std::span<const TilePoint> targets,
        std::int32_t minRange, std::int32_t maxRange, std::span<std::int32_t> dist)
    {
        const auto w = grid.width();
        const auto h = grid.height();
        std::vector<std::int32_t> seeds;
        seeds.reserve(targets.size());
        const auto seedCell = [&](std::int32_t x, std::int32_t y) {
            const std::int32_t idx = y * w + x;
            if (dist[static_cast<std::size_t>(idx)] > 0)
            {
                dist[static_cast<std::size_t>(idx)] = 0;
                seeds.push_back(idx);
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
        return seeds;
    }

    MobilityCostGrid::MobilityCostGrid(std::int32_t width, std::int32_t height)
        : m_width(std::max(width, 0)),
          m_height(std::max(height, 0)),
          m_costs(static_cast<std::size_t>(m_width) * static_cast<std::size_t>(m_height) * ENTRY_DIRECTION_COUNT,
                  IMPASSABLE_COST),
          m_rowWordCount((static_cast<std::size_t>(m_width) + GRID_WORD_BITS - 1) / GRID_WORD_BITS),
          m_enterableDirections(static_cast<std::size_t>(m_width) * static_cast<std::size_t>(m_height)),
          m_openTileWords(m_rowWordCount * static_cast<std::size_t>(m_height)),
          m_selfPassableWords(m_rowWordCount * static_cast<std::size_t>(m_height))
    {
    }

    void MobilityCostGrid::setCost(std::int32_t x, std::int32_t y, EntryDirection direction, std::int32_t value)
    {
        if (!onGrid(x, y))
            return;
        auto & slot = m_costs[index(x, y, direction)];
        if (slot == value)
            return;
        if (slot == 0)
            --m_zeroCostCount;
        if (value == 0)
            ++m_zeroCostCount;
        if (slot < IMPASSABLE_COST)
            --m_otherNegativeEntries;
        if (value < IMPASSABLE_COST)
            ++m_otherNegativeEntries;
        if (slot >= 0)
        {
            const auto cost = static_cast<std::uint64_t>(slot);
            --m_passableEntries;
            m_entryCostSum -= cost;
            m_entryCostSquareSum -= cost * cost;
        }
        if (value >= 0)
        {
            const auto cost = static_cast<std::uint64_t>(value);
            ++m_passableEntries;
            m_entryCostSum += cost;
            m_entryCostSquareSum += cost * cost;
        }
        const auto col = static_cast<std::size_t>(x);
        const auto row = static_cast<std::size_t>(y);
        const std::size_t wordIdx = row * m_rowWordCount + col / GRID_WORD_BITS;
        const std::uint64_t bit = std::uint64_t{1} << (col % GRID_WORD_BITS);
        const std::size_t wordCount = m_openTileWords.size();
        const auto dirIdx = static_cast<std::size_t>(direction);
        if (slot >= 1 && slot <= m_bitboardMaxCost)
        {
            const std::size_t oldPlane = (dirIdx * static_cast<std::size_t>(m_bitboardMaxCost) +
                                          static_cast<std::size_t>(slot - 1)) * wordCount;
            m_dirCostWords[oldPlane + wordIdx] &= ~bit;
        }
        if (value >= 1 && value <= DIAL_MAX_EDGE_COST && wordCount > 0)
        {
            if (value > m_bitboardMaxCost)
            {
                const auto oldMax = static_cast<std::size_t>(m_bitboardMaxCost);
                const auto newMax = static_cast<std::size_t>(value);
                std::vector<std::uint64_t> grown(static_cast<std::size_t>(ENTRY_DIRECTION_COUNT) * newMax * wordCount, 0);
                for (std::size_t d = 0; d < static_cast<std::size_t>(ENTRY_DIRECTION_COUNT); ++d)
                {
                    if (oldMax > 0)
                    {
                        std::copy_n(m_dirCostWords.data() + d * oldMax * wordCount, oldMax * wordCount,
                                    grown.data() + d * newMax * wordCount);
                    }
                }
                m_dirCostWords = std::move(grown);
                m_bitboardMaxCost = value;
            }
            const std::size_t newPlane = (dirIdx * static_cast<std::size_t>(m_bitboardMaxCost) +
                                          static_cast<std::size_t>(value - 1)) * wordCount;
            m_dirCostWords[newPlane + wordIdx] |= bit;
        }
        if ((slot >= 0) != (value >= 0))
        {
            auto & directions = m_enterableDirections[row * static_cast<std::size_t>(m_width) + col];
            const bool wasDirectional = directions != 0 && directions != ALL_ENTRY_BITS;
            directions ^= static_cast<std::uint8_t>(std::uint8_t{1} << static_cast<int>(direction));
            const bool isDirectional = directions != 0 && directions != ALL_ENTRY_BITS;
            if (wasDirectional)
                --m_directionalTiles;
            if (isDirectional)
                ++m_directionalTiles;
            auto & word = m_openTileWords[wordIdx];
            if (directions == 0)
                word &= ~bit;
            else
                word |= bit;
        }
        slot = value;
        m_maxCost = std::max(m_maxCost, value);
    }

    bool MobilityCostGrid::hasSelfPassable() const
    {
        return m_hasSelfPassable;
    }

    bool MobilityCostGrid::selfPassable(std::int32_t x, std::int32_t y) const
    {
        if (!onGrid(x, y) || !m_hasSelfPassable)
        {
            return false;
        }
        const auto col = static_cast<std::size_t>(x);
        const auto row = static_cast<std::size_t>(y);
        const std::size_t wordIdx = row * m_rowWordCount + col / GRID_WORD_BITS;
        const std::uint64_t bit = std::uint64_t{1} << (col % GRID_WORD_BITS);
        return (m_selfPassableWords[wordIdx] & bit) != 0;
    }

    void MobilityCostGrid::setSelfPassable(std::int32_t x, std::int32_t y, bool passable)
    {
        if (!onGrid(x, y))
        {
            return;
        }
        m_hasSelfPassable = true;
        const auto col = static_cast<std::size_t>(x);
        const auto row = static_cast<std::size_t>(y);
        const std::size_t wordIdx = row * m_rowWordCount + col / GRID_WORD_BITS;
        const std::uint64_t bit = std::uint64_t{1} << (col % GRID_WORD_BITS);
        if (passable)
        {
            m_selfPassableWords[wordIdx] |= bit;
        }
        else
        {
            m_selfPassableWords[wordIdx] &= ~bit;
        }
    }

    std::span<const std::uint64_t> MobilityCostGrid::dirCostWords(EntryDirection direction, std::int32_t cost) const
    {
        const std::size_t wordCount = m_openTileWords.size();
        const std::size_t plane = (static_cast<std::size_t>(direction) * static_cast<std::size_t>(m_bitboardMaxCost) +
                                   static_cast<std::size_t>(cost - 1)) * wordCount;
        return std::span<const std::uint64_t>(m_dirCostWords.data() + plane, wordCount);
    }

    std::int32_t MobilityCostGrid::uniformStepCost() const
    {
        if (hasZeroCost() || m_directionalTiles != 0 || m_otherNegativeEntries != 0 || m_passableEntries == 0)
            return IMPASSABLE_COST;
        const auto mean = static_cast<std::uint64_t>(m_entryCostSum / m_passableEntries);
        const auto count = static_cast<unsigned __int128>(m_passableEntries);
        // Equality of both moments proves that every traversable entry has the same cost.
        if (m_entryCostSum != count * mean || m_entryCostSquareSum != count * mean * mean)
            return IMPASSABLE_COST;
        return static_cast<std::int32_t>(mean);
    }

    std::span<const std::uint64_t> MobilityCostGrid::openTileWords() const
    {
        return m_openTileWords;
    }

    std::size_t MobilityCostGrid::rowWordCount() const
    {
        return m_rowWordCount;
    }

    MobilityCostGrid MobilityCostGrid::withBlockedTiles(const std::vector<TilePoint> & tiles) const
    {
        MobilityCostGrid grid = *this;
        for (const TilePoint & tile : tiles)
        {
            grid.setTileCost(tile.x, tile.y, IMPASSABLE_COST);
            if (grid.m_hasSelfPassable)
            {
                grid.setSelfPassable(tile.x, tile.y, false);
            }
        }
        return grid;
    }

    std::vector<std::int32_t> computeForwardDistances(const MobilityCostGrid & grid, TilePoint origin)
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
        const std::array<std::int32_t, 1> seed{originIdx};
        runGridDijkstra<false>(grid, dist, seed);
        return dist;
    }

    std::vector<std::int32_t> computeReverseDistances(const MobilityCostGrid & grid,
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
        const auto seeds = seedReverseMobilityTargets(grid, targets, minRange, maxRange, dist);
        if (!seeds.empty())
        {
            runGridDijkstra<true>(grid, dist, seeds);
        }
        return dist;
    }

    std::vector<std::int32_t> computeUniformForwardSteps(const MobilityCostGrid & grid, TilePoint origin)
    {
        const auto width = grid.width();
        std::vector<std::int32_t> steps(static_cast<std::size_t>(width) * static_cast<std::size_t>(grid.height()),
                                        std::numeric_limits<std::int32_t>::max());
        if (grid.onGrid(origin.x, origin.y))
        {
            const auto index = origin.y * width + origin.x;
            steps[static_cast<std::size_t>(index)] = 0;
            const std::array<std::int32_t, 1> seed{index};
            runUniformGridDistances<false>(grid, 1, steps, seed);
        }
        return steps;
    }

    std::vector<std::int32_t> computeUniformForwardSteps(const MobilityCostGrid & grid,
                                                        std::span<const TilePoint> sources)
    {
        if (sources.size() == 1)
            return computeUniformForwardSteps(grid, sources.front());
        const auto width = grid.width();
        std::vector<std::int32_t> steps(static_cast<std::size_t>(width) * static_cast<std::size_t>(grid.height()),
                                        std::numeric_limits<std::int32_t>::max());
        std::vector<std::int32_t> seeds;
        seeds.reserve(sources.size());
        for (const TilePoint source : sources)
        {
            if (!grid.onGrid(source.x, source.y))
                continue;
            const auto index = source.y * width + source.x;
            auto & distance = steps[static_cast<std::size_t>(index)];
            if (distance != 0)
            {
                distance = 0;
                seeds.push_back(index);
            }
        }
        if (!seeds.empty())
            runUniformGridDistances<false>(grid, 1, steps, seeds);
        return steps;
    }

    std::vector<std::int32_t> computeUniformReverseSteps(const MobilityCostGrid & grid, std::span<const TilePoint> targets,
                                                        std::int32_t minRange, std::int32_t maxRange)
    {
        std::vector<std::int32_t> steps(static_cast<std::size_t>(grid.width()) * static_cast<std::size_t>(grid.height()),
                                        std::numeric_limits<std::int32_t>::max());
        const auto seeds = seedReverseMobilityTargets(grid, targets, minRange, maxRange, steps);
        if (!seeds.empty())
            runUniformGridDistances<true>(grid, 1, steps, seeds);
        return steps;
    }

    DistanceField DistanceField::build(const MobilityCostGrid & grid, const std::vector<TilePoint> & sources,
                                       FieldExpansion expansion, std::int32_t maxDistance)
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
        if (!grid.hasZeroCost() && grid.maxEdgeCost() >= 1 && grid.maxEdgeCost() <= DIAL_MAX_EDGE_COST &&
            grid.bitboardMaxCost() >= grid.maxEdgeCost())
        {
            const std::int32_t w = grid.width();
            std::vector<std::int32_t> seeds;
            seeds.reserve(sources.size());
            for (const TilePoint & source : sources)
            {
                if (!grid.onGrid(source.x, source.y))
                    continue;
                const std::int32_t srcIdx = source.y * w + source.x;
                if (field.m_distances[static_cast<std::size_t>(srcIdx)] != 0)
                {
                    field.m_distances[static_cast<std::size_t>(srcIdx)] = 0;
                    seeds.push_back(srcIdx);
                }
            }
            if (!seeds.empty())
            {
                if (expansion == FieldExpansion::FromSources)
                    runBitboardDialGrid<false>(grid, field.m_distances, seeds, maxDistance);
                else
                    runBitboardDialGrid<true>(grid, field.m_distances, seeds, maxDistance);
            }
            return field;
        }
        if (grid.maxEdgeCost() <= DIAL_MAX_EDGE_COST)
        {
            const std::int32_t w = grid.width();
            const std::int32_t h = grid.height();
            // Avoid non-trivial thread_local destructors on MinGW libwinpthread pool teardown.
            const std::size_t numBuckets = static_cast<std::size_t>(std::max<std::int32_t>(0, grid.maxEdgeCost())) + 1;
            std::vector<std::vector<std::int32_t>> buckets(numBuckets);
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
        std::vector<std::uint8_t> settledTiles(field.m_distances.size(), 0);
        std::vector<HeapEntry> open;
        open.reserve(field.m_distances.size());
        constexpr HeapOrder heapOrder{};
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
            open.push_back(HeapEntry{0, sequence, source.x, source.y});
            std::push_heap(open.begin(), open.end(), heapOrder);
        }
        while (!open.empty())
        {
            std::pop_heap(open.begin(), open.end(), heapOrder);
            const HeapEntry current = open.back();
            open.pop_back();
            const std::size_t currentIndex = field.index(current.x, current.y);
            if (settledTiles[currentIndex] != 0)
            {
                continue;
            }
            settledTiles[currentIndex] = 1;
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
                if (settledTiles[neighbourIndex] != 0)
                {
                    continue;
                }
                const std::int32_t cost = stepCost(grid, expansion, TilePoint{current.x, current.y},
                                                   TilePoint{neighbourX, neighbourY});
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
                    open.push_back(HeapEntry{candidate, sequence, neighbourX, neighbourY});
                    std::push_heap(open.begin(), open.end(), heapOrder);
                }
            }
        }
        return field;
    }

    std::int32_t DistanceField::stepCost(const MobilityCostGrid & grid, FieldExpansion expansion,
                                         const TilePoint & settled, const TilePoint & neighbour)
    {
        if (expansion == FieldExpansion::FromSources)
        {
            return grid.cost(neighbour.x, neighbour.y, entryDirection(settled.x, settled.y, neighbour.x, neighbour.y));
        }
        return grid.cost(settled.x, settled.y, entryDirection(neighbour.x, neighbour.y, settled.x, settled.y));
    }

    void ActivationField::build(const MobilityCostGrid & grid, const TilePoint & origin, std::int32_t movementPoints,
                                std::int32_t activationLimit, const std::vector<TilePoint> & readTiles)
    {
        build(grid, origin, movementPoints, activationLimit, readTiles, {});
    }

    bool ActivationField::build(const MobilityCostGrid & grid, const TilePoint & origin, std::int32_t movementPoints,
                                std::int32_t activationLimit, std::span<const TilePoint> readTiles,
                                const Limits & limits)
    {
        constexpr std::size_t VISITED_WORD_BITS = 64;
        constexpr std::size_t VISITED_WORD_SHIFT = 6;
        constexpr std::size_t VISITED_WORD_MASK = 63;
        const auto spendSettlement = [&] {
            if (limits.workLeft == nullptr)
                return true;
            if (*limits.workLeft <= 0)
                return false;
            --*limits.workLeft;
            return true;
        };
        const auto blocked = [&](std::size_t cell) {
            return cell < limits.occupancy.size() && limits.occupancy[cell] == limits.generation;
        };
        const auto markVisited = [&](std::size_t cell) {
            if (limits.visitedMask != nullptr)
                (*limits.visitedMask)[cell >> VISITED_WORD_SHIFT] |= (std::uint64_t{1} << (cell & VISITED_WORD_MASK));
        };
        resize(grid.width(), grid.height());
        if (limits.visitedMask != nullptr)
            limits.visitedMask->assign((m_states.size() + VISITED_WORD_BITS - 1) / VISITED_WORD_BITS, 0);
        ++m_generation;
        m_routeCostTracked = true;
        m_heap.clear();
        m_origin = origin;
        if (!grid.onGrid(origin.x, origin.y))
        {
            return true;
        }
        markVisited(index(origin.x, origin.y));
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
        if (!limits.occupiedStops.empty() || !limits.transitOnlyOpponents.empty() ||
            (limits.occupancyOnlyFirstActivation && !limits.occupancy.empty()))
        {
            return buildWithOccupiedStops(grid, movementPoints, activationLimit, unsettledReadTiles, readTiles, limits);
        }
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
                    if (!spendSettlement())
                        return false;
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
                        markVisited(neighbourIdx);
                        if (blocked(neighbourIdx))
                            continue;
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
            return true;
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
            if (!spendSettlement())
                return false;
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
                markVisited(neighbourIdx);
                if (blocked(neighbourIdx))
                    continue;
                const std::int32_t cost = grid.cost(neighbourX, neighbourY, direction);
                // A tile costing more than a whole allowance is never enterable, at any turn count.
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
        return true;
    }

    void ActivationField::expandOccupiedStopsWave(const MobilityCostGrid & grid, std::size_t word, std::uint64_t wave,
                                                  std::int32_t spent, std::int32_t movementPoints, std::int32_t maxCost,
                                                  std::size_t rowWords, std::size_t totalWords, std::uint64_t tailMask)
    {
        const std::int32_t remCap = std::min(maxCost, movementPoints - spent);
        if (remCap < 1)
            return;
        const std::size_t col = word % rowWords;
        const std::uint64_t sameTail = (col + 1 == rowWords) ? tailMask : std::numeric_limits<std::uint64_t>::max();
        const std::uint64_t eastSame = (wave << 1) & sameTail;
        const std::uint64_t eastNext = (col + 1 < rowWords) ? (wave >> GRID_WORD_LAST_BIT) : 0;
        const std::uint64_t westSame = wave >> 1;
        const std::uint64_t westPrev = (col > 0) ? (wave << GRID_WORD_LAST_BIT) : 0;
        const auto push = [&](std::size_t dstW, std::uint64_t bits, std::int32_t c) {
            bits &= ~(m_bbBlocked[dstW] | m_bbTurnSeen[dstW]);
            if (bits == 0)
                return;
            auto & dst = m_bbDialBuckets[static_cast<std::size_t>(spent + c)];
            if (dst.words[dstW] == 0)
                dst.activeWords.push_back(dstW);
            dst.words[dstW] |= bits;
        };
        for (std::int32_t c = 1; c <= remCap; ++c)
        {
            const auto eastM = grid.dirCostWords(EntryDirection::East, c);
            push(word, eastSame & eastM[word], c);
            if (eastNext != 0)
                push(word + 1, eastNext & eastM[word + 1], c);
            const auto westM = grid.dirCostWords(EntryDirection::West, c);
            push(word, westSame & westM[word], c);
            if (westPrev != 0)
                push(word - 1, westPrev & westM[word - 1], c);
            if (word + rowWords < totalWords)
            {
                const auto southM = grid.dirCostWords(EntryDirection::South, c);
                push(word + rowWords, wave & southM[word + rowWords], c);
            }
            if (word >= rowWords)
            {
                const auto northM = grid.dirCostWords(EntryDirection::North, c);
                push(word - rowWords, wave & northM[word - rowWords], c);
            }
        }
    }

    bool ActivationField::buildWithOccupiedStopsBitboard(const MobilityCostGrid & grid, std::int32_t movementPoints,
                                                         std::int32_t activationLimit, std::int32_t unsettledReadTiles,
                                                         std::span<const TilePoint> readTiles, const Limits & limits)
    {
        const auto w = grid.width();
        const auto h = grid.height();
        const auto uw = static_cast<std::size_t>(w);
        const auto rowWords = grid.rowWordCount();
        const auto totalWords = grid.openTileWords().size();
        const auto tailMask = rowTailMask(uw);
        const std::int32_t maxCost = std::min(grid.maxEdgeCost(), movementPoints);
        const auto bucketCount = static_cast<std::size_t>(movementPoints) + 1;

        m_bbBlocked.assign(totalWords, 0);
        m_bbOccupied.assign(totalWords, 0);
        m_bbUnread.assign(totalWords, 0);
        m_bbEverSettled.assign(totalWords, 0);
        m_bbTurnSeen.assign(totalWords, 0);
        auto clearBuf = [&](BitFrontierBuf & buf) {
            if (buf.words.size() != totalWords)
                buf.words.assign(totalWords, 0);
            else
            {
                for (const std::size_t idx : buf.activeWords)
                    buf.words[idx] = 0;
            }
            buf.activeWords.clear();
        };
        auto addBuf = [](BitFrontierBuf & buf, std::size_t word, std::uint64_t bits) {
            if (bits == 0)
                return;
            if (buf.words[word] == 0)
                buf.activeWords.push_back(word);
            buf.words[word] |= bits;
        };
        clearBuf(m_bbFrontier);
        clearBuf(m_bbNextFrontier);
        if (m_bbDialBuckets.size() < bucketCount)
            m_bbDialBuckets.resize(bucketCount);
        for (std::size_t b = 0; b < bucketCount; ++b)
            clearBuf(m_bbDialBuckets[b]);

        const auto setGridBit = [&](std::vector<std::uint64_t> & mask, std::int32_t x, std::int32_t y) {
            const std::size_t word = static_cast<std::size_t>(y) * rowWords + static_cast<std::size_t>(x) / GRID_WORD_BITS;
            mask[word] |= (std::uint64_t{1} << (static_cast<std::size_t>(x) % GRID_WORD_BITS));
        };
        std::int32_t packX0 = 0;
        std::int32_t packX1 = w - 1;
        std::int32_t packY0 = 0;
        std::int32_t packY1 = h - 1;
        if (activationLimit > 0)
        {
            const std::int64_t maxReach = static_cast<std::int64_t>(movementPoints) *
                static_cast<std::int64_t>(activationLimit);
            packX0 = static_cast<std::int32_t>(std::max<std::int64_t>(0, static_cast<std::int64_t>(m_origin.x) - maxReach));
            packX1 = static_cast<std::int32_t>(std::min<std::int64_t>(w - 1, static_cast<std::int64_t>(m_origin.x) + maxReach));
            packY0 = static_cast<std::int32_t>(std::max<std::int64_t>(0, static_cast<std::int64_t>(m_origin.y) - maxReach));
            packY1 = static_cast<std::int32_t>(std::min<std::int64_t>(h - 1, static_cast<std::int64_t>(m_origin.y) + maxReach));
        }
        for (std::int32_t y = packY0; y <= packY1; ++y)
        {
            const std::size_t rowOff = static_cast<std::size_t>(y) * uw;
            const std::size_t wordRow = static_cast<std::size_t>(y) * rowWords;
            for (std::int32_t x = packX0; x <= packX1; ++x)
            {
                const std::size_t cell = rowOff + static_cast<std::size_t>(x);
                const std::size_t word = wordRow + static_cast<std::size_t>(x) / GRID_WORD_BITS;
                const std::uint64_t bit = std::uint64_t{1} << (static_cast<std::size_t>(x) % GRID_WORD_BITS);
                if (cell < limits.occupancy.size() && limits.occupancy[cell] == limits.generation)
                    m_bbBlocked[word] |= bit;
                const bool occAlly = cell < limits.occupiedStops.size() &&
                    limits.occupiedStops[cell] == limits.stopGeneration &&
                    (x != limits.moverSnapshotTile.x || y != limits.moverSnapshotTile.y);
                const bool occOpp = cell < limits.transitOnlyOpponents.size() &&
                    limits.transitOnlyOpponents[cell] == limits.generation;
                if (occAlly || occOpp)
                    m_bbOccupied[word] |= bit;
            }
        }
        m_routeCostTracked = (activationLimit == 1);
        auto & origin = freshState(index(m_origin.x, m_origin.y));
        if (origin.read)
            --unsettledReadTiles;
        origin.settled = true;
        setGridBit(m_bbEverSettled, m_origin.x, m_origin.y);
        for (const TilePoint tile : readTiles)
        {
            if (grid.onGrid(tile.x, tile.y) && !(tile.x == m_origin.x && tile.y == m_origin.y))
                setGridBit(m_bbUnread, tile.x, tile.y);
        }
        const std::size_t originWord = static_cast<std::size_t>(m_origin.y) * rowWords +
            static_cast<std::size_t>(m_origin.x) / GRID_WORD_BITS;
        addBuf(m_bbFrontier, originWord, std::uint64_t{1} << (static_cast<std::size_t>(m_origin.x) % GRID_WORD_BITS));

        for (std::int32_t turn = 1; !beyondActivationLimit(turn, activationLimit) &&
             unsettledReadTiles > 0 && !m_bbFrontier.activeWords.empty(); ++turn)
        {
            std::ranges::fill(m_bbTurnSeen, 0);
            clearBuf(m_bbNextFrontier);
            for (std::size_t b = 0; b < bucketCount; ++b)
                clearBuf(m_bbDialBuckets[b]);
            for (const std::size_t word : m_bbFrontier.activeWords)
                addBuf(m_bbDialBuckets[0], word, m_bbFrontier.words[word]);

            for (std::int32_t spent = 0; spent <= movementPoints && unsettledReadTiles > 0; ++spent)
            {
                auto & bucket = m_bbDialBuckets[static_cast<std::size_t>(spent)];
                if (bucket.activeWords.empty())
                    continue;
                std::int64_t wavePop = 0;
                std::int32_t readHits = 0;
                for (const std::size_t word : bucket.activeWords)
                {
                    const std::uint64_t wave = bucket.words[word] & ~m_bbTurnSeen[word];
                    if (wave == 0)
                        continue;
                    wavePop += std::popcount(wave);
                    readHits += std::popcount(wave & ~m_bbOccupied[word] & ~m_bbEverSettled[word] & m_bbUnread[word]);
                }
                const bool fastWordPath = (limits.workLeft == nullptr || *limits.workLeft >= wavePop) &&
                    readHits < unsettledReadTiles;
                if (fastWordPath)
                {
                    if (limits.workLeft != nullptr)
                        *limits.workLeft -= wavePop;
                    for (const std::size_t word : bucket.activeWords)
                    {
                        const std::uint64_t wave = bucket.words[word] & ~m_bbTurnSeen[word];
                        if (wave == 0)
                            continue;
                        m_bbTurnSeen[word] |= wave;
                        const auto y = static_cast<std::int32_t>(word / rowWords);
                        const auto xBase = static_cast<std::int32_t>((word % rowWords) * GRID_WORD_BITS);
                        if (limits.visitedMask != nullptr)
                        {
                            std::uint64_t vBits = wave;
                            while (vBits != 0)
                            {
                                const auto bitIdx = static_cast<std::int32_t>(std::countr_zero(vBits));
                                markVisitedTileAndNeighbors(*limits.visitedMask, xBase + bitIdx, y, w, h);
                                vBits &= vBits - 1;
                            }
                        }
                        const std::uint64_t newEndpoints = wave & ~m_bbOccupied[word] & ~m_bbEverSettled[word];
                        if (newEndpoints != 0)
                        {
                            m_bbEverSettled[word] |= newEndpoints;
                            addBuf(m_bbNextFrontier, word, newEndpoints);
                            const std::uint64_t newReads = newEndpoints & m_bbUnread[word];
                            if (newReads != 0)
                            {
                                m_bbUnread[word] &= ~newReads;
                                unsettledReadTiles -= std::popcount(newReads);
                            }
                            const std::int32_t rCost = (turn == 1) ? spent : UNREACHABLE;
                            std::uint64_t epBits = newEndpoints;
                            while (epBits != 0)
                            {
                                const auto bitIdx = static_cast<std::int32_t>(std::countr_zero(epBits));
                                TileState & st = freshState(index(xBase + bitIdx, y));
                                st.label = {turn - 1, spent, rCost};
                                st.settled = true;
                                epBits &= epBits - 1;
                            }
                        }
                        expandOccupiedStopsWave(grid, word, wave, spent, movementPoints, maxCost, rowWords, totalWords, tailMask);
                    }
                }
                else
                {
                    for (const std::size_t word : bucket.activeWords)
                    {
                        std::uint64_t wave = bucket.words[word] & ~m_bbTurnSeen[word];
                        const auto y = static_cast<std::int32_t>(word / rowWords);
                        const auto xBase = static_cast<std::int32_t>((word % rowWords) * GRID_WORD_BITS);
                        while (wave != 0 && unsettledReadTiles > 0)
                        {
                            const auto bitIdx = static_cast<std::int32_t>(std::countr_zero(wave));
                            const std::uint64_t bit = std::uint64_t{1} << bitIdx;
                            wave &= wave - 1;
                            if (limits.workLeft != nullptr)
                            {
                                if (*limits.workLeft <= 0)
                                    return false;
                                --*limits.workLeft;
                            }
                            m_bbTurnSeen[word] |= bit;
                            if (limits.visitedMask != nullptr)
                                markVisitedTileAndNeighbors(*limits.visitedMask, xBase + bitIdx, y, w, h);
                            if ((bit & ~m_bbOccupied[word] & ~m_bbEverSettled[word]) != 0)
                            {
                                m_bbEverSettled[word] |= bit;
                                addBuf(m_bbNextFrontier, word, bit);
                                TileState & st = freshState(index(xBase + bitIdx, y));
                                st.label = {turn - 1, spent, (turn == 1) ? spent : UNREACHABLE};
                                st.settled = true;
                                if ((bit & m_bbUnread[word]) != 0)
                                {
                                    m_bbUnread[word] &= ~bit;
                                    if (--unsettledReadTiles == 0)
                                        break;
                                }
                            }
                            expandOccupiedStopsWave(grid, word, bit, spent, movementPoints, maxCost, rowWords, totalWords, tailMask);
                        }
                        if (unsettledReadTiles == 0)
                            break;
                    }
                }
            }
            std::swap(m_bbFrontier, m_bbNextFrontier);
            if (turn == 1 && limits.occupancyOnlyFirstActivation)
            {
                std::ranges::fill(m_bbBlocked, 0);
                // Re-include m_origin so a unit stalled behind Turn-0 enemies can cross once Turn 2 clears them.
                addBuf(m_bbFrontier, originWord, std::uint64_t{1} << (static_cast<std::size_t>(m_origin.x) % GRID_WORD_BITS));
            }
        }
        return true;
    }

    bool ActivationField::buildWithOccupiedStops(const MobilityCostGrid & grid, std::int32_t movementPoints,
                                                  std::int32_t activationLimit, std::int32_t unsettledReadTiles,
                                                  std::span<const TilePoint> readTiles, const Limits & limits)
    {
        if ((!limits.trackRouteCost || activationLimit == 1) && !grid.hasZeroCost() &&
            movementPoints > 0 && movementPoints <= ACTIVATION_DIAL_MAX_MP &&
            grid.maxEdgeCost() >= 1 && grid.maxEdgeCost() <= DIAL_MAX_EDGE_COST &&
            grid.bitboardMaxCost() >= grid.maxEdgeCost())
        {
            return buildWithOccupiedStopsBitboard(grid, movementPoints, activationLimit, unsettledReadTiles, readTiles, limits);
        }
        constexpr std::size_t VISITED_WORD_SHIFT = 6;
        constexpr std::size_t VISITED_WORD_MASK = 63;
        const auto markVisited = [&](std::size_t cell) {
            if (limits.visitedMask != nullptr)
                (*limits.visitedMask)[cell >> VISITED_WORD_SHIFT] |= (std::uint64_t{1} << (cell & VISITED_WORD_MASK));
        };
        auto & origin = freshState(index(m_origin.x, m_origin.y));
        if (origin.read)
            --unsettledReadTiles;
        origin.settled = true;
        m_stopFrontier.assign(1, m_origin);
        m_stopDistance.resize(m_states.size());
        // Equal positive costs settle in FIFO discovery order, exactly the heap's
        // (spent, sequence) order. Preserve the final read's settlement charge.
        const bool uniform = grid.uniformStepCost() > 0;
        const auto queueEntry = [&](const HeapEntry & entry) {
            if (uniform)
                m_heap.push_back(entry);
            else
                push(entry);
        };
        // Starting from each newly reached legal endpoint covers every earliest arrival. A unit can
        // resume immediately from that endpoint instead of spending an intervening activation waiting.
        for (std::int32_t turn = 1; !beyondActivationLimit(turn, activationLimit) &&
             unsettledReadTiles > 0 && !m_stopFrontier.empty(); ++turn)
        {
            if (++m_stopGeneration == 0)
            {
                std::ranges::fill(m_stopDistance, StopDistance{});
                ++m_stopGeneration;
            }
            m_nextStopFrontier.clear();
            m_heap.clear();
            std::int64_t sequence = 0;
            std::size_t head = 0;
            for (const TilePoint tile : m_stopFrontier)
            {
                const std::size_t cell = index(tile.x, tile.y);
                m_stopDistance[cell] = {m_stopGeneration, 0};
                queueEntry(HeapEntry{0, 0, m_states[cell].label.cost, sequence++, tile.x, tile.y});
            }
            while (head < m_heap.size() && unsettledReadTiles > 0)
            {
                const HeapEntry current = uniform ? m_heap[head++] : pop();
                const std::size_t cell = index(current.x, current.y);
                if (current.spent != m_stopDistance[cell].spent)
                    continue;
                if (limits.workLeft != nullptr)
                {
                    if (*limits.workLeft <= 0)
                        return false;
                    --*limits.workLeft;
                }
                TileState & state = freshState(cell);
                markVisited(cell);
                const TilePoint tile{current.x, current.y};
                const bool occupiedByAlly = cell < limits.occupiedStops.size() &&
                    limits.occupiedStops[cell] == limits.stopGeneration && tile != limits.moverSnapshotTile;
                const bool occupiedByOpponent = cell < limits.transitOnlyOpponents.size() &&
                    limits.transitOnlyOpponents[cell] == limits.generation;
                const bool occupied = occupiedByAlly || occupiedByOpponent;
                if (!occupied && !state.settled)
                {
                    state.label = {turn - 1, current.spent, current.cost};
                    state.settled = true;
                    m_nextStopFrontier.push_back(tile);
                    if (state.read && --unsettledReadTiles == 0)
                        break;
                }
                for (const EntryDirection direction : EXPANSION_ORDER)
                {
                    const StepVector step = entryStep(direction);
                    const int x = current.x + step.dx;
                    const int y = current.y + step.dy;
                    if (!grid.onGrid(x, y))
                        continue;
                    const std::size_t next = index(x, y);
                    markVisited(next);
                    if ((!limits.occupancyOnlyFirstActivation || turn == 1) &&
                        next < limits.occupancy.size() && limits.occupancy[next] == limits.generation)
                        continue;
                    const std::int32_t cost = grid.uncheckedCost(next, direction);
                    if (cost < 0 || cost > movementPoints - current.spent)
                        continue;
                    const std::int32_t spent = current.spent + cost;
                    auto & visited = m_stopDistance[next];
                    if (visited.generation == m_stopGeneration && visited.spent <= spent)
                        continue;
                    visited = {m_stopGeneration, spent};
                    const ActivationLabel nextLabel = enteredLabel(
                        {0, current.spent, current.cost}, cost, movementPoints);
                    queueEntry(HeapEntry{0, spent, nextLabel.cost, sequence++, x, y});
                }
            }
            m_stopFrontier.swap(m_nextStopFrontier);
            if (turn == 1 && limits.occupancyOnlyFirstActivation)
                m_stopFrontier.push_back(m_origin);
        }
        return true;
    }

    std::int32_t ActivationField::activations(std::int32_t x, std::int32_t y, std::int32_t readLimit) const
    {
        const ActivationLabel* pLabel = reachedLabel(x, y, readLimit);
        return pLabel == nullptr ? UNREACHABLE : arrivalActivationsOf(pLabel->boundaries);
    }

    std::int32_t ActivationField::spent(std::int32_t x, std::int32_t y, std::int32_t readLimit) const
    {
        const ActivationLabel* pLabel = reachedLabel(x, y, readLimit);
        return pLabel == nullptr ? UNREACHABLE : pLabel->spent;
    }

    std::int32_t ActivationField::routeCost(std::int32_t x, std::int32_t y) const
    {
        assert(m_routeCostTracked);
        const ActivationLabel* pLabel = reachedLabel(x, y, UNBOUNDED_ACTIVATIONS);
        return pLabel == nullptr ? UNREACHABLE : pLabel->cost;
    }

    std::int64_t ActivationField::settledTiles(std::int32_t activationLimit) const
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

    ActivationField::ActivationLabel ActivationField::enteredLabel(const ActivationLabel & from, std::int32_t cost,
                                                                     std::int32_t movementPoints)
    {
        const std::int32_t routeCost = static_cast<std::int32_t>(std::min<std::int64_t>(
            static_cast<std::int64_t>(from.cost) + cost, std::numeric_limits<std::int32_t>::max()));
        if (static_cast<std::int64_t>(from.spent) + cost <= movementPoints)
        {
            return ActivationLabel{from.boundaries, from.spent + cost, routeCost};
        }
        return ActivationLabel{from.boundaries + 1, cost, routeCost};
    }

    void ActivationField::resize(std::int32_t width, std::int32_t height)
    {
        if (width == m_width && height == m_height)
        {
            return;
        }
        m_width = std::max(width, 0);
        m_height = std::max(height, 0);
        m_states.assign(static_cast<std::size_t>(m_width) * static_cast<std::size_t>(m_height), TileState{});
    }

    ActivationField::TileState & ActivationField::freshState(std::size_t slot)
    {
        TileState & state = m_states[slot];
        if (state.generation != m_generation)
        {
            state = TileState{m_generation, ActivationLabel{UNREACHABLE, 0, 0}, false, false};
        }
        return state;
    }

    bool ActivationField::clippedAway(std::size_t slot, const ActivationLabel & label, std::int32_t readLimit) const
    {
        return slot != index(m_origin.x, m_origin.y) &&
            beyondActivationLimit(arrivalActivationsOf(label.boundaries), readLimit);
    }

    const ActivationField::ActivationLabel* ActivationField::reachedLabel(std::int32_t x, std::int32_t y,
                                                                          std::int32_t readLimit) const
    {
        const TileState* pState = readTileState(x, y);
        if (pState == nullptr || pState->label.boundaries == UNREACHABLE ||
            clippedAway(index(x, y), pState->label, readLimit))
        {
            return nullptr;
        }
        return &pState->label;
    }

    const ActivationField::TileState* ActivationField::readTileState(std::int32_t x, std::int32_t y) const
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

    void ActivationField::push(const HeapEntry & entry)
    {
        m_heap.push_back(entry);
        std::push_heap(m_heap.begin(), m_heap.end(), HeapOrder{});
    }

    ActivationField::HeapEntry ActivationField::pop()
    {
        std::pop_heap(m_heap.begin(), m_heap.end(), HeapOrder{});
        const HeapEntry entry = m_heap.back();
        m_heap.pop_back();
        return entry;
    }

    namespace
    {
        constexpr std::size_t SINGLE_TURN_HEAP_ARITY = 4;
        constexpr std::int8_t NO_ENTER_DIR = -1;
        constexpr std::array<EntryDirection, ENTRY_DIRECTION_COUNT> SINGLE_TURN_EXPANSION_ORDER{
            EntryDirection::East,
            EntryDirection::West,
            EntryDirection::South,
            EntryDirection::North,
        };

        struct SingleTurnHeapNode
        {
            std::int32_t x{0};
            std::int32_t y{0};
            std::int32_t index{0};
            std::int32_t totalCost{0};
            std::int32_t currentCost{0};
            std::int32_t distance{0};
            std::uint64_t seqNo{0};
            std::int8_t enterDir{NO_ENTER_DIR};
        };

        bool singleTurnNodeBetter(const SingleTurnHeapNode & lhs, const SingleTurnHeapNode & rhs)
        {
            if (lhs.totalCost != rhs.totalCost)
            {
                return lhs.totalCost < rhs.totalCost;
            }
            if (lhs.currentCost != rhs.currentCost)
            {
                return lhs.currentCost < rhs.currentCost;
            }
            if (lhs.distance != rhs.distance)
            {
                return lhs.distance < rhs.distance;
            }
            return lhs.seqNo < rhs.seqNo;
        }

        void singleTurnHeapPush(std::vector<SingleTurnHeapNode> & heap, const SingleTurnHeapNode & node)
        {
            std::size_t idx = heap.size();
            heap.push_back(node);
            while (idx > 0)
            {
                const std::size_t parent = (idx - 1) / SINGLE_TURN_HEAP_ARITY;
                if (!singleTurnNodeBetter(node, heap[parent]))
                {
                    break;
                }
                heap[idx] = heap[parent];
                idx = parent;
            }
            heap[idx] = node;
        }

        SingleTurnHeapNode singleTurnHeapPop(std::vector<SingleTurnHeapNode> & heap)
        {
            const SingleTurnHeapNode top = heap.front();
            const SingleTurnHeapNode last = heap.back();
            heap.pop_back();
            const std::size_t size = heap.size();
            if (size > 0)
            {
                std::size_t idx = 0;
                while (true)
                {
                    const std::size_t firstChild = idx * SINGLE_TURN_HEAP_ARITY + 1;
                    if (firstChild >= size)
                    {
                        break;
                    }
                    std::size_t bestChild = firstChild;
                    const std::size_t lastChild = std::min(size, firstChild + SINGLE_TURN_HEAP_ARITY);
                    for (std::size_t c = firstChild + 1; c < lastChild; ++c)
                    {
                        if (singleTurnNodeBetter(heap[c], heap[bestChild]))
                        {
                            bestChild = c;
                        }
                    }
                    if (!singleTurnNodeBetter(heap[bestChild], last))
                    {
                        break;
                    }
                    heap[idx] = heap[bestChild];
                    idx = bestChild;
                }
                heap[idx] = last;
            }
            return top;
        }
    }

    void SingleTurnPathField::explore(const MobilityCostGrid & grid,
                                      TilePoint origin,
                                      std::int32_t movementPoints,
                                      std::span<const std::uint64_t> blockedTileWords)
    {
        m_width = grid.width();
        m_height = grid.height();
        m_origin = origin;
        m_reached.clear();
        if (!grid.onGrid(origin.x, origin.y))
        {
            m_costs.clear();
            m_enterDir.clear();
            return;
        }
        const std::size_t tileCount = static_cast<std::size_t>(m_width) * static_cast<std::size_t>(m_height);
        constexpr std::int32_t INF_COST = std::numeric_limits<std::int32_t>::max();
        m_costs.assign(tileCount, INF_COST);
        m_enterDir.assign(tileCount, NO_ENTER_DIR);

        std::vector<std::uint8_t> bestSeen(tileCount, 0);
        std::vector<std::int32_t> bestTotalCost(tileCount, INF_COST);
        std::vector<std::int32_t> bestCurrentCost(tileCount, INF_COST);
        std::vector<SingleTurnHeapNode> openHeap;
        openHeap.reserve(std::min<std::size_t>(tileCount, GRID_WORD_BITS));

        const std::size_t rowWords = grid.rowWordCount();
        const bool hasBlocked = blockedTileWords.size() >= rowWords * static_cast<std::size_t>(m_height);
        std::uint64_t nextSeqNo = 0;

        const std::int32_t startIndex = origin.y * m_width + origin.x;
        singleTurnHeapPush(openHeap, SingleTurnHeapNode{origin.x, origin.y, startIndex, 0, 0, 0, nextSeqNo++, NO_ENTER_DIR});
        bestSeen[static_cast<std::size_t>(startIndex)] = 1;
        bestTotalCost[static_cast<std::size_t>(startIndex)] = 0;
        bestCurrentCost[static_cast<std::size_t>(startIndex)] = 0;

        while (!openHeap.empty())
        {
            const SingleTurnHeapNode current = singleTurnHeapPop(openHeap);
            const auto curIdx = static_cast<std::size_t>(current.index);
            if (m_costs[curIdx] != INF_COST)
            {
                continue;
            }
            m_costs[curIdx] = current.currentCost;
            m_enterDir[curIdx] = current.enterDir;
            m_reached.push_back(ReachedNode{current.x, current.y, current.currentCost});

            for (const EntryDirection dir : SINGLE_TURN_EXPANSION_ORDER)
            {
                const StepVector step = entryStep(dir);
                const std::int32_t nx = current.x + step.dx;
                const std::int32_t ny = current.y + step.dy;
                if (nx < 0 || ny < 0 || nx >= m_width || ny >= m_height)
                {
                    continue;
                }
                const std::int32_t nextIndex = ny * m_width + nx;
                const auto uNext = static_cast<std::size_t>(nextIndex);
                if (m_costs[uNext] != INF_COST)
                {
                    continue;
                }
                if (hasBlocked)
                {
                    const auto col = static_cast<std::size_t>(nx);
                    const std::size_t wordIdx = static_cast<std::size_t>(ny) * rowWords + col / GRID_WORD_BITS;
                    const std::uint64_t bit = std::uint64_t{1} << (col % GRID_WORD_BITS);
                    if ((blockedTileWords[wordIdx] & bit) != 0)
                    {
                        continue;
                    }
                }
                const std::int32_t edgeCost = grid.uncheckedCost(uNext, dir);
                if (edgeCost < 0)
                {
                    continue;
                }
                const std::int32_t newCost = current.currentCost + edgeCost;
                const std::int32_t remaining = movementPoints > 0 ? (movementPoints - newCost) : -1;
                if (remaining < 0)
                {
                    continue;
                }
                const std::int32_t totalCost = newCost + remaining;
                if (bestSeen[uNext] != 0)
                {
                    const std::int32_t prevTotal = bestTotalCost[uNext];
                    if (prevTotal < totalCost || (prevTotal == totalCost && bestCurrentCost[uNext] <= newCost))
                    {
                        continue;
                    }
                }
                bestSeen[uNext] = 1;
                bestTotalCost[uNext] = totalCost;
                bestCurrentCost[uNext] = newCost;
                const std::int32_t dist = std::abs(nx - origin.x) + std::abs(ny - origin.y);
                singleTurnHeapPush(openHeap, SingleTurnHeapNode{
                    nx, ny, nextIndex, totalCost, newCost, dist, nextSeqNo++, static_cast<std::int8_t>(dir)});
            }
        }

        std::sort(m_reached.begin(), m_reached.end(), [](const ReachedNode & lhs, const ReachedNode & rhs) {
            return lhs.x != rhs.x ? lhs.x < rhs.x : lhs.y < rhs.y;
        });
    }

    std::int32_t SingleTurnPathField::targetCost(std::int32_t x, std::int32_t y) const
    {
        if (x < 0 || y < 0 || x >= m_width || y >= m_height)
        {
            return UNREACHABLE;
        }
        const std::int32_t cost = m_costs[static_cast<std::size_t>(y) * static_cast<std::size_t>(m_width) +
                                          static_cast<std::size_t>(x)];
        return cost < std::numeric_limits<std::int32_t>::max() ? cost : UNREACHABLE;
    }

    bool SingleTurnPathField::isReachable(std::int32_t x, std::int32_t y) const
    {
        return targetCost(x, y) >= 0;
    }

    std::vector<TilePoint> SingleTurnPathField::reachableNodes(std::int32_t exclusiveCostBound) const
    {
        std::vector<TilePoint> nodes;
        nodes.reserve(m_reached.size());
        for (const ReachedNode & node : m_reached)
        {
            if (node.cost >= 0 && node.cost < exclusiveCostBound)
            {
                nodes.push_back(TilePoint{node.x, node.y});
            }
        }
        return nodes;
    }

    std::vector<TilePoint> SingleTurnPathField::pathReversed(std::int32_t x, std::int32_t y) const
    {
        std::vector<TilePoint> path;
        if (targetCost(x, y) < 0)
        {
            return path;
        }
        std::int32_t curX = x;
        std::int32_t curY = y;
        path.push_back(TilePoint{curX, curY});
        while (curX != m_origin.x || curY != m_origin.y)
        {
            const std::size_t idx = static_cast<std::size_t>(curY) * static_cast<std::size_t>(m_width) +
                                    static_cast<std::size_t>(curX);
            const std::int8_t dir = m_enterDir[idx];
            if (dir < 0 || dir >= ENTRY_DIRECTION_COUNT)
            {
                return path;
            }
            const StepVector step = entryStep(static_cast<EntryDirection>(dir));
            curX -= step.dx;
            curY -= step.dy;
            path.push_back(TilePoint{curX, curY});
        }
        return path;
    }
}
