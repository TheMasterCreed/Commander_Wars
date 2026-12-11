#include "ai/coordinator/unifiedteamvalue.h"
#include "ai/coordinator/coordinatorcommon.h"
#include "ai/coordinator/unifiedthreadpool.h"
#include <QHash>
#include <atomic>
#include <cmath>
#include <limits>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

namespace Coordinator
{
    namespace
    {
        constexpr std::size_t SHARED_PATH_INITIAL_BUCKETS = 256;
        constexpr std::size_t REACH_CACHE_INITIAL_BUCKETS = 64;
        constexpr std::size_t PARALLEL_CTOR_MIN_JOBS = 4;
        constexpr int RESUPPLY_TARGET_TAG_BASE = -1000;
        constexpr int SUPPORT_ESCORT_TAG_BASE = -1500;
        constexpr int SUPPORT_PROP_TAG_BASE = -2000;
        constexpr int BREAKABLE_OPEN_GRID_TAG_BASE = -2;

        struct PathDistKey
        {
            int gridId{0};
            int x{0};
            int y{0};
            int minR{0};
            int maxR{0};

            friend bool operator==(const PathDistKey &, const PathDistKey &) = default;
        };

        struct PathDistKeyHash
        {
            std::size_t operator()(const PathDistKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.gridId);
                h = hashCombine(h, static_cast<std::size_t>(k.x));
                h = hashCombine(h, static_cast<std::size_t>(k.y));
                h = hashCombine(h, static_cast<std::size_t>(k.minR));
                h = hashCombine(h, static_cast<std::size_t>(k.maxR));
                return h;
            }
        };

        struct ReachCacheKey
        {
            int moverKi{0};
            int effGrid{0};
            int startIdx{0};
            int moveBudget{0};
            int ignoredIdx{-1};

            friend bool operator==(const ReachCacheKey &, const ReachCacheKey &) = default;
        };

        struct ReachCacheKeyHash
        {
            std::size_t operator()(const ReachCacheKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.moverKi);
                h = hashCombine(h, static_cast<std::size_t>(k.effGrid));
                h = hashCombine(h, static_cast<std::size_t>(k.startIdx));
                h = hashCombine(h, static_cast<std::size_t>(k.moveBudget));
                h = hashCombine(h, static_cast<std::size_t>(k.ignoredIdx));
                return h;
            }
        };

        struct ReachBitEntry
        {
            std::size_t reachOff{0};
            std::size_t touchedOff{0};
        };

        struct DirectBaseSlot
        {
            std::uint32_t epoch{0};
            int effGrid{-1};
            int startIdx{-1};
            int moveBudget{-1};
            ReachBitEntry entry{};
        };

        bool testBitInPool(const std::vector<std::uint64_t> & pool, std::size_t off, std::size_t idx)
        {
            const std::size_t word = off + (idx >> TeamValueDetail::TEAM_BIT_WORD_SHIFT);
            const std::size_t bit = idx & TeamValueDetail::TEAM_BIT_WORD_MASK;
            return ((pool[word] >> bit) & 1ULL) != 0ULL;
        }

        void setBitInPool(std::vector<std::uint64_t> & pool, std::size_t off, std::size_t idx)
        {
            const std::size_t word = off + (idx >> TeamValueDetail::TEAM_BIT_WORD_SHIFT);
            const std::size_t bit = idx & TeamValueDetail::TEAM_BIT_WORD_MASK;
            pool[word] |= (1ULL << bit);
        }

        void computeGridStepBounds(const MobilityCostGrid & grid, int width, int height, int & minStepOut, int & maxStepOut)
        {
            int minS = std::numeric_limits<int>::max();
            int maxS = 0;
            for (int y = 0; y < height; ++y)
            {
                for (int x = 0; x < width; ++x)
                {
                    if (!grid.onGrid(x, y))
                        continue;
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        const std::int32_t c = grid.cost(x, y, dir);
                        if (c == IMPASSABLE_COST || c < 0)
                            continue;
                        if (c > 0 && c < minS)
                            minS = c;
                        if (c > maxS)
                            maxS = c;
                    }
                }
            }
            minStepOut = minS < std::numeric_limits<int>::max() ? minS : -1;
            maxStepOut = maxS > 0 ? maxS : -1;
        }

        bool isActorLoadOrUnloadTarget(const MasterCandidate & cand, std::size_t unitCount,
                                       std::vector<std::uint32_t> & geoUnloadGen,
                                       std::vector<std::uint32_t> & geoLoadGen,
                                       std::vector<std::uint32_t> & geoUnloadedCargoGen,
                                       std::vector<TilePoint> & geoUnloadedCargoTile,
                                       int actorKi, std::uint32_t trGen)
        {
            bool hasUnload = false;
            for (const auto & comp : cand.source.bundle.components)
            {
                if (comp.kind != ComponentKind::Service)
                    continue;
                if (comp.service.serviceKind == ServiceActionKind::Load)
                {
                    const int pId = comp.service.partnerUnitId;
                    if (pId >= 0 && static_cast<std::size_t>(pId) < unitCount)
                        geoLoadGen[static_cast<std::size_t>(pId)] = trGen;
                }
                else if (comp.service.serviceKind == ServiceActionKind::Unload)
                {
                    hasUnload = true;
                    if (actorKi >= 0 && static_cast<std::size_t>(actorKi) < unitCount)
                        geoUnloadGen[static_cast<std::size_t>(actorKi)] = trGen;
                    const int cKi = comp.service.cargoKnowledgeIndex;
                    if (cKi >= 0 && static_cast<std::size_t>(cKi) < unitCount &&
                        comp.service.unloadTile != INVALID_TILE)
                    {
                        geoUnloadedCargoGen[static_cast<std::size_t>(cKi)] = trGen;
                        geoUnloadedCargoTile[static_cast<std::size_t>(cKi)] = comp.service.unloadTile;
                    }
                }
            }
            return hasUnload;
        }

        struct PendingGridDistJob
        {
            std::vector<std::int32_t> * out{nullptr};
            int gridId{-1};
            int minR{0};
            int maxR{0};
            bool useOpenGrid{false};
            std::vector<TilePoint> ownedTargets;
            std::span<const TilePoint> targetsSpan;
        };

        struct FriendlyCombatRouter
        {
            int ki{NO_UNIT};
            int gridId{-1};
            int minR{1};
            int maxR{1};
            int move{1};
            double hp{UNIFIED_HP_STEPS_DOUBLE};
            MilliFunds cost{0};
            TilePoint origin{INVALID_TILE};
            std::vector<std::size_t> favorableEnemyIndices;
            std::vector<std::size_t> damageableEnemyIndices;
            std::vector<double> netTradeVsEnemy;
            int minFavDist{std::numeric_limits<int>::max()};
        };
    } // namespace

    struct PathsHelper
    {
        static MobilityCostGrid buildOpenPropGrid(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::StaticCache & cache,
            int gridId)
        {
            MobilityCostGrid openGrid = self.m_local.grids[static_cast<std::size_t>(gridId)];
            for (const auto & bt : self.m_local.breakableTerrains)
            {
                const int tid = encodeTerrainTargetId(bt.tile);
                const auto it = std::lower_bound(
                    cache.breakableProfilesFriendly.begin(), cache.breakableProfilesFriendly.end(), tid,
                    [](const UnifiedTeamEvaluator::BreakableProfile & p, int id) { return p.targetId < id; });
                if (it == cache.breakableProfilesFriendly.end() || it->targetId != tid ||
                    it->surplusByBreachDelay.empty() || it->surplusByBreachDelay.front() <= 0)
                    continue;
                for (const TilePoint o : bt.openedTiles)
                    if (openGrid.onGrid(o.x, o.y))
                        openGrid.setTileCost(o.x, o.y, 1);
            }
            return openGrid;
        }

        static void flushGridJobs(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::StaticCache & cache,
            std::vector<PendingGridDistJob> & jobs)
        {
            if (jobs.empty())
                return;
            const int threads = resolvedUnifiedThreadCount();
            if (jobs.size() >= PARALLEL_CTOR_MIN_JOBS && threads > 1 && !detail::threadLocalInUnifiedPool())
            {
                UnifiedThreadPool::instance().parallelFor(
                    static_cast<int>(jobs.size()), threads, [&](int, int idx) {
                        const auto & j = jobs[static_cast<std::size_t>(idx)];
                        const std::span<const TilePoint> tgts = !j.ownedTargets.empty()
                            ? std::span<const TilePoint>(j.ownedTargets) : j.targetsSpan;
                        *j.out = j.useOpenGrid
                            ? self.buildReversePathDistancesOnGrid(buildOpenPropGrid(self, cache, j.gridId), tgts, j.minR, j.maxR)
                            : self.buildReversePathDistances(j.gridId, tgts, j.minR, j.maxR);
                    });
            }
            else
            {
                for (const auto & j : jobs)
                {
                    const std::span<const TilePoint> tgts = !j.ownedTargets.empty()
                        ? std::span<const TilePoint>(j.ownedTargets) : j.targetsSpan;
                    *j.out = j.useOpenGrid
                        ? self.buildReversePathDistancesOnGrid(buildOpenPropGrid(self, cache, j.gridId), tgts, j.minR, j.maxR)
                        : self.buildReversePathDistances(j.gridId, tgts, j.minR, j.maxR);
                }
            }
            jobs.clear();
        }

        static std::int32_t getOrAddRepairMaskIdx(
            const UnifiedTeamEvaluator & self,
            UnifiedTeamEvaluator::StaticCache & cache,
            const std::vector<std::uint8_t> & allowed)
        {
            for (std::size_t i = 0; i < cache.repairSiteMaskCache.size(); ++i)
            {
                if (cache.repairSiteMaskCache[i].siteMask == allowed)
                    return static_cast<std::int32_t>(i);
            }
            std::vector<std::uint8_t> cellMask(self.m_cellCount, 0);
            for (std::size_t si = 0; si < cache.friendlyRepairSites.size(); ++si)
            {
                if (allowed[si] == 0)
                    continue;
                const TilePoint s = cache.friendlyRepairSites[si];
                if (s.x >= 0 && s.x < self.m_local.width && s.y >= 0 && s.y < self.m_local.height)
                    cellMask[static_cast<std::size_t>(s.y) * static_cast<std::size_t>(self.m_local.width) +
                             static_cast<std::size_t>(s.x)] = 1;
            }
            cache.repairSiteMaskCache.push_back({allowed, std::move(cellMask)});
            return static_cast<std::int32_t>(cache.repairSiteMaskCache.size() - 1);
        }
    };

    struct UnifiedTeamEvaluator::SharedPathCache
    {
        struct RingProfile
        {
            int effGrid{0};
            int minR{1};
            int maxR{1};

            friend bool operator==(const RingProfile &, const RingProfile &) = default;
        };

        struct StepProfile
        {
            int effGrid{0};
            int movePoints{1};

            friend bool operator==(const StepProfile &, const StepProfile &) = default;
        };

        bool frozenForBatch{false};
        std::shared_mutex tileMutex;
        std::shared_mutex reverseMutex;
        std::shared_mutex turnMutex;
        std::unordered_map<PathDistKey, std::vector<std::int32_t>, PathDistKeyHash> tileCache;
        std::unordered_map<PathDistKey, std::vector<std::int32_t>, PathDistKeyHash> indirectCache;
        std::unordered_map<PathDistKey, std::vector<std::int32_t>, PathDistKeyHash> turnSteppedCache;
        std::size_t gridCount{0};
        std::size_t cellCount{0};
        std::size_t flatSize{0};
        std::unique_ptr<std::atomic<const std::vector<std::int32_t> *>[]> flatTileDist;
        std::unique_ptr<std::atomic<const std::vector<std::int32_t> *>[]> flatTileAdjDist;
        std::vector<RingProfile> ringProfiles;
        std::unique_ptr<std::atomic<const std::vector<std::int32_t> *>[]> flatRingDist;
        std::vector<StepProfile> stepProfiles;
        std::unique_ptr<std::atomic<const std::vector<std::int32_t> *>[]> flatTurnStepped;
        std::vector<std::vector<std::int32_t>> seededVectors;

        SharedPathCache()
        {
            tileCache.reserve(SHARED_PATH_INITIAL_BUCKETS);
            indirectCache.reserve(SHARED_PATH_INITIAL_BUCKETS);
            turnSteppedCache.reserve(SHARED_PATH_INITIAL_BUCKETS);
        }

        int findRingProfile(int effGrid, int minR, int maxR) const
        {
            for (std::size_t i = 0; i < ringProfiles.size(); ++i)
            {
                if (ringProfiles[i].effGrid == effGrid &&
                    ringProfiles[i].minR == minR &&
                    ringProfiles[i].maxR == maxR)
                {
                    return static_cast<int>(i);
                }
            }
            return -1;
        }

        int findStepProfile(int effGrid, int movePoints) const
        {
            for (std::size_t i = 0; i < stepProfiles.size(); ++i)
            {
                if (stepProfiles[i].effGrid == effGrid &&
                    stepProfiles[i].movePoints == movePoints)
                {
                    return static_cast<int>(i);
                }
            }
            return -1;
        }
    };

    struct UnifiedTeamEvaluator::OccReachState
    {
        std::unordered_map<ReachCacheKey, ReachBitEntry, ReachCacheKeyHash> entries;
        std::vector<std::uint64_t> bitPool;
        std::vector<DirectBaseSlot> baseByKi;
        std::uint32_t epoch{1};
        bool occupiedReady{};
        TeamValueDetail::BoardBitplane occupied;
        std::vector<std::uint64_t> frontier, next, reached, touched;

        void init(std::size_t unitCount)
        {
            entries.reserve(REACH_CACHE_INITIAL_BUCKETS);
            baseByKi.assign(unitCount, DirectBaseSlot{});
            epoch = 1;
        }

        void clear()
        {
            occupiedReady = false;
            entries.clear();
            bitPool.clear();
            if (++epoch == 0)
            {
                for (auto & s : baseByKi)
                    s.epoch = 0;
                epoch = 1;
            }
        }
    };

    struct UnifiedTeamEvaluator::PathCacheDelta
    {
        std::unordered_map<PathDistKey, std::vector<std::int32_t>, PathDistKeyHash> turnSteppedOverflow;
        std::unordered_map<PathDistKey, std::vector<std::int32_t>, PathDistKeyHash> tileOverflow;
        std::unordered_map<PathDistKey, std::vector<std::int32_t>, PathDistKeyHash> indirectOverflow;
    };

    void UnifiedTeamEvaluator::setSharedPathFrozen(bool frozen) const
    {
        if (m_sharedPathCache)
            m_sharedPathCache->frozenForBatch = frozen;
    }

    void UnifiedTeamEvaluator::resetWorkerPathDelta(std::shared_ptr<PathCacheDelta> & slot)
    {
        if (slot)
        {
            slot->turnSteppedOverflow.clear();
            slot->tileOverflow.clear();
            slot->indirectOverflow.clear();
        }
    }

    std::shared_ptr<UnifiedTeamEvaluator::PathCacheDelta> UnifiedTeamEvaluator::extractWorkerPathDelta(
        std::shared_ptr<PathCacheDelta> & slot)
    {
        if (!slot || (slot->turnSteppedOverflow.empty() && slot->tileOverflow.empty() && slot->indirectOverflow.empty()))
            return {};
        auto out = std::move(slot);
        return out;
    }

    void UnifiedTeamEvaluator::mergePathCacheDelta(const PathCacheDelta * delta)
    {
        if (delta == nullptr || !m_sharedPathCache)
            return;
        auto & sc = *m_sharedPathCache;
        for (const auto & [key, vec] : delta->turnSteppedOverflow)
        {
            auto [it, inserted] = sc.turnSteppedCache.try_emplace(key, vec);
            (void)inserted;
            const int profIdx = sc.findStepProfile(key.gridId, key.minR);
            const std::size_t cell = static_cast<std::size_t>(key.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(key.x);
            if (profIdx >= 0 && sc.flatTurnStepped && cell < sc.cellCount)
            {
                sc.flatTurnStepped[static_cast<std::size_t>(profIdx) * sc.cellCount + cell].store(
                    &it->second, std::memory_order_release);
            }
        }
        for (const auto & [key, vec] : delta->tileOverflow)
        {
            auto [it, inserted] = sc.tileCache.try_emplace(key, vec);
            (void)inserted;
            const std::size_t cell = static_cast<std::size_t>(key.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(key.x);
            const std::size_t flatSlot = static_cast<std::size_t>(key.gridId) * sc.cellCount + cell;
            auto & flatArr = (key.minR == 1) ? sc.flatTileAdjDist : sc.flatTileDist;
            if (flatArr && flatSlot < sc.flatSize)
                flatArr[flatSlot].store(&it->second, std::memory_order_release);
        }
        for (const auto & [key, vec] : delta->indirectOverflow)
        {
            auto [it, inserted] = sc.indirectCache.try_emplace(key, vec);
            (void)inserted;
            const int profIdx = sc.findRingProfile(key.gridId, key.minR, key.maxR);
            const std::size_t cell = static_cast<std::size_t>(key.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(key.x);
            if (profIdx >= 0 && sc.flatRingDist && cell < sc.cellCount)
            {
                sc.flatRingDist[static_cast<std::size_t>(profIdx) * sc.cellCount + cell].store(
                    &it->second, std::memory_order_release);
            }
        }
    }

    void UnifiedTeamEvaluator::initSharedPathCache()
    {
        if (!m_sharedPathCache)
            m_sharedPathCache = std::make_shared<SharedPathCache>();
        m_sharedPathCache->gridCount = m_local.grids.size();
        m_sharedPathCache->cellCount = m_cellCount;
        m_sharedPathCache->flatSize = m_sharedPathCache->gridCount * m_cellCount;
        if (m_sharedPathCache->flatSize > 0)
        {
            m_sharedPathCache->flatTileDist =
                std::make_unique<std::atomic<const std::vector<std::int32_t> *>[]>(m_sharedPathCache->flatSize);
            m_sharedPathCache->flatTileAdjDist =
                std::make_unique<std::atomic<const std::vector<std::int32_t> *>[]>(m_sharedPathCache->flatSize);
        }
    }

    void UnifiedTeamEvaluator::prewarmSharedPathTables()
    {
        if (!m_sharedPathCache || !m_prewarmed)
            return;
        auto & sc = *m_sharedPathCache;
        sc.ringProfiles.clear();
        for (const auto & rp : m_prewarmed->ringProfiles)
            sc.ringProfiles.push_back({rp.effGrid, rp.minRange, rp.maxRange});
        sc.stepProfiles.clear();
        for (const auto & sp : m_prewarmed->stepProfiles)
            sc.stepProfiles.push_back({sp.effGrid, sp.movePoints});

        const std::size_t ringFlatCount = sc.ringProfiles.size() * sc.cellCount;
        const std::size_t stepFlatCount = sc.stepProfiles.size() * sc.cellCount;
        if (ringFlatCount > 0)
            sc.flatRingDist = std::make_unique<std::atomic<const std::vector<std::int32_t> *>[]>(ringFlatCount);
        if (stepFlatCount > 0)
            sc.flatTurnStepped = std::make_unique<std::atomic<const std::vector<std::int32_t> *>[]>(stepFlatCount);

        for (std::size_t i = 0; i < sc.flatSize && i < m_prewarmed->flatTileDist.size(); ++i)
        {
            if (!m_prewarmed->flatTileDist[i].empty())
                sc.flatTileDist[i].store(&m_prewarmed->flatTileDist[i], std::memory_order_release);
        }
        for (std::size_t i = 0; i < sc.flatSize && i < m_prewarmed->flatTileAdjDist.size(); ++i)
        {
            if (!m_prewarmed->flatTileAdjDist[i].empty())
                sc.flatTileAdjDist[i].store(&m_prewarmed->flatTileAdjDist[i], std::memory_order_release);
        }
        for (std::size_t i = 0; i < ringFlatCount && i < m_prewarmed->flatRingDist.size(); ++i)
        {
            if (!m_prewarmed->flatRingDist[i].empty())
                sc.flatRingDist[i].store(&m_prewarmed->flatRingDist[i], std::memory_order_release);
        }
        for (std::size_t i = 0; i < stepFlatCount && i < m_prewarmed->flatTurnStepped.size(); ++i)
        {
            if (!m_prewarmed->flatTurnStepped[i].empty())
                sc.flatTurnStepped[i].store(&m_prewarmed->flatTurnStepped[i], std::memory_order_release);
        }
    }

    int UnifiedTeamEvaluator::pawnTravelGrid(const CombatPawn & pawn)
    {
        return pawn.travelGrid >= 0 ? pawn.travelGrid : pawn.grid;
    }

    std::span<const TilePoint> UnifiedTeamEvaluator::enemyPositionsFor(int ki) const
    {
        if (m_static && ki >= 0 && static_cast<std::size_t>(ki) < m_static->targetableEnemiesByKi.size() &&
            !m_static->targetableEnemiesByKi[static_cast<std::size_t>(ki)].empty())
        {
            return m_static->targetableEnemiesByKi[static_cast<std::size_t>(ki)];
        }
        return m_static ? std::span<const TilePoint>(m_static->enemyPositions) : std::span<const TilePoint>{};
    }

    std::span<const TilePoint> UnifiedTeamEvaluator::alternateFrontAnchorsFor(int ki) const
    {
        if (m_static && ki >= 0 && static_cast<std::size_t>(ki) < m_static->alternateFrontAnchorsByKi.size())
            return m_static->alternateFrontAnchorsByKi[static_cast<std::size_t>(ki)];
        return {};
    }

    int UnifiedTeamEvaluator::gridMinStepCost(int effGrid) const
    {
        if (m_fast && effGrid >= 0 && static_cast<std::size_t>(effGrid) < m_fast->gridMinStepCost.size())
            return m_fast->gridMinStepCost[static_cast<std::size_t>(effGrid)];
        if (m_prewarmed && effGrid >= 0 && static_cast<std::size_t>(effGrid) < m_prewarmed->gridMinStepCost.size())
            return m_prewarmed->gridMinStepCost[static_cast<std::size_t>(effGrid)];
        return -1;
    }

    int UnifiedTeamEvaluator::gridMaxFiniteCost(int effGrid) const
    {
        if (m_fast && effGrid >= 0 && static_cast<std::size_t>(effGrid) < m_fast->gridMaxFiniteCost.size())
            return m_fast->gridMaxFiniteCost[static_cast<std::size_t>(effGrid)];
        if (m_prewarmed && effGrid >= 0 && static_cast<std::size_t>(effGrid) < m_prewarmed->gridMaxFiniteCost.size())
            return m_prewarmed->gridMaxFiniteCost[static_cast<std::size_t>(effGrid)];
        return -1;
    }

    std::vector<std::int32_t> UnifiedTeamEvaluator::buildForwardTurnSteppedTurns(
        int effGrid, TilePoint from, int movePoints) const
    {
        return buildForwardTurnSteppedTurns(effGrid, std::span{&from, 1}, movePoints, nullptr);
    }

    std::vector<std::int32_t> UnifiedTeamEvaluator::buildForwardTurnSteppedTurns(
        int effGrid, std::span<const TilePoint> sources, int movePoints, std::int64_t * workLeft) const
    {
        if (workLeft != nullptr && *workLeft <= 0)
            return {};
        if (effGrid < 0 || effGrid >= static_cast<int>(m_local.grids.size()) || movePoints <= 0 ||
            m_local.width <= 0 || m_local.height <= 0 || sources.empty())
            return std::vector<std::int32_t>(m_cellCount, UNIFIED_UNREACHABLE_COST);
        const auto & grid = m_local.grids[static_cast<std::size_t>(effGrid)];
        const int w = m_local.width;
        const int h = m_local.height;
        const std::int32_t mp = movePoints;
        const auto uniformCost = grid.uniformStepCost();
        if (uniformCost > 0 && uniformCost <= mp && grid.width() == w && grid.height() == h &&
            m_cellCount <= static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()) &&
            (workLeft == nullptr || static_cast<std::uint64_t>(*workLeft) >= m_cellCount))
        {
            auto states = computeUniformForwardSteps(grid, sources);
            const std::int32_t stepsPerTurn = mp / uniformCost;
            std::int64_t reached = 0;
            for (auto & state : states)
            {
                if (state == std::numeric_limits<std::int32_t>::max())
                {
                    state = UNIFIED_UNREACHABLE_COST;
                    continue;
                }
                if (state == 0)
                {
                    ++reached;
                    continue;
                }
                // Consume whole movement batches before the final entered tile.
                const auto precedingSteps = state - 1;
                const std::int64_t encoded = static_cast<std::int64_t>(precedingSteps / stepsPerTurn) * mp +
                    static_cast<std::int64_t>(precedingSteps % stepsPerTurn + 1) * uniformCost;
                if (encoded < std::numeric_limits<std::int32_t>::max())
                {
                    state = static_cast<std::int32_t>(encoded);
                    ++reached;
                }
                else
                {
                    state = UNIFIED_UNREACHABLE_COST;
                }
            }
            if (workLeft != nullptr)
                *workLeft -= reached;
            return states;
        }
        std::vector<std::int32_t> turnsOut(m_cellCount, UNIFIED_UNREACHABLE_COST);
        std::vector<std::int32_t> bestState(m_cellCount, std::numeric_limits<std::int32_t>::max());

        // Dial buckets of stride (2 * mp + 1) preserve exact monotonic turn-quantized state in O(V + E).
        const std::size_t bucketCount = static_cast<std::size_t>(mp) * 2 + 1;
        std::vector<std::vector<std::int32_t>> buckets(bucketCount);
        for (const TilePoint source : sources)
        {
            if (source.x < 0 || source.x >= w || source.y < 0 || source.y >= h)
                continue;
            const std::int32_t cell = source.y * w + source.x;
            if (bestState[static_cast<std::size_t>(cell)] != 0)
            {
                bestState[static_cast<std::size_t>(cell)] = 0;
                buckets[0].push_back(cell);
            }
        }
        std::size_t remaining = buckets[0].size();
        std::int32_t curState = 0;
        while (remaining > 0)
        {
            while (buckets[static_cast<std::size_t>(curState) % bucketCount].empty())
                ++curState;
            const std::size_t curBucket = static_cast<std::size_t>(curState) % bucketCount;
            while (!buckets[curBucket].empty())
            {
                const std::int32_t curIdx = buckets[curBucket].back();
                buckets[curBucket].pop_back();
                --remaining;
                if (curState > bestState[static_cast<std::size_t>(curIdx)])
                    continue;
                if (workLeft != nullptr)
                {
                    if (*workLeft <= 0)
                        return {};
                    --*workLeft;
                }
                const int cx = curIdx % w;
                const int cy = curIdx / w;
                const std::int32_t curTurns = curState / mp;
                const std::int32_t curUsed = curState % mp;
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector step = entryStep(dir);
                    const int nx = cx + step.dx;
                    const int ny = cy + step.dy;
                    if (nx < 0 || nx >= w || ny < 0 || ny >= h || !grid.onGrid(nx, ny))
                        continue;
                    const std::int32_t edgeCost = grid.cost(nx, ny, dir);
                    if (edgeCost < 0 || edgeCost > mp)
                        continue;
                    const std::int32_t nextState = (curUsed + edgeCost <= mp)
                        ? (curTurns * mp + curUsed + edgeCost)
                        : ((curTurns + 1) * mp + edgeCost);
                    const std::int32_t nIdx = ny * w + nx;
                    if (nextState < bestState[static_cast<std::size_t>(nIdx)])
                    {
                        bestState[static_cast<std::size_t>(nIdx)] = nextState;
                        buckets[static_cast<std::size_t>(nextState) % bucketCount].push_back(nIdx);
                        ++remaining;
                    }
                }
            }
            ++curState;
        }
        for (std::size_t idx = 0; idx < m_cellCount; ++idx)
        {
            if (bestState[idx] < std::numeric_limits<std::int32_t>::max())
                turnsOut[idx] = bestState[idx];
        }
        return turnsOut;
    }

    const std::vector<std::int32_t> * UnifiedTeamEvaluator::forwardTurnSteppedField(
        int effGrid, TilePoint from, int movePoints) const
    {
        auto & sc = *m_sharedPathCache;
        const int profIdx = sc.findStepProfile(effGrid, movePoints);
        const std::size_t fromCell = static_cast<std::size_t>(from.y) * static_cast<std::size_t>(m_local.width) +
            static_cast<std::size_t>(from.x);
        const bool hasFlatSlot = profIdx >= 0 && sc.flatTurnStepped && fromCell < sc.cellCount;
        const std::size_t flatSlot = hasFlatSlot
            ? (static_cast<std::size_t>(profIdx) * sc.cellCount + fromCell) : 0;
        if (hasFlatSlot)
        {
            if (const auto * cached = sc.flatTurnStepped[flatSlot].load(std::memory_order_acquire);
                cached != nullptr)
            {
                return cached;
            }
        }
        const PathDistKey key{effGrid, from.x, from.y, movePoints, 0};
        if (sc.frozenForBatch)
        {
            if (const auto it = sc.turnSteppedCache.find(key); it != sc.turnSteppedCache.end())
                return &it->second;
            if (m_fast)
            {
                if (!m_fast->workerPathCache)
                    m_fast->workerPathCache = std::make_shared<PathCacheDelta>();
                auto & cacheOv = m_fast->workerPathCache->turnSteppedOverflow;
                if (const auto cit = cacheOv.find(key); cit != cacheOv.end())
                    return &cit->second;
                auto computed = buildForwardTurnSteppedTurns(effGrid, from, movePoints);
                if (!m_fast->workerPathDelta)
                    m_fast->workerPathDelta = std::make_shared<PathCacheDelta>();
                m_fast->workerPathDelta->turnSteppedOverflow.try_emplace(key, computed);
                auto [cit, ins] = cacheOv.emplace(key, std::move(computed));
                (void)ins;
                return &cit->second;
            }
        }
        {
            std::shared_lock<std::shared_mutex> readLock(sc.turnMutex);
            if (const auto it = sc.turnSteppedCache.find(key); it != sc.turnSteppedCache.end())
            {
                const std::vector<std::int32_t> * ptr = &it->second;
                if (hasFlatSlot)
                    sc.flatTurnStepped[flatSlot].store(ptr, std::memory_order_release);
                return ptr;
            }
        }
        std::vector<std::int32_t> computed = buildForwardTurnSteppedTurns(effGrid, from, movePoints);
        std::unique_lock<std::shared_mutex> writeLock(sc.turnMutex);
        auto [it, inserted] = sc.turnSteppedCache.emplace(key, std::move(computed));
        (void)inserted;
        const std::vector<std::int32_t> * ptr = &it->second;
        if (hasFlatSlot)
            sc.flatTurnStepped[flatSlot].store(ptr, std::memory_order_release);
        return ptr;
    }

    const std::vector<std::int32_t> * UnifiedTeamEvaluator::reverseTileDistField(
        int effGrid, TilePoint goal, bool allowAdjacent) const
    {
        auto & sc = *m_sharedPathCache;
        const std::size_t goalCell = static_cast<std::size_t>(goal.y) * static_cast<std::size_t>(m_local.width) +
            static_cast<std::size_t>(goal.x);
        const std::size_t flatSlot = static_cast<std::size_t>(effGrid) * m_cellCount + goalCell;
        auto & flatArr = allowAdjacent ? sc.flatTileAdjDist : sc.flatTileDist;
        if (flatArr && flatSlot < sc.flatSize)
        {
            if (const auto * cached = flatArr[flatSlot].load(std::memory_order_acquire); cached != nullptr)
                return cached;
        }
        const int range = allowAdjacent ? 1 : 0;
        const PathDistKey key{effGrid, goal.x, goal.y, range, range};
        if (sc.frozenForBatch)
        {
            if (const auto it = sc.tileCache.find(key); it != sc.tileCache.end())
                return &it->second;
            if (m_fast)
            {
                if (!m_fast->workerPathCache)
                    m_fast->workerPathCache = std::make_shared<PathCacheDelta>();
                auto & cacheOv = m_fast->workerPathCache->tileOverflow;
                if (const auto cit = cacheOv.find(key); cit != cacheOv.end())
                    return &cit->second;
                auto computed = buildReversePathDistances(effGrid, std::span<const TilePoint>(&goal, 1), range, range);
                if (!m_fast->workerPathDelta)
                    m_fast->workerPathDelta = std::make_shared<PathCacheDelta>();
                m_fast->workerPathDelta->tileOverflow.try_emplace(key, computed);
                auto [cit, ins] = cacheOv.emplace(key, std::move(computed));
                (void)ins;
                return &cit->second;
            }
        }
        {
            std::shared_lock<std::shared_mutex> readLock(sc.tileMutex);
            if (const auto it = sc.tileCache.find(key); it != sc.tileCache.end())
            {
                const std::vector<std::int32_t> * distPtr = &it->second;
                if (flatArr && flatSlot < sc.flatSize)
                    flatArr[flatSlot].store(distPtr, std::memory_order_release);
                return distPtr;
            }
        }
        std::vector<std::int32_t> computed =
            buildReversePathDistances(effGrid, std::span<const TilePoint>(&goal, 1), range, range);
        std::unique_lock<std::shared_mutex> writeLock(sc.tileMutex);
        auto [it, inserted] = sc.tileCache.emplace(key, std::move(computed));
        (void)inserted;
        const std::vector<std::int32_t> * distPtr = &it->second;
        if (flatArr && flatSlot < sc.flatSize)
            flatArr[flatSlot].store(distPtr, std::memory_order_release);
        return distPtr;
    }

    const std::vector<std::int32_t> * UnifiedTeamEvaluator::reverseRingDistField(
        int effGrid, TilePoint target, int effMin, int effMax) const
    {
        if (effMin == 1 && effMax == 1)
            return reverseTileDistField(effGrid, target, true);
        auto & sc = *m_sharedPathCache;
        const int profIdx = sc.findRingProfile(effGrid, effMin, effMax);
        const std::size_t targetCell = static_cast<std::size_t>(target.y) * static_cast<std::size_t>(m_local.width) +
            static_cast<std::size_t>(target.x);
        const bool hasFlatSlot = profIdx >= 0 && sc.flatRingDist && targetCell < sc.cellCount;
        const std::size_t flatSlot = hasFlatSlot
            ? (static_cast<std::size_t>(profIdx) * sc.cellCount + targetCell) : 0;
        if (hasFlatSlot)
        {
            if (const auto * cached = sc.flatRingDist[flatSlot].load(std::memory_order_acquire); cached != nullptr)
                return cached;
        }
        const PathDistKey key{effGrid, target.x, target.y, effMin, effMax};
        if (sc.frozenForBatch)
        {
            if (const auto it = sc.indirectCache.find(key); it != sc.indirectCache.end())
                return &it->second;
            if (m_fast)
            {
                if (!m_fast->workerPathCache)
                    m_fast->workerPathCache = std::make_shared<PathCacheDelta>();
                auto & cacheOv = m_fast->workerPathCache->indirectOverflow;
                if (const auto cit = cacheOv.find(key); cit != cacheOv.end())
                    return &cit->second;
                auto computed = buildReversePathDistances(effGrid, std::span<const TilePoint>(&target, 1), effMin, effMax);
                if (!m_fast->workerPathDelta)
                    m_fast->workerPathDelta = std::make_shared<PathCacheDelta>();
                m_fast->workerPathDelta->indirectOverflow.try_emplace(key, computed);
                auto [cit, ins] = cacheOv.emplace(key, std::move(computed));
                (void)ins;
                return &cit->second;
            }
        }
        {
            std::shared_lock<std::shared_mutex> readLock(sc.reverseMutex);
            if (const auto it = sc.indirectCache.find(key); it != sc.indirectCache.end())
            {
                const std::vector<std::int32_t> * ptr = &it->second;
                if (hasFlatSlot)
                    sc.flatRingDist[flatSlot].store(ptr, std::memory_order_release);
                return ptr;
            }
        }
        std::vector<std::int32_t> computed =
            buildReversePathDistances(effGrid, std::span<const TilePoint>(&target, 1), effMin, effMax);
        std::unique_lock<std::shared_mutex> writeLock(sc.reverseMutex);
        auto [it, inserted] = sc.indirectCache.emplace(key, std::move(computed));
        (void)inserted;
        const std::vector<std::int32_t> * ptr = &it->second;
        if (hasFlatSlot)
            sc.flatRingDist[flatSlot].store(ptr, std::memory_order_release);
        return ptr;
    }

    int UnifiedTeamEvaluator::effectiveGridId(int gridId) const
    {
        if (gridId >= 0 && static_cast<std::size_t>(gridId) < m_local.grids.size())
            return gridId;
        return !m_local.grids.empty() ? 0 : -1;
    }

    int UnifiedTeamEvaluator::mapProdGridToLocalGrid(int prodGridId) const
    {
        if (!m_static || prodGridId < 0 || static_cast<std::size_t>(prodGridId) >= m_static->prodGridToLocalGrid.size())
            return prodGridId;
        return m_static->prodGridToLocalGrid[static_cast<std::size_t>(prodGridId)];
    }

    int UnifiedTeamEvaluator::projectedSpawnAttackRingCost(
        int localGrid, TilePoint from, TilePoint target, int minR, int maxR) const
    {
        const int effGrid = effectiveGridId(localGrid);
        if (effGrid < 0 || m_local.width <= 0 || m_local.height <= 0 ||
            from.x < 0 || from.x >= m_local.width || from.y < 0 || from.y >= m_local.height ||
            target.x < 0 || target.x >= m_local.width || target.y < 0 || target.y >= m_local.height)
            return UNIFIED_UNREACHABLE_COST;
        const int effMin = std::max(1, minR);
        const int effMax = std::max(effMin, maxR);
        const int manh = manhattanDistance(from, target);
        if (manh >= effMin && manh <= effMax)
            return 0;
        const std::vector<std::int32_t> * distPtr = reverseRingDistField(effGrid, target, effMin, effMax);
        const std::size_t idx = static_cast<std::size_t>(from.y) * static_cast<std::size_t>(m_local.width) +
            static_cast<std::size_t>(from.x);
        if (distPtr != nullptr && idx < distPtr->size() && (*distPtr)[idx] < std::numeric_limits<std::int32_t>::max())
            return (*distPtr)[idx];
        return UNIFIED_UNREACHABLE_COST;
    }

    bool UnifiedTeamEvaluator::tileEnterable(const MobilityCostGrid & grid, TilePoint t)
    {
        if (!grid.onGrid(t.x, t.y))
            return false;
        for (const EntryDirection dir : ENTRY_DIRECTIONS)
        {
            if (grid.cost(t.x, t.y, dir) != IMPASSABLE_COST)
                return true;
        }
        return false;
    }

    std::vector<std::int32_t> UnifiedTeamEvaluator::buildReversePathDistancesOnGrid(
        const MobilityCostGrid & grid, std::span<const TilePoint> targets, int minRange, int maxRange,
        int minStepCost, int maxFiniteCost) const
    {
        const std::size_t cellCount =
            static_cast<std::size_t>(std::max(0, m_local.width)) * static_cast<std::size_t>(std::max(0, m_local.height));
        std::vector<std::int32_t> dist(cellCount, std::numeric_limits<std::int32_t>::max());
        if (targets.empty() || m_local.width <= 0 || m_local.height <= 0)
            return dist;
        const int width = m_local.width;
        const auto idxOf = [width](TilePoint t) {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(t.x);
        };
        int effMaxCost = maxFiniteCost;
        if (effMaxCost < 0)
        {
            int unusedMin = -1;
            computeGridStepBounds(grid, width, m_local.height, unusedMin, effMaxCost);
            (void)minStepCost;
        }
        const std::size_t bucketCount = static_cast<std::size_t>(std::max(1, effMaxCost)) + 1;
        const bool inPool = detail::threadLocalInUnifiedPool();
        const bool canReuseFast = m_fast && (!inPool || m_isWorkerClone) &&
            bucketCount <= TeamValueDetail::DIAL_BUCKET_COUNT;
        std::vector<std::vector<std::uint32_t>> dynBuckets;
        if (!canReuseFast)
            dynBuckets.resize(bucketCount);
        const auto seedBucket = [&](std::size_t bIdx, std::uint32_t cell) {
            if (canReuseFast)
                m_fast->revDialBuckets[bIdx].push_back(cell);
            else
                dynBuckets[bIdx].push_back(cell);
        };
        if (canReuseFast)
        {
            for (std::size_t b = 0; b < bucketCount; ++b)
                m_fast->revDialBuckets[b].clear();
        }
        std::size_t remaining = 0;
        for (const TilePoint t : targets)
        {
            if (!grid.onGrid(t.x, t.y))
                continue;
            if (minRange == 0)
            {
                const std::size_t tIdx = idxOf(t);
                if (dist[tIdx] > 0)
                {
                    dist[tIdx] = 0;
                    seedBucket(0, static_cast<std::uint32_t>(tIdx));
                    ++remaining;
                }
            }
            if (maxRange >= 1)
            {
                const int x0 = std::max(0, t.x - maxRange);
                const int x1 = std::min(width - 1, t.x + maxRange);
                const int y0 = std::max(0, t.y - maxRange);
                const int y1 = std::min(m_local.height - 1, t.y + maxRange);
                for (int y = y0; y <= y1; ++y)
                {
                    for (int x = x0; x <= x1; ++x)
                    {
                        const TilePoint p{x, y};
                        const int d = manhattanDistance(p, t);
                        if (d < minRange || d > maxRange || !tileEnterable(grid, p))
                            continue;
                        const std::size_t pIdx = idxOf(p);
                        if (dist[pIdx] > 0)
                        {
                            dist[pIdx] = 0;
                            seedBucket(0, static_cast<std::uint32_t>(pIdx));
                            ++remaining;
                        }
                    }
                }
            }
        }
        std::int32_t curD = 0;
        while (remaining > 0)
        {
            while (true)
            {
                const std::size_t b = static_cast<std::size_t>(curD) % bucketCount;
                const bool empty = canReuseFast ? m_fast->revDialBuckets[b].empty() : dynBuckets[b].empty();
                if (!empty)
                    break;
                ++curD;
            }
            const std::size_t curB = static_cast<std::size_t>(curD) % bucketCount;
            while (true)
            {
                auto & active = canReuseFast ? m_fast->revDialBuckets[curB] : dynBuckets[curB];
                if (active.empty())
                    break;
                const std::size_t curIdx = active.back();
                active.pop_back();
                --remaining;
                if (curD > dist[curIdx])
                    continue;
                const int cx = static_cast<int>(curIdx % static_cast<std::size_t>(width));
                const int cy = static_cast<int>(curIdx / static_cast<std::size_t>(width));
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector step = entryStep(dir);
                    const int px = cx - step.dx;
                    const int py = cy - step.dy;
                    if (!grid.onGrid(px, py))
                        continue;
                    const std::int32_t c = grid.cost(cx, cy, dir);
                    if (c == IMPASSABLE_COST || c < 0)
                        continue;
                    const std::int32_t nd = curD + c;
                    const std::size_t pIdx =
                        static_cast<std::size_t>(py) * static_cast<std::size_t>(width) + static_cast<std::size_t>(px);
                    if (nd < dist[pIdx])
                    {
                        dist[pIdx] = nd;
                        seedBucket(static_cast<std::size_t>(nd) % bucketCount, static_cast<std::uint32_t>(pIdx));
                        ++remaining;
                    }
                }
            }
            ++curD;
        }
        return dist;
    }

    std::vector<std::int32_t> UnifiedTeamEvaluator::buildReversePathDistances(
        int gridId, std::span<const TilePoint> targets, int minRange, int maxRange) const
    {
        if (gridId < 0 || gridId >= static_cast<int>(m_local.grids.size()))
            return std::vector<std::int32_t>(
                static_cast<std::size_t>(std::max(0, m_local.width)) *
                    static_cast<std::size_t>(std::max(0, m_local.height)),
                std::numeric_limits<std::int32_t>::max());
        return buildReversePathDistancesOnGrid(
            m_local.grids[static_cast<std::size_t>(gridId)], targets, minRange, maxRange,
            gridMinStepCost(gridId), gridMaxFiniteCost(gridId));
    }

    std::vector<std::int32_t> UnifiedTeamEvaluator::buildReverseTurnSteppedStateOnGrid(
        const MobilityCostGrid & grid, std::span<const TilePoint> targets, int movePoints,
        int minRange, int maxRange, int minStepCost, int maxFiniteCost) const
    {
        const std::size_t cellCount =
            static_cast<std::size_t>(std::max(0, m_local.width)) * static_cast<std::size_t>(std::max(0, m_local.height));
        if (movePoints <= 0 || targets.empty() || m_local.width <= 0 || m_local.height <= 0)
            return std::vector<std::int32_t>(cellCount, std::numeric_limits<std::int32_t>::max());
        if (maxFiniteCost > 0 && maxFiniteCost <= 1)
            return buildReversePathDistancesOnGrid(grid, targets, minRange, maxRange, minStepCost, maxFiniteCost);

        const int width = m_local.width;
        const int height = m_local.height;
        const std::int32_t mp = std::max(1, movePoints);
        std::vector<std::int32_t> bestState(cellCount, std::numeric_limits<std::int32_t>::max());
        const auto idxOf = [width](TilePoint t) -> std::size_t {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(t.x);
        };
        const std::size_t bucketCount = static_cast<std::size_t>(mp) * 2 + 1;
        std::vector<std::vector<std::uint32_t>> buckets(bucketCount);
        std::size_t remaining = 0;
        for (const TilePoint t : targets)
        {
            if (!grid.onGrid(t.x, t.y))
                continue;
            if (minRange == 0)
            {
                const std::size_t tIdx = idxOf(t);
                if (bestState[tIdx] > 0)
                {
                    bestState[tIdx] = 0;
                    buckets[0].push_back(static_cast<std::uint32_t>(tIdx));
                    ++remaining;
                }
            }
            if (maxRange >= 1)
            {
                const int x0 = std::max(0, t.x - maxRange);
                const int x1 = std::min(width - 1, t.x + maxRange);
                const int y0 = std::max(0, t.y - maxRange);
                const int y1 = std::min(height - 1, t.y + maxRange);
                for (int y = y0; y <= y1; ++y)
                {
                    for (int x = x0; x <= x1; ++x)
                    {
                        const TilePoint p{x, y};
                        const int d = manhattanDistance(p, t);
                        if (d < minRange || d > maxRange || !tileEnterable(grid, p))
                            continue;
                        const std::size_t pIdx = idxOf(p);
                        if (bestState[pIdx] > 0)
                        {
                            bestState[pIdx] = 0;
                            buckets[0].push_back(static_cast<std::uint32_t>(pIdx));
                            ++remaining;
                        }
                    }
                }
            }
        }
        std::int32_t curState = 0;
        while (remaining > 0)
        {
            while (buckets[static_cast<std::size_t>(curState) % bucketCount].empty())
                ++curState;
            const std::size_t curB = static_cast<std::size_t>(curState) % bucketCount;
            while (!buckets[curB].empty())
            {
                const std::size_t curIdx = buckets[curB].back();
                buckets[curB].pop_back();
                --remaining;
                if (curState > bestState[curIdx])
                    continue;
                const int cx = static_cast<int>(curIdx % static_cast<std::size_t>(width));
                const int cy = static_cast<int>(curIdx / static_cast<std::size_t>(width));
                const std::int32_t curTurns = curState / mp;
                const std::int32_t curUsed = curState % mp;
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector step = entryStep(dir);
                    const int px = cx - step.dx;
                    const int py = cy - step.dy;
                    if (px < 0 || px >= width || py < 0 || py >= height || !grid.onGrid(px, py))
                        continue;
                    const std::int32_t edgeCost = grid.cost(cx, cy, dir);
                    if (edgeCost < 0 || edgeCost > mp)
                        continue;
                    const std::int32_t nextState = (curUsed + edgeCost <= mp)
                        ? (curTurns * mp + curUsed + edgeCost)
                        : ((curTurns + 1) * mp + edgeCost);
                    const std::size_t pIdx =
                        static_cast<std::size_t>(py) * static_cast<std::size_t>(width) + static_cast<std::size_t>(px);
                    if (nextState < bestState[pIdx])
                    {
                        bestState[pIdx] = nextState;
                        buckets[static_cast<std::size_t>(nextState) % bucketCount].push_back(
                            static_cast<std::uint32_t>(pIdx));
                        ++remaining;
                    }
                }
            }
            ++curState;
        }
        return bestState;
    }

    std::vector<std::int32_t> UnifiedTeamEvaluator::buildReverseTurnSteppedState(
        int gridId, std::span<const TilePoint> targets, int movePoints, int minRange, int maxRange) const
    {
        if (gridId < 0 || gridId >= static_cast<int>(m_local.grids.size()))
            return std::vector<std::int32_t>(
                static_cast<std::size_t>(std::max(0, m_local.width)) *
                    static_cast<std::size_t>(std::max(0, m_local.height)),
                std::numeric_limits<std::int32_t>::max());
        return buildReverseTurnSteppedStateOnGrid(
            m_local.grids[static_cast<std::size_t>(gridId)], targets, movePoints, minRange, maxRange,
            gridMinStepCost(gridId), gridMaxFiniteCost(gridId));
    }

    std::vector<std::int32_t> UnifiedTeamEvaluator::buildReverseTurnSteppedTurnsOnGrid(
        const MobilityCostGrid & grid, std::span<const TilePoint> targets, int movePoints,
        int minRange, int maxRange, int minStepCost, int maxFiniteCost) const
    {
        std::vector<std::int32_t> states = buildReverseTurnSteppedStateOnGrid(
            grid, targets, movePoints, minRange, maxRange, minStepCost, maxFiniteCost);
        const int mp = std::max(1, movePoints);
        for (std::int32_t & v : states)
        {
            if (v < std::numeric_limits<std::int32_t>::max())
                v = TeamValueDetail::turnSteppedTurns(v, mp);
        }
        return states;
    }

    std::vector<std::int32_t> UnifiedTeamEvaluator::buildReverseTurnSteppedTurns(
        int gridId, std::span<const TilePoint> targets, int movePoints, int minRange, int maxRange) const
    {
        std::vector<std::int32_t> states = buildReverseTurnSteppedState(gridId, targets, movePoints, minRange, maxRange);
        const int mp = std::max(1, movePoints);
        for (std::int32_t & v : states)
        {
            if (v < std::numeric_limits<std::int32_t>::max())
                v = TeamValueDetail::turnSteppedTurns(v, mp);
        }
        return states;
    }

    int UnifiedTeamEvaluator::cachedGridSetPathDistance(
        std::span<const std::vector<std::int32_t>> table,
        std::span<const TilePoint> fallbackTargets, int ki, TilePoint dest) const
    {
        (void)fallbackTargets;
        if (ki >= 0 && ki < static_cast<int>(m_local.units.size()) &&
            m_local.width > 0 && m_local.height > 0 &&
            dest.x >= 0 && dest.x < m_local.width && dest.y >= 0 && dest.y < m_local.height)
        {
            const int gridId = pawnTravelGrid(m_local.units[static_cast<std::size_t>(ki)]);
            if (gridId >= 0 && static_cast<std::size_t>(gridId) < table.size() &&
                !table[static_cast<std::size_t>(gridId)].empty())
            {
                const std::size_t idx =
                    static_cast<std::size_t>(dest.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(dest.x);
                const auto & vec = table[static_cast<std::size_t>(gridId)];
                if (idx < vec.size() && vec[idx] < std::numeric_limits<std::int32_t>::max())
                    return vec[idx];
            }
        }
        return UNIFIED_UNREACHABLE_COST;
    }

    int UnifiedTeamEvaluator::enemyPathDistance(int ki, TilePoint dest) const
    {
        if (!m_static || ki < 0 || ki >= static_cast<int>(m_local.units.size()) ||
            m_local.width <= 0 || m_local.height <= 0 ||
            dest.x < 0 || dest.x >= m_local.width || dest.y < 0 || dest.y >= m_local.height)
            return UNIFIED_UNREACHABLE_COST;
        const std::size_t uKi = static_cast<std::size_t>(ki);
        if (uKi >= m_static->enemyPathSetIdxByKi.size())
            return UNIFIED_UNREACHABLE_COST;
        const std::int32_t setIdx = m_static->enemyPathSetIdxByKi[uKi];
        if (setIdx < 0 || static_cast<std::size_t>(setIdx) >= m_static->enemyPathTargetSets.size())
            return UNIFIED_UNREACHABLE_COST;
        const auto & fieldVec = m_static->enemyPathTargetSets[static_cast<std::size_t>(setIdx)].distField;
        const std::size_t idx = static_cast<std::size_t>(dest.y) * static_cast<std::size_t>(m_local.width) +
            static_cast<std::size_t>(dest.x);
        if (idx >= fieldVec.size() || fieldVec[idx] >= std::numeric_limits<std::int32_t>::max())
            return UNIFIED_UNREACHABLE_COST;
        const int rawDist = fieldVec[idx];
        if (rawDist == 0)
            return 0;
        const auto & pawn = m_local.units[uKi];
        const int gridId = pawnTravelGrid(pawn);
        const int effGrid = effectiveGridId(gridId);
        const int maxStep = effGrid >= 0 ? gridMaxFiniteCost(effGrid) : 0;
        if (maxStep > 0 && maxStep <= 1)
            return rawDist;
        const int mv = std::max(1, pawn.movement);
        const auto [minR, maxR] = unitAttackRange(ki);
        const std::span<const TilePoint> assigned = uKi < m_static->assignedEnemyTargetsByKi.size()
            ? std::span<const TilePoint>(m_static->assignedEnemyTargetsByKi[uKi]) : std::span<const TilePoint>{};
        const std::span<const TilePoint> targets = !assigned.empty()
            ? assigned : std::span<const TilePoint>(m_static->enemyPositions);
        int bestState = UNIFIED_UNREACHABLE_COST;
        if (!unitHasNativeWeapon(ki))
        {
            const bool allowAdj = pawn.supportsUnits;
            for (const TilePoint t : targets)
                bestState = std::min(bestState, gridTurnSteppedState(effGrid, dest, t, mv, allowAdj));
        }
        else
        {
            for (const TilePoint t : targets)
                bestState = std::min(bestState, gridAttackRingTurnSteppedState(effGrid, dest, t, mv, minR, maxR));
        }
        return bestState;
    }

    int UnifiedTeamEvaluator::repairPathDistance(int ki, TilePoint dest) const
    {
        if (!m_static || ki < 0 || ki >= static_cast<int>(m_local.units.size()) ||
            m_local.width <= 0 || m_local.height <= 0 ||
            dest.x < 0 || dest.x >= m_local.width || dest.y < 0 || dest.y >= m_local.height)
            return UNIFIED_UNREACHABLE_COST;
        const std::size_t uKi = static_cast<std::size_t>(ki);
        if (uKi >= m_static->repairDistIdxByKi.size() || uKi >= m_static->repairMaskIdxByKi.size())
            return UNIFIED_UNREACHABLE_COST;
        const std::int32_t dIdx = m_static->repairDistIdxByKi[uKi];
        const std::int32_t mIdx = m_static->repairMaskIdxByKi[uKi];
        if (dIdx < 0 || mIdx < 0)
            return UNIFIED_UNREACHABLE_COST;
        const auto & distVec = m_static->repairDistCache[static_cast<std::size_t>(dIdx)].distField;
        const auto & maskVec = m_static->repairSiteMaskCache[static_cast<std::size_t>(mIdx)].cellMask;
        const std::size_t cIdx = static_cast<std::size_t>(dest.y) * static_cast<std::size_t>(m_local.width) +
            static_cast<std::size_t>(dest.x);
        if (cIdx < maskVec.size() && maskVec[cIdx] != 0)
            return 0;
        if (cIdx >= distVec.size() || distVec[cIdx] >= std::numeric_limits<std::int32_t>::max())
            return UNIFIED_UNREACHABLE_COST;
        const auto & pawn = m_local.units[uKi];
        const int gridId = pawnTravelGrid(pawn);
        const int effGrid = effectiveGridId(gridId);
        const int maxStep = effGrid >= 0 ? gridMaxFiniteCost(effGrid) : 0;
        if (maxStep > 0 && maxStep <= 1)
            return distVec[cIdx];
        const int mv = std::max(1, pawn.movement);
        const std::vector<std::int32_t> * field = forwardTurnSteppedField(effGrid, dest, mv);
        if (field == nullptr)
            return UNIFIED_UNREACHABLE_COST;
        int bestState = UNIFIED_UNREACHABLE_COST;
        for (const TilePoint site : m_static->friendlyRepairSites)
        {
            if (site.x < 0 || site.x >= m_local.width || site.y < 0 || site.y >= m_local.height)
                continue;
            const std::size_t sIdx = static_cast<std::size_t>(site.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(site.x);
            if (sIdx < maskVec.size() && maskVec[sIdx] != 0 && sIdx < field->size())
                bestState = std::min(bestState, (*field)[sIdx]);
        }
        return bestState;
    }

    int UnifiedTeamEvaluator::unownedPropertyPathDistance(int ki, TilePoint dest) const
    {
        if (!m_static)
            return UNIFIED_UNREACHABLE_COST;
        const int closedDist = cachedGridSetPathDistance(
            m_static->unownedPropPathDistByGrid, m_static->unownedProperties, ki, dest);
        if (closedDist < UNIFIED_UNREACHABLE_COST)
        {
            if (closedDist == 0 || ki < 0 || ki >= static_cast<int>(m_local.units.size()))
                return closedDist;
            const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
            const int gridId = pawnTravelGrid(pawn);
            const int effGrid = effectiveGridId(gridId);
            const int maxStep = effGrid >= 0 ? gridMaxFiniteCost(effGrid) : 0;
            if (maxStep > 0 && maxStep <= 1)
                return closedDist;
            const int mv = std::max(1, pawn.movement);
            const std::vector<std::int32_t> * field = forwardTurnSteppedField(effGrid, dest, mv);
            if (field == nullptr)
                return UNIFIED_UNREACHABLE_COST;
            int bestState = UNIFIED_UNREACHABLE_COST;
            for (const TilePoint prop : m_static->unownedProperties)
            {
                if (prop.x < 0 || prop.x >= m_local.width || prop.y < 0 || prop.y >= m_local.height)
                    continue;
                const std::size_t pIdx = static_cast<std::size_t>(prop.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(prop.x);
                if (pIdx < field->size())
                    bestState = std::min(bestState, (*field)[pIdx]);
            }
            return bestState;
        }
        if (m_static->openPropPathDistByGrid.empty())
            return closedDist;
        if (ki >= 0 && ki < static_cast<int>(m_local.units.size()) &&
            m_local.width > 0 && m_local.height > 0 &&
            dest.x >= 0 && dest.x < m_local.width && dest.y >= 0 && dest.y < m_local.height)
        {
            const int gridId = pawnTravelGrid(m_local.units[static_cast<std::size_t>(ki)]);
            if (gridId >= 0 && static_cast<std::size_t>(gridId) < m_static->openPropPathDistByGrid.size())
            {
                const auto & vec = m_static->openPropPathDistByGrid[static_cast<std::size_t>(gridId)];
                const std::size_t idx = static_cast<std::size_t>(dest.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(dest.x);
                if (idx < vec.size() && vec[idx] < std::numeric_limits<std::int32_t>::max())
                    return m_static->maxDist + vec[idx];
            }
        }
        return closedDist;
    }

    int UnifiedTeamEvaluator::unownedFactoryPathDistance(int ki, TilePoint dest) const
    {
        if (!m_static)
            return UNIFIED_UNREACHABLE_COST;
        const int rawDist = cachedGridSetPathDistance(
            m_static->unownedFactoryPathDistByGrid, m_static->unownedFactories, ki, dest);
        if (rawDist >= UNIFIED_UNREACHABLE_COST || rawDist == 0 || ki < 0 || ki >= static_cast<int>(m_local.units.size()))
            return rawDist;
        const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
        const int gridId = pawnTravelGrid(pawn);
        const int effGrid = effectiveGridId(gridId);
        const int maxStep = effGrid >= 0 ? gridMaxFiniteCost(effGrid) : 0;
        if (maxStep > 0 && maxStep <= 1)
            return rawDist;
        const int mv = std::max(1, pawn.movement);
        const std::vector<std::int32_t> * field = forwardTurnSteppedField(effGrid, dest, mv);
        if (field == nullptr)
            return UNIFIED_UNREACHABLE_COST;
        int bestState = UNIFIED_UNREACHABLE_COST;
        for (const TilePoint fac : m_static->unownedFactories)
        {
            if (fac.x < 0 || fac.x >= m_local.width || fac.y < 0 || fac.y >= m_local.height)
                continue;
            const std::size_t fIdx = static_cast<std::size_t>(fac.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(fac.x);
            if (fIdx < field->size())
                bestState = std::min(bestState, (*field)[fIdx]);
        }
        return bestState;
    }

    int UnifiedTeamEvaluator::combatObjectivePathDistance(int ki, TilePoint dest) const
    {
        if (m_static && !m_static->enemyOwnedProperties.empty())
        {
            const int ed = cachedGridSetPathDistance(
                m_static->enemyPropPathDistByGrid, m_static->enemyOwnedProperties, ki, dest);
            if (ed < UNIFIED_UNREACHABLE_COST)
            {
                if (ed == 0 || ki < 0 || ki >= static_cast<int>(m_local.units.size()))
                    return ed;
                const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
                const int gridId = pawnTravelGrid(pawn);
                const int effGrid = effectiveGridId(gridId);
                const int maxStep = effGrid >= 0 ? gridMaxFiniteCost(effGrid) : 0;
                if (maxStep > 0 && maxStep <= 1)
                    return ed;
                const int mv = std::max(1, pawn.movement);
                const std::vector<std::int32_t> * field = forwardTurnSteppedField(effGrid, dest, mv);
                if (field != nullptr)
                {
                    int bestState = UNIFIED_UNREACHABLE_COST;
                    for (const TilePoint prop : m_static->enemyOwnedProperties)
                    {
                        if (prop.x < 0 || prop.x >= m_local.width || prop.y < 0 || prop.y >= m_local.height)
                            continue;
                        const std::size_t pIdx =
                            static_cast<std::size_t>(prop.y) * static_cast<std::size_t>(m_local.width) +
                            static_cast<std::size_t>(prop.x);
                        if (pIdx < field->size())
                            bestState = std::min(bestState, (*field)[pIdx]);
                    }
                    if (bestState < UNIFIED_UNREACHABLE_COST)
                        return bestState;
                }
            }
        }
        return unownedPropertyPathDistance(ki, dest);
    }

    int UnifiedTeamEvaluator::gridTileDistance(int gridId, TilePoint from, TilePoint goal, bool allowAdjacent) const
    {
        if (from == goal)
            return 0;
        if (allowAdjacent && manhattanDistance(from, goal) <= 1)
            return 0;
        const int effGrid = effectiveGridId(gridId);
        if (effGrid < 0 || m_local.width <= 0 || m_local.height <= 0 ||
            from.x < 0 || from.x >= m_local.width || from.y < 0 || from.y >= m_local.height ||
            goal.x < 0 || goal.x >= m_local.width || goal.y < 0 || goal.y >= m_local.height)
            return UNIFIED_UNREACHABLE_COST;
        const std::vector<std::int32_t> * distPtr = reverseTileDistField(effGrid, goal, allowAdjacent);
        const std::size_t idx = static_cast<std::size_t>(from.y) * static_cast<std::size_t>(m_local.width) +
            static_cast<std::size_t>(from.x);
        if (distPtr != nullptr && idx < distPtr->size() &&
            (*distPtr)[idx] < std::numeric_limits<std::int32_t>::max())
            return (*distPtr)[idx];
        return UNIFIED_UNREACHABLE_COST;
    }

    int UnifiedTeamEvaluator::tilePathDistance(int ki, TilePoint from, TilePoint goal, bool allowAdjacent) const
    {
        if (from == goal)
            return 0;
        const int gridId = (ki >= 0 && ki < static_cast<int>(m_local.units.size()))
            ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(ki)]) : -1;
        return gridTileDistance(gridId, from, goal, allowAdjacent);
    }

    int UnifiedTeamEvaluator::gridTurnSteppedState(
        int gridId, TilePoint from, TilePoint goal, int movePoints, bool allowAdjacent) const
    {
        if (from == goal)
            return 0;
        if (allowAdjacent && manhattanDistance(from, goal) <= 1)
            return 0;
        if (movePoints <= 0)
            return UNIFIED_UNREACHABLE_COST;
        const int effGrid = effectiveGridId(gridId);
        if (effGrid < 0 || m_local.width <= 0 || m_local.height <= 0 ||
            from.x < 0 || from.x >= m_local.width || from.y < 0 || from.y >= m_local.height ||
            goal.x < 0 || goal.x >= m_local.width || goal.y < 0 || goal.y >= m_local.height)
            return UNIFIED_UNREACHABLE_COST;
        const int maxStep = gridMaxFiniteCost(effGrid);
        if (maxStep > 0 && maxStep <= 1)
            return gridTileDistance(effGrid, from, goal, allowAdjacent);
        const std::vector<std::int32_t> * field = forwardTurnSteppedField(effGrid, from, movePoints);
        if (field == nullptr)
            return UNIFIED_UNREACHABLE_COST;
        const auto cellState = [&](TilePoint t) -> int {
            const std::size_t idx = static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(t.x);
            return idx < field->size() ? (*field)[idx] : UNIFIED_UNREACHABLE_COST;
        };
        int best = cellState(goal);
        if (allowAdjacent)
        {
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const TilePoint adj{goal.x + step.dx, goal.y + step.dy};
                if (adj.x >= 0 && adj.x < m_local.width && adj.y >= 0 && adj.y < m_local.height)
                    best = std::min(best, cellState(adj));
            }
        }
        return best;
    }

    int UnifiedTeamEvaluator::unitTurnSteppedState(
        int ki, TilePoint from, TilePoint goal, int movePoints, bool allowAdjacent) const
    {
        if (from == goal)
            return 0;
        const int gridId = (ki >= 0 && ki < static_cast<int>(m_local.units.size()))
            ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(ki)]) : -1;
        return gridTurnSteppedState(gridId, from, goal, movePoints, allowAdjacent);
    }

    int UnifiedTeamEvaluator::gridTurnSteppedTurns(
        int gridId, TilePoint from, TilePoint goal, int movePoints, bool allowAdjacent) const
    {
        const int state = gridTurnSteppedState(gridId, from, goal, movePoints, allowAdjacent);
        if (state >= UNIFIED_UNREACHABLE_COST)
            return UNIFIED_UNREACHABLE_COST;
        return TeamValueDetail::turnSteppedTurns(state, movePoints);
    }

    int UnifiedTeamEvaluator::exactGridWalkTurns(
        int gridId, TilePoint from, TilePoint goal, int movePoints, int precomputedCost) const
    {
        if (precomputedCost <= 0)
            return 0;
        if (precomputedCost >= UNIFIED_UNREACHABLE_COST)
            return UNIFIED_UNREACHABLE_COST;
        const int effGrid = effectiveGridId(gridId);
        if (effGrid >= 0 && gridMaxFiniteCost(effGrid) <= 1)
            return TeamValueDetail::turnSteppedTurns(precomputedCost, movePoints);
        return gridTurnSteppedTurns(gridId, from, goal, movePoints, false);
    }

    int UnifiedTeamEvaluator::unitTurnSteppedTurns(
        int ki, TilePoint from, TilePoint goal, int movePoints, bool allowAdjacent) const
    {
        if (from == goal)
            return 0;
        const int gridId = (ki >= 0 && ki < static_cast<int>(m_local.units.size()))
            ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(ki)]) : -1;
        return gridTurnSteppedTurns(gridId, from, goal, movePoints, allowAdjacent);
    }

    int UnifiedTeamEvaluator::gridAttackRingTurnSteppedState(
        int gridId, TilePoint from, TilePoint target, int movePoints, int minRange, int maxRange) const
    {
        const int effMin = std::max(1, minRange);
        const int effMax = std::max(effMin, maxRange);
        const int manh = manhattanDistance(from, target);
        if (manh >= effMin && manh <= effMax)
            return 0;
        if (movePoints <= 0)
            return UNIFIED_UNREACHABLE_COST;
        const int effGrid = effectiveGridId(gridId);
        if (effGrid < 0 || m_local.width <= 0 || m_local.height <= 0 ||
            from.x < 0 || from.x >= m_local.width || from.y < 0 || from.y >= m_local.height ||
            target.x < 0 || target.x >= m_local.width || target.y < 0 || target.y >= m_local.height)
            return UNIFIED_UNREACHABLE_COST;
        if (effMin == 1 && effMax == 1)
            return gridTurnSteppedState(effGrid, from, target, movePoints, true);
        const int maxStep = gridMaxFiniteCost(effGrid);
        if (maxStep > 0 && maxStep <= 1)
            return projectedSpawnAttackRingCost(effGrid, from, target, effMin, effMax);
        const std::vector<std::int32_t> * field = forwardTurnSteppedField(effGrid, from, movePoints);
        if (field == nullptr)
            return UNIFIED_UNREACHABLE_COST;
        const int x0 = std::max(0, target.x - effMax);
        const int x1 = std::min(m_local.width - 1, target.x + effMax);
        const int y0 = std::max(0, target.y - effMax);
        const int y1 = std::min(m_local.height - 1, target.y + effMax);
        int bestState = UNIFIED_UNREACHABLE_COST;
        for (int y = y0; y <= y1; ++y)
        {
            for (int x = x0; x <= x1; ++x)
            {
                const TilePoint p{x, y};
                const int d = manhattanDistance(p, target);
                if (d < effMin || d > effMax)
                    continue;
                const std::size_t pIdx =
                    static_cast<std::size_t>(y) * static_cast<std::size_t>(m_local.width) + static_cast<std::size_t>(x);
                if (pIdx < field->size())
                    bestState = std::min(bestState, (*field)[pIdx]);
            }
        }
        return bestState;
    }

    int UnifiedTeamEvaluator::unitAttackRingTurnSteppedState(
        int ki, TilePoint from, TilePoint target, int movePoints, int minRange, int maxRange) const
    {
        const int gridId = (ki >= 0 && ki < static_cast<int>(m_local.units.size()))
            ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(ki)]) : -1;
        return gridAttackRingTurnSteppedState(gridId, from, target, movePoints, minRange, maxRange);
    }

    int UnifiedTeamEvaluator::gridAttackRingTurnSteppedTurns(
        int gridId, TilePoint from, TilePoint target, int movePoints, int minRange, int maxRange) const
    {
        const int state = gridAttackRingTurnSteppedState(gridId, from, target, movePoints, minRange, maxRange);
        if (state >= UNIFIED_UNREACHABLE_COST)
            return UNIFIED_UNREACHABLE_COST;
        return TeamValueDetail::turnSteppedTurns(state, movePoints);
    }

    int UnifiedTeamEvaluator::unitAttackRingTurnSteppedTurns(
        int ki, TilePoint from, TilePoint target, int movePoints, int minRange, int maxRange) const
    {
        const int gridId = (ki >= 0 && ki < static_cast<int>(m_local.units.size()))
            ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(ki)]) : -1;
        return gridAttackRingTurnSteppedTurns(gridId, from, target, movePoints, minRange, maxRange);
    }

    int UnifiedTeamEvaluator::gridMoveCostForUnit(int ki, TilePoint from, TilePoint to) const
    {
        return tilePathDistance(ki, from, to, false);
    }

    bool UnifiedTeamEvaluator::enemyFactoryThreatensTile(TilePoint f, TilePoint tile) const
    {
        for (int ki = 0; ki < static_cast<int>(m_local.units.size()); ++ki)
        {
            const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
            if (pawn.present && pawn.capper)
            {
                const int move = std::max(1, pawn.movement);
                return tilePathDistance(ki, f, tile, true) <= move;
            }
        }
        return false;
    }

    bool UnifiedTeamEvaluator::canSpawnReachAttack(
        int gridId, int moveBudget, int minRange, int maxRange, TilePoint from, TilePoint target) const
    {
        const int effMin = std::max(1, minRange);
        const int effMax = std::max(effMin, maxRange);
        const int manh = manhattanDistance(from, target);
        if (manh >= effMin && manh <= effMax)
            return true;
        if (moveBudget <= 0)
            return false;
        const int effGrid = effectiveGridId(gridId);
        if (effGrid < 0 || m_local.width <= 0 || m_local.height <= 0 ||
            from.x < 0 || from.x >= m_local.width || from.y < 0 || from.y >= m_local.height ||
            target.x < 0 || target.x >= m_local.width || target.y < 0 || target.y >= m_local.height)
            return false;
        const int minStep = gridMinStepCost(effGrid);
        if (minStep >= 1)
        {
            const int ringDelta = std::max(0, std::max(manh - effMax, effMin - manh));
            if (static_cast<std::int64_t>(ringDelta) * static_cast<std::int64_t>(minStep) > moveBudget)
                return false;
        }
        const std::vector<std::int32_t> * distPtr = reverseRingDistField(effGrid, target, effMin, effMax);
        const std::size_t idx = static_cast<std::size_t>(from.y) * static_cast<std::size_t>(m_local.width) +
            static_cast<std::size_t>(from.x);
        return distPtr != nullptr && idx < distPtr->size() && (*distPtr)[idx] <= moveBudget;
    }

    bool UnifiedTeamEvaluator::canUnitReachAttack(
        int ki, TilePoint from, TilePoint target, int moveBudget, int minRange, int maxRange) const
    {
        const int effMin = std::max(1, minRange);
        const int effMax = std::max(effMin, maxRange);
        const int manh = manhattanDistance(from, target);
        if (manh >= effMin && manh <= effMax)
            return true;
        if (moveBudget <= 0)
            return false;
        const int gridId = (ki >= 0 && ki < static_cast<int>(m_local.units.size()))
            ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(ki)]) : -1;
        return canSpawnReachAttack(gridId, moveBudget, effMin, effMax, from, target);
    }

    std::pair<int, int> UnifiedTeamEvaluator::unitRangePublic(int ki) const
    {
        return unitAttackRange(ki);
    }

    int UnifiedTeamEvaluator::attackRingPathCostPublic(int ki, TilePoint from, TilePoint target, int minR, int maxR) const
    {
        return attackRingPathCost(ki, from, target, minR, maxR);
    }

    int UnifiedTeamEvaluator::tilePathDistancePublic(int ki, TilePoint from, TilePoint to, bool allowAdjacent) const
    {
        return tilePathDistance(ki, from, to, allowAdjacent);
    }

    int UnifiedTeamEvaluator::attackRingPathCost(int ki, TilePoint from, TilePoint target, int minR, int maxR) const
    {
        const int effMin = std::max(1, minR);
        const int effMax = std::max(effMin, maxR);
        const int manh = manhattanDistance(from, target);
        if (manh >= effMin && manh <= effMax)
            return 0;
        if (effMin == 1 && effMax == 1)
            return tilePathDistance(ki, from, target, true);
        const int gridId = (ki >= 0 && ki < static_cast<int>(m_local.units.size()))
            ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(ki)]) : -1;
        const int effGrid = effectiveGridId(gridId);
        if (effGrid < 0 || m_local.width <= 0 || m_local.height <= 0 ||
            from.x < 0 || from.x >= m_local.width || from.y < 0 || from.y >= m_local.height ||
            target.x < 0 || target.x >= m_local.width || target.y < 0 || target.y >= m_local.height)
            return UNIFIED_UNREACHABLE_COST;
        const std::vector<std::int32_t> * distPtr = reverseRingDistField(effGrid, target, effMin, effMax);
        const std::size_t idx = static_cast<std::size_t>(from.y) * static_cast<std::size_t>(m_local.width) +
            static_cast<std::size_t>(from.x);
        if (distPtr != nullptr && idx < distPtr->size() &&
            (*distPtr)[idx] < std::numeric_limits<std::int32_t>::max())
            return (*distPtr)[idx];
        return UNIFIED_UNREACHABLE_COST;
    }

    std::uint32_t UnifiedTeamEvaluator::nextBfsGen() const
    {
        if (m_bfsGen.size() != m_cellCount)
        {
            m_bfsGen.assign(m_cellCount, 0);
            m_bfsDist.assign(m_cellCount, 0);
            m_curBfsGen = 0;
        }
        if (++m_curBfsGen == 0)
        {
            std::fill(m_bfsGen.begin(), m_bfsGen.end(), 0);
            m_curBfsGen = 1;
        }
        return m_curBfsGen;
    }

    std::uint32_t UnifiedTeamEvaluator::nextOccFriendlyGen() const
    {
        if (m_fast && m_fast->friendlyReach)
            resetOccReachState(m_fast->friendlyReach.get());
        if (m_occFriendlyGen.size() != m_cellCount)
        {
            m_occFriendlyGen.assign(m_cellCount, 0);
            m_occFriendlyKi.assign(m_cellCount, -1);
            m_curOccFriendlyGen = 0;
        }
        if (++m_curOccFriendlyGen == 0)
        {
            std::fill(m_occFriendlyGen.begin(), m_occFriendlyGen.end(), 0);
            m_curOccFriendlyGen = 1;
        }
        return m_curOccFriendlyGen;
    }

    std::uint32_t UnifiedTeamEvaluator::nextOccEnemyGen() const
    {
        if (m_fast && m_fast->enemyReach)
            resetOccReachState(m_fast->enemyReach.get());
        if (m_occEnemyGen.size() != m_cellCount)
        {
            m_occEnemyGen.assign(m_cellCount, 0);
            m_occEnemyKi.assign(m_cellCount, -1);
            m_curOccEnemyGen = 0;
        }
        if (++m_curOccEnemyGen == 0)
        {
            std::fill(m_occEnemyGen.begin(), m_occEnemyGen.end(), 0);
            m_curOccEnemyGen = 1;
        }
        return m_curOccEnemyGen;
    }

    bool UnifiedTeamEvaluator::boundedCanReachGoalOnOcc(
        int moverKi, int gridId, TilePoint start, TilePoint goal, int moveBudget,
        std::uint32_t occGen, TilePoint ignoredTile,
        const std::vector<std::uint32_t> & genGrid,
        const std::vector<int> & kiGrid) const
    {
        (void)kiGrid;
        if (start == goal)
            return true;
        const int effGrid = effectiveGridId(gridId);
        if (moveBudget <= 0 || effGrid < 0 || m_cellCount == 0)
            return false;
        const auto & grid = m_local.grids[static_cast<std::size_t>(effGrid)];
        if (!grid.onGrid(start.x, start.y) || !grid.onGrid(goal.x, goal.y))
            return false;
        const bool ignoresCollision = (moverKi >= 0 && moverKi < static_cast<int>(m_local.units.size()))
            ? m_local.units[static_cast<std::size_t>(moverKi)].ignoresCollision : false;
        const int width = m_local.width;
        const auto idxOf = [width](TilePoint t) -> std::size_t {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(t.x);
        };
        const std::size_t startIdx = idxOf(start);
        const std::size_t goalIdx = idxOf(goal);
        if (!ignoresCollision && genGrid[goalIdx] == occGen && goal != ignoredTile)
            return false;

        // Tier 1 exact static true-distance lower bound and steepest-descent unblocked-witness fast path.
        const std::vector<std::int32_t> * revDist = reverseTileDistField(effGrid, goal, false);
        if (revDist != nullptr && startIdx < revDist->size())
        {
            const std::int32_t staticD = (*revDist)[startIdx];
            if (staticD > moveBudget)
                return false;
            if (ignoresCollision)
                return true;
            if (!grid.hasZeroCost())
            {
                std::size_t curIdx = startIdx;
                int curX = start.x;
                int curY = start.y;
                std::int32_t remD = staticD;
                bool witnessClear = true;
                while (curIdx != goalIdx)
                {
                    bool stepped = false;
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        const StepVector step = entryStep(dir);
                        const int nx = curX + step.dx;
                        const int ny = curY + step.dy;
                        if (!grid.onGrid(nx, ny))
                            continue;
                        const std::size_t nextIdx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(width) +
                            static_cast<std::size_t>(nx);
                        const std::int32_t c = grid.uncheckedCost(nextIdx, dir);
                        if (c <= 0 || (*revDist)[nextIdx] > remD - c)
                            continue;
                        if (genGrid[nextIdx] == occGen && (nx != ignoredTile.x || ny != ignoredTile.y))
                            continue;
                        curIdx = nextIdx;
                        curX = nx;
                        curY = ny;
                        remD = (*revDist)[nextIdx];
                        stepped = true;
                        break;
                    }
                    if (!stepped)
                    {
                        witnessClear = false;
                        break;
                    }
                }
                if (witnessClear)
                    return true;
            }
        }

        OccReachState * reachState = nullptr;
        if (m_fast && occGen != 0)
        {
            if (&genGrid == &m_occFriendlyGen && occGen == m_curOccFriendlyGen)
                reachState = m_fast->friendlyReach.get();
            else if (&genGrid == &m_occEnemyGen && occGen == m_curOccEnemyGen)
                reachState = m_fast->enemyReach.get();
        }
        const int maxCost = gridMaxFiniteCost(effGrid);
        const std::size_t bucketCount = static_cast<std::size_t>(std::max(1, maxCost)) + 1;
        const bool useFastBuckets = m_fast && bucketCount <= TeamValueDetail::DIAL_BUCKET_COUNT;

        const auto runFloodBitset = [&](std::vector<std::uint64_t> & pool, std::size_t bitWords,
                                        TilePoint ign, bool trackTouched,
                                        std::size_t & reachOffOut, std::size_t & touchedOffOut) {
            reachOffOut = pool.size();
            pool.resize(reachOffOut + bitWords * (trackTouched ? 2 : 1), 0ULL);
            touchedOffOut = trackTouched ? (reachOffOut + bitWords) : 0;
            const auto * planes = m_static && static_cast<std::size_t>(effGrid) < m_static->gridPlanes.size()
                ? &m_static->gridPlanes[effGrid] : nullptr;
            if (planes && planes->stepCost > 0 && reachState)
            {
                auto & state = *reachState;
                const auto & board = planes->enterable;
                const auto words = board.words.size();
                if (!state.occupiedReady)
                {
                    state.occupied.clear(width, m_local.height);
                    for (int y = 0; y < m_local.height; ++y)
                        for (int x = 0; x < width; ++x)
                            if (genGrid[static_cast<std::size_t>(y) * width + x] == occGen)
                                state.occupied.set(x, y);
                    state.occupiedReady = true;
                }
                state.frontier.assign(words, 0);
                state.next.resize(words);
                if (trackTouched) state.touched.assign(words, 0);
                const auto startBit = static_cast<std::size_t>(start.y) * board.stride + start.x;
                state.frontier[startBit / 64] |= std::uint64_t{1} << (startBit % 64);
                state.reached = state.frontier;
                const auto ignoreBit = grid.onGrid(ign.x, ign.y) ? static_cast<std::size_t>(ign.y) * board.stride + ign.x : std::numeric_limits<std::size_t>::max();
                const auto read = [&](std::ptrdiff_t i) { return static_cast<std::size_t>(i) < words ? state.frontier[static_cast<std::size_t>(i)] : std::uint64_t{0}; };
                const auto vertical = [&](std::ptrdiff_t i, bool down) {
                    const auto whole = static_cast<std::ptrdiff_t>(board.stride / 64);
                    const auto shift = board.stride % 64;
                    const auto source = down ? i - whole : i + whole;
                    const auto word = read(source);
                    if (!shift) return word;
                    return down ? (word << shift) | (read(source - 1) >> (64 - shift)) : (word >> shift) | (read(source + 1) << (64 - shift));
                };
                for (int moves = moveBudget / planes->stepCost; ; --moves)
                {
                    bool advanced = false;
                    for (std::size_t j = 0; j < words; ++j)
                    {
                        const auto i = static_cast<std::ptrdiff_t>(j);
                        const auto west = (read(i) >> 1) | (read(i + 1) << 63);
                        const auto east = (read(i) << 1) | (read(i - 1) >> 63);
                        const auto south = vertical(i, true);
                        const auto north = vertical(i, false);
                        auto blocked = ignoresCollision ? 0 : state.occupied.words[j];
                        if (ignoreBit / 64 == j) blocked &= ~(std::uint64_t{1} << (ignoreBit % 64));
                        if (trackTouched) state.touched[j] |= blocked & (east | west | north | south);
                        const auto & e = planes->entries;
                        const auto candidates = (west & e[static_cast<unsigned>(EntryDirection::West)].words[j]) |
                            (east & e[static_cast<unsigned>(EntryDirection::East)].words[j]) |
                            (south & e[static_cast<unsigned>(EntryDirection::South)].words[j]) |
                            (north & e[static_cast<unsigned>(EntryDirection::North)].words[j]);
                        state.next[j] = candidates & ~blocked & ~state.reached[j];
                        advanced |= state.next[j] != 0;
                    }
                    if (!moves || !advanced) break;
                    for (std::size_t j = 0; j < words; ++j) state.reached[j] |= state.next[j];
                    state.frontier.swap(state.next);
                }
                const TeamValueDetail::FastDivU64 strideDiv(board.stride);
                const auto publish = [&](const auto & bits, std::size_t off) {
                    for (std::size_t word = 0; word < words; ++word)
                        for (auto active = bits[word]; active; active &= active - 1)
                        {
                            const auto bit = word * 64 + static_cast<std::size_t>(std::countr_zero(active));
                            const auto row = strideDiv.quotient(bit);
                            setBitInPool(pool, off, row * static_cast<std::size_t>(width) + (bit - row * board.stride));
                        }
                };
                publish(state.reached, reachOffOut);
                if (trackTouched) publish(state.touched, touchedOffOut);
                return;
            }
            const std::uint32_t gen = nextBfsGen();
            std::vector<std::vector<std::uint32_t>> dynBuckets;
            if (!useFastBuckets)
                dynBuckets.resize(bucketCount);
            if (useFastBuckets)
            {
                for (std::size_t b = 0; b < bucketCount; ++b)
                    m_fast->floodDialBuckets[b].clear();
            }
            const auto pushBucket = [&](std::size_t bIdx, std::uint32_t cell) {
                if (useFastBuckets)
                    m_fast->floodDialBuckets[bIdx].push_back(cell);
                else
                    dynBuckets[bIdx].push_back(cell);
            };
            m_bfsGen[startIdx] = gen;
            m_bfsDist[startIdx] = 0;
            pushBucket(0, static_cast<std::uint32_t>(startIdx));
            std::size_t remaining = 1;
            std::int32_t curD = 0;
            const bool halo = planes && !planes->enterable.words.empty();
            const std::size_t haloPitch = static_cast<std::size_t>(width) + 2;
            const bool hasIgn = grid.onGrid(ign.x, ign.y);
            const std::size_t ignIdx = hasIgn ? idxOf(ign) : std::numeric_limits<std::size_t>::max();
            while (remaining > 0)
            {
                while (true)
                {
                    const std::size_t b = static_cast<std::size_t>(curD) % bucketCount;
                    const bool empty = useFastBuckets ? m_fast->floodDialBuckets[b].empty() : dynBuckets[b].empty();
                    if (!empty)
                        break;
                    ++curD;
                }
                const std::size_t curB = static_cast<std::size_t>(curD) % bucketCount;
                while (true)
                {
                    auto & active = useFastBuckets ? m_fast->floodDialBuckets[curB] : dynBuckets[curB];
                    if (active.empty())
                        break;
                    const std::size_t curIdx = active.back();
                    active.pop_back();
                    --remaining;
                    if (curD > m_bfsDist[curIdx])
                        continue;
                    setBitInPool(pool, reachOffOut, curIdx);
                    const auto cy = halo ? m_static->widthDivider.quotient(curIdx) : curIdx / static_cast<std::size_t>(width);
                    const auto cx = curIdx - cy * width;
                    const auto haloIndex = (cy + 1) * haloPitch + cx + 1;
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        std::size_t nextIdx;
                        if (halo)
                        {
                            const auto dst = m_static->haloCells[haloIndex + m_static->haloSteps[static_cast<unsigned>(dir)]];
                            if (dst == 0) continue;
                            nextIdx = static_cast<std::size_t>(dst - 1);
                        }
                        else
                        {
                            const StepVector step = entryStep(dir);
                            const TilePoint next{static_cast<int>(cx) + step.dx, static_cast<int>(cy) + step.dy};
                            if (!grid.onGrid(next.x, next.y)) continue;
                            nextIdx = idxOf(next);
                        }
                        if (!ignoresCollision && genGrid[nextIdx] == occGen && !(hasIgn && nextIdx == ignIdx))
                        {
                            if (trackTouched) setBitInPool(pool, touchedOffOut, nextIdx);
                            continue;
                        }
                        const auto c = halo ? grid.uncheckedCost(nextIdx, dir) : grid.cost(
                            static_cast<int>(nextIdx % width), static_cast<int>(nextIdx / width), dir);
                        if (c == IMPASSABLE_COST || c < 0)
                            continue;
                        const std::int32_t nd = curD + c;
                        if (nd <= moveBudget && (m_bfsGen[nextIdx] != gen || nd < m_bfsDist[nextIdx]))
                        {
                            m_bfsGen[nextIdx] = gen;
                            m_bfsDist[nextIdx] = nd;
                            pushBucket(static_cast<std::size_t>(nd) % bucketCount,
                                       static_cast<std::uint32_t>(nextIdx));
                            ++remaining;
                        }
                    }
                }
                ++curD;
            }
        };

        if (reachState != nullptr && m_cellCount > 0)
        {
            const std::size_t bitWords = (m_cellCount + TeamValueDetail::TEAM_BITS_PER_WORD - 1) /
                TeamValueDetail::TEAM_BITS_PER_WORD;
            ReachBitEntry baseEntry{};
            bool haveBase = false;
            if (moverKi >= 0 && static_cast<std::size_t>(moverKi) < reachState->baseByKi.size())
            {
                const auto & slot = reachState->baseByKi[static_cast<std::size_t>(moverKi)];
                if (slot.epoch == reachState->epoch && slot.effGrid == effGrid &&
                    slot.startIdx == static_cast<int>(startIdx) && slot.moveBudget == moveBudget)
                {
                    baseEntry = slot.entry;
                    haveBase = true;
                }
            }
            if (!haveBase)
            {
                const ReachCacheKey baseKey{moverKi, effGrid, static_cast<int>(startIdx), moveBudget, -1};
                auto baseIt = reachState->entries.find(baseKey);
                if (baseIt == reachState->entries.end())
                {
                    ReachBitEntry e{};
                    runFloodBitset(reachState->bitPool, bitWords, INVALID_TILE, true, e.reachOff, e.touchedOff);
                    baseIt = reachState->entries.emplace(baseKey, e).first;
                }
                baseEntry = baseIt->second;
                if (moverKi >= 0 && static_cast<std::size_t>(moverKi) < reachState->baseByKi.size())
                {
                    auto & slot = reachState->baseByKi[static_cast<std::size_t>(moverKi)];
                    slot.epoch = reachState->epoch;
                    slot.effGrid = effGrid;
                    slot.startIdx = static_cast<int>(startIdx);
                    slot.moveBudget = moveBudget;
                    slot.entry = baseEntry;
                }
            }
            if (testBitInPool(reachState->bitPool, baseEntry.reachOff, goalIdx))
                return true;
            if (ignoredTile.x < 0 || ignoredTile.x >= m_local.width ||
                ignoredTile.y < 0 || ignoredTile.y >= m_local.height)
                return false;
            const std::size_t ignIdx = idxOf(ignoredTile);
            if (!testBitInPool(reachState->bitPool, baseEntry.touchedOff, ignIdx))
                return false;
            const ReachCacheKey ignKey{
                moverKi, effGrid, static_cast<int>(startIdx), moveBudget, static_cast<int>(ignIdx)};
            auto ignIt = reachState->entries.find(ignKey);
            if (ignIt == reachState->entries.end())
            {
                ReachBitEntry e{};
                runFloodBitset(reachState->bitPool, bitWords, ignoredTile, false, e.reachOff, e.touchedOff);
                ignIt = reachState->entries.emplace(ignKey, e).first;
            }
            return testBitInPool(reachState->bitPool, ignIt->second.reachOff, goalIdx);
        }

        const std::uint32_t gen = nextBfsGen();
        std::vector<std::vector<std::uint32_t>> dynBuckets;
        if (!useFastBuckets)
            dynBuckets.resize(bucketCount);
        if (useFastBuckets)
        {
            for (std::size_t b = 0; b < bucketCount; ++b)
                m_fast->floodDialBuckets[b].clear();
        }
        const auto pushFb = [&](std::size_t bIdx, std::uint32_t cell) {
            if (useFastBuckets)
                m_fast->floodDialBuckets[bIdx].push_back(cell);
            else
                dynBuckets[bIdx].push_back(cell);
        };
        m_bfsGen[startIdx] = gen;
        m_bfsDist[startIdx] = 0;
        pushFb(0, static_cast<std::uint32_t>(startIdx));
        std::size_t remaining = 1;
        std::int32_t curD = 0;
        while (remaining > 0)
        {
            while (true)
            {
                const std::size_t b = static_cast<std::size_t>(curD) % bucketCount;
                const bool empty = useFastBuckets ? m_fast->floodDialBuckets[b].empty() : dynBuckets[b].empty();
                if (!empty)
                    break;
                ++curD;
            }
            const std::size_t curB = static_cast<std::size_t>(curD) % bucketCount;
            while (true)
            {
                auto & active = useFastBuckets ? m_fast->floodDialBuckets[curB] : dynBuckets[curB];
                if (active.empty())
                    break;
                const std::size_t curIdx = active.back();
                active.pop_back();
                --remaining;
                if (curD > m_bfsDist[curIdx])
                    continue;
                if (curIdx == goalIdx)
                    return true;
                const int cx = static_cast<int>(curIdx % static_cast<std::size_t>(width));
                const int cy = static_cast<int>(curIdx / static_cast<std::size_t>(width));
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector step = entryStep(dir);
                    const TilePoint next{cx + step.dx, cy + step.dy};
                    if (!grid.onGrid(next.x, next.y))
                        continue;
                    const std::size_t nextIdx = idxOf(next);
                    if (!ignoresCollision && genGrid[nextIdx] == occGen && next != ignoredTile)
                        continue;
                    const std::int32_t c = grid.cost(next.x, next.y, dir);
                    if (c == IMPASSABLE_COST || c < 0)
                        continue;
                    const std::int32_t nd = curD + c;
                    if (nd <= moveBudget &&
                        (revDist == nullptr || (*revDist)[nextIdx] <= moveBudget - nd) &&
                        (m_bfsGen[nextIdx] != gen || nd < m_bfsDist[nextIdx]))
                    {
                        m_bfsGen[nextIdx] = gen;
                        m_bfsDist[nextIdx] = nd;
                        if (nextIdx == goalIdx)
                            return true;
                        pushFb(static_cast<std::size_t>(nd) % bucketCount, static_cast<std::uint32_t>(nextIdx));
                        ++remaining;
                    }
                }
            }
            ++curD;
        }
        return false;
    }

    bool UnifiedTeamEvaluator::boundedCanReachGoal(
        int moverKi, int gridId, TilePoint start, TilePoint goal, int moveBudget,
        std::uint32_t occFriendlyGen, TilePoint ignoredFriendly, bool allowCollision) const
    {
        (void)allowCollision;
        return boundedCanReachGoalOnOcc(
            moverKi, gridId, start, goal, moveBudget, occFriendlyGen, ignoredFriendly,
            m_occFriendlyGen, m_occFriendlyKi);
    }

    void UnifiedTeamEvaluator::collectEscapeTilesCore(
        int moverKi, int gridId, TilePoint start, int moveBudget, bool ignoresCollision,
        std::uint32_t blockerGen, const std::vector<std::uint32_t> & blockerGenGrid,
        const std::vector<int> & blockerKiGrid, bool skipSameSideOcc,
        std::uint32_t sameSideGen, const std::vector<std::uint32_t> * sameSideGenGrid) const
    {
        (void)moverKi;
        (void)blockerKiGrid;
        m_escapeTilesScratch.clear();
        if (gridId < 0 || gridId >= static_cast<int>(m_local.grids.size()) || moveBudget <= 0 || m_cellCount == 0)
            return;
        const auto & grid = m_local.grids[static_cast<std::size_t>(gridId)];
        if (!grid.onGrid(start.x, start.y))
            return;
        const int width = m_local.width;
        const std::uint32_t gen = nextBfsGen();
        const auto idxOf = [width](TilePoint t) -> std::size_t {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(t.x);
        };
        const int maxCost = gridMaxFiniteCost(gridId);
        const std::size_t bucketCount = static_cast<std::size_t>(std::max(1, maxCost)) + 1;
        const bool useFastBuckets = m_fast && bucketCount <= TeamValueDetail::DIAL_BUCKET_COUNT;
        std::vector<std::vector<std::uint32_t>> dynBuckets;
        if (!useFastBuckets)
            dynBuckets.resize(bucketCount);
        if (useFastBuckets)
        {
            for (std::size_t b = 0; b < bucketCount; ++b)
                m_fast->floodDialBuckets[b].clear();
        }
        const auto pushEsc = [&](std::size_t bIdx, std::uint32_t cell) {
            if (useFastBuckets)
                m_fast->floodDialBuckets[bIdx].push_back(cell);
            else
                dynBuckets[bIdx].push_back(cell);
        };
        const std::size_t startIdx = idxOf(start);
        m_bfsGen[startIdx] = gen;
        m_bfsDist[startIdx] = 0;
        pushEsc(0, static_cast<std::uint32_t>(startIdx));
        std::size_t remaining = 1;
        std::int32_t curD = 0;
        while (remaining > 0)
        {
            while (true)
            {
                const std::size_t b = static_cast<std::size_t>(curD) % bucketCount;
                const bool empty = useFastBuckets ? m_fast->floodDialBuckets[b].empty() : dynBuckets[b].empty();
                if (!empty)
                    break;
                ++curD;
            }
            const std::size_t curB = static_cast<std::size_t>(curD) % bucketCount;
            while (true)
            {
                auto & active = useFastBuckets ? m_fast->floodDialBuckets[curB] : dynBuckets[curB];
                if (active.empty())
                    break;
                const std::size_t curIdx = active.back();
                active.pop_back();
                --remaining;
                if (curD > m_bfsDist[curIdx])
                    continue;
                const TilePoint cur{static_cast<int>(curIdx % static_cast<std::size_t>(width)),
                                    static_cast<int>(curIdx / static_cast<std::size_t>(width))};
                if (!skipSameSideOcc || cur == start ||
                    sameSideGenGrid == nullptr || (*sameSideGenGrid)[curIdx] != sameSideGen)
                {
                    m_escapeTilesScratch.push_back(cur);
                }
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector step = entryStep(dir);
                    const TilePoint next{cur.x + step.dx, cur.y + step.dy};
                    if (!grid.onGrid(next.x, next.y))
                        continue;
                    const std::size_t nextIdx = idxOf(next);
                    if (!ignoresCollision && blockerGenGrid[nextIdx] == blockerGen)
                        continue;
                    const std::int32_t c = grid.cost(next.x, next.y, dir);
                    if (c == IMPASSABLE_COST || c < 0)
                        continue;
                    const std::int32_t nd = curD + c;
                    if (nd <= moveBudget && (m_bfsGen[nextIdx] != gen || nd < m_bfsDist[nextIdx]))
                    {
                        m_bfsGen[nextIdx] = gen;
                        m_bfsDist[nextIdx] = nd;
                        pushEsc(static_cast<std::size_t>(nd) % bucketCount, static_cast<std::uint32_t>(nextIdx));
                        ++remaining;
                    }
                }
            }
            ++curD;
        }
    }

    void UnifiedTeamEvaluator::collectReachableEscapeTiles(
        int victimKi, int gridId, TilePoint start, int moveBudget,
        bool ignoresCollision, std::uint32_t occEnemyGen) const
    {
        collectEscapeTilesCore(
            victimKi, gridId, start, moveBudget, ignoresCollision,
            occEnemyGen, m_occEnemyGen, m_occEnemyKi,
            true, m_curOccFriendlyGen, &m_occFriendlyGen);
    }

    void UnifiedTeamEvaluator::collectEnemyEscapeTiles(
        int enemyKi, int gridId, TilePoint start, int moveBudget,
        bool ignoresCollision, std::uint32_t occFriendlyGen,
        std::uint32_t occEnemyGen) const
    {
        collectEscapeTilesCore(
            enemyKi, gridId, start, moveBudget, ignoresCollision,
            occFriendlyGen, m_occFriendlyGen, m_occFriendlyKi,
            true, occEnemyGen, &m_occEnemyGen);
    }

    void UnifiedTeamEvaluator::precomputeSideDailyFuel(StaticCache & cache, bool forEnemy)
    {
        if (cache.unitDailyFuelCost.size() != m_local.units.size())
            cache.unitDailyFuelCost.assign(m_local.units.size(), 0);
        const int horizon = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        for (std::size_t u = 0; u < m_local.units.size(); ++u)
        {
            const auto & p = m_local.units[u];
            if (p.enemy != forEnemy || p.maxFuel <= 0 || p.dailyFuelCost.value_or(0) <= 0 || p.replacementCost <= 0)
                continue;
            const int turnsTilDry = std::max(0, p.fuel / *p.dailyFuelCost);
            if (turnsTilDry < horizon)
                cache.unitDailyFuelCost[u] = p.replacementCost / std::max(1, horizon);
        }
    }

    void UnifiedTeamEvaluator::buildPostReplyBoardStateInto(
        const ReplyPassEvaluation & eval,
        std::span<const int> vacateKills,
        std::span<const int> deterredShooters,
        PostReplyBoardState & st) const
    {
        st.sourceEval = &eval;
        st.unitCount = m_unitCount;
        st.aliveAfterOwn.assign(m_unitCount, 0);
        st.aliveAfterReply.assign(m_unitCount, 0);
        st.hpAfterOwn.assign(m_unitCount, 0.0);
        st.hpAfterReply.assign(m_unitCount, 0.0);
        st.posAfterOwn.assign(m_unitCount, INVALID_TILE);
        st.posAfterReply.assign(m_unitCount, INVALID_TILE);
        st.isLoadBundled.assign(m_unitCount, 0);
        st.isVacateKilled.assign(m_unitCount, 0);
        st.isDeterredShooter.assign(m_unitCount, 0);
        st.firedInE0.assign(m_unitCount, 0);
        st.e0FiringTile.assign(m_unitCount, INVALID_TILE);
        st.e0CounterCap.assign(m_unitCount, 0);
        st.e0ShotNet.assign(m_unitCount, 0);
        st.actorSlotForKi.assign(m_unitCount, NO_UNIT);
        st.ownTargetShotCount.assign(m_unitCount, 0);
        st.ownTargetSingleShooter.assign(m_unitCount, NO_UNIT);
        st.ownTargetFirstRealBefore.assign(m_unitCount, UNSET_REAL_HP);
        st.usedInF1.assign(m_unitCount, 0);
        st.diedInF1Counter.assign(m_unitCount, 0);

        for (const int vk : vacateKills)
        {
            if (vk >= 0 && static_cast<std::size_t>(vk) < m_unitCount)
                st.isVacateKilled[static_cast<std::size_t>(vk)] = 1;
        }
        for (const int ds : deterredShooters)
        {
            if (ds >= 0 && static_cast<std::size_t>(ds) < m_unitCount)
                st.isDeterredShooter[static_cast<std::size_t>(ds)] = 1;
        }
        for (std::size_t ki = 0; ki < m_local.units.size(); ++ki)
        {
            const auto & up = m_local.units[ki];
            if (!up.present)
                continue;
            double hp = up.realHp >= 0.0 ? up.realHp
                : (ki < m_knowledge.units().size()
                       ? static_cast<double>(m_knowledge.units()[ki].hpRounded)
                       : UNIFIED_HP_STEPS_DOUBLE);
            st.hpAfterOwn[ki] = hp;
            st.hpAfterReply[ki] = hp;
            st.posAfterOwn[ki] = up.tile;
            st.posAfterReply[ki] = up.tile;
            if (hp > 0.0 && up.tile != INVALID_TILE)
            {
                st.aliveAfterOwn[ki] = 1;
                st.aliveAfterReply[ki] = (up.enemy || st.isVacateKilled[ki] == 0) ? 1 : 0;
            }
        }
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            if (ki < 0 || static_cast<std::size_t>(ki) >= m_unitCount)
                continue;
            const std::size_t u = static_cast<std::size_t>(ki);
            st.actorSlotForKi[u] = actor.actorSlot;
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            st.posAfterOwn[u] = cand.destination;
            st.posAfterReply[u] = cand.destination;
            if (isTransportLoadBundle(cand.source.bundle))
                st.isLoadBundled[u] = 1;
            const double ownHp = actor.stepsAfterOwnActions > 0
                ? static_cast<double>(actor.stepsAfterOwnActions) : 0.0;
            st.hpAfterOwn[u] = ownHp;
            st.aliveAfterOwn[u] = (ownHp > 0.0 && cand.destination != INVALID_TILE) ? 1 : 0;
            if (actor.destroyedBy == StockDeathCause::OwnAction ||
                (actor.stepsAfterOwnActions <= 0 && actor.stepsAfterReply <= 0))
            {
                st.hpAfterReply[u] = 0.0;
                st.aliveAfterReply[u] = 0;
            }
            else
            {
                const std::optional<double> detHp = !deterredShooters.empty()
                    ? isOnlyHitByDeterred(eval, ki, deterredShooters)
                    : std::nullopt;
                double repHp = detHp.value_or(static_cast<double>(actor.stepsAfterReply));
                if (!detHp.has_value())
                {
                    if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                        repHp = it->second;
                }
                st.hpAfterReply[u] = repHp;
                st.aliveAfterReply[u] =
                    (repHp > 0.0 && cand.destination != INVALID_TILE && st.isVacateKilled[u] == 0) ? 1 : 0;
            }
        }
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            for (const auto & comp : cand.source.bundle.components)
            {
                if (comp.kind == ComponentKind::Service &&
                    comp.service.serviceKind == ServiceActionKind::Unload &&
                    comp.service.cargoKnowledgeIndex >= 0 &&
                    static_cast<std::size_t>(comp.service.cargoKnowledgeIndex) < m_unitCount &&
                    comp.service.unloadTile != INVALID_TILE)
                {
                    const std::size_t cU = static_cast<std::size_t>(comp.service.cargoKnowledgeIndex);
                    TilePoint cargoOrig = m_local.units[cU].tile;
                    if (st.actorSlotForKi[cU] != NO_UNIT)
                    {
                        const auto & cAct = eval.actors[static_cast<std::size_t>(st.actorSlotForKi[cU])];
                        const auto & cMem = m_problem.actors()[static_cast<std::size_t>(cAct.actorSlot)];
                        cargoOrig = cMem.candidates[static_cast<std::size_t>(cAct.candidateIndex)].origin;
                    }
                    if (st.isLoadBundled[cU] != 0 && comp.service.unloadTile != cargoOrig)
                    {
                        st.isLoadBundled[cU] = 0;
                        st.posAfterOwn[cU] = comp.service.unloadTile;
                        st.posAfterReply[cU] = comp.service.unloadTile;
                    }
                }
            }
        }
        for (const auto & [ki, hp] : eval.realAfterReply)
        {
            if (ki < 0 || static_cast<std::size_t>(ki) >= m_unitCount)
                continue;
            const std::size_t u = static_cast<std::size_t>(ki);
            if (st.actorSlotForKi[u] != NO_UNIT || m_local.units[u].enemy)
                continue;
            const std::optional<double> detHp = !deterredShooters.empty()
                ? isOnlyHitByDeterred(eval, ki, deterredShooters)
                : std::nullopt;
            st.hpAfterReply[u] = detHp.value_or(hp);
            st.aliveAfterReply[u] =
                (st.hpAfterReply[u] > 0.0 && st.posAfterReply[u] != INVALID_TILE && st.isVacateKilled[u] == 0) ? 1 : 0;
        }
        for (const auto & actor : eval.actors)
        {
            const int tgt = actor.ownShot.target;
            if (tgt >= 0 && static_cast<std::size_t>(tgt) < m_unitCount)
            {
                const std::size_t u = static_cast<std::size_t>(tgt);
                st.hpAfterOwn[u] = std::min(st.hpAfterOwn[u], actor.ownShot.targetAfter);
                st.hpAfterReply[u] = st.hpAfterOwn[u];
            }
            else if (actor.grantedDamage > 0 && actor.ownShot.target == NO_UNIT &&
                     m_static != nullptr && actor.actorSlot >= 0 &&
                     static_cast<std::size_t>(actor.actorSlot) < m_problem.actors().size())
            {
                const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                if (actor.candidateIndex >= 0 &&
                    static_cast<std::size_t>(actor.candidateIndex) < member.candidates.size())
                {
                    const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                    for (const auto & comp : cand.source.bundle.components)
                    {
                        if (comp.kind == ComponentKind::Fire && !isTerrainTargetId(comp.fire.targetUnitId))
                        {
                            const auto & sortedIds = m_static->enemyEngineIdsSorted;
                            const auto it = std::lower_bound(sortedIds.begin(), sortedIds.end(), comp.fire.targetUnitId);
                            int tKi = (comp.fire.targetUnitId >= 0 && static_cast<std::size_t>(comp.fire.targetUnitId) < m_unitCount)
                                ? comp.fire.targetUnitId : NO_UNIT;
                            if (it != sortedIds.end() && *it == comp.fire.targetUnitId)
                                tKi = m_static->enemyKiByEngineId[static_cast<std::size_t>(it - sortedIds.begin())];
                            if (tKi >= 0 && static_cast<std::size_t>(tKi) < m_unitCount)
                            {
                                const std::size_t u = static_cast<std::size_t>(tKi);
                                st.hpAfterOwn[u] = std::max(0.0, st.hpAfterOwn[u] - static_cast<double>(actor.grantedDamage));
                                st.hpAfterReply[u] = st.hpAfterOwn[u];
                            }
                            break;
                        }
                    }
                }
            }
        }
        for (const auto & [ki, hp] : eval.enemyAfterOwn)
        {
            if (ki >= 0 && static_cast<std::size_t>(ki) < m_unitCount)
            {
                const std::size_t u = static_cast<std::size_t>(ki);
                st.hpAfterOwn[u] = std::min(st.hpAfterOwn[u], static_cast<double>(hp));
                st.hpAfterReply[u] = st.hpAfterOwn[u];
            }
        }
        for (const auto & s : eval.shots)
        {
            if (s.shooterIndex >= 0 && static_cast<std::size_t>(s.shooterIndex) < m_unitCount)
            {
                const std::size_t u = static_cast<std::size_t>(s.shooterIndex);
                if (st.isDeterredShooter[u] == 0)
                {
                    st.firedInE0[u] = 1;
                    if (st.e0FiringTile[u] == INVALID_TILE && s.firingTile != INVALID_TILE)
                        st.e0FiringTile[u] = s.firingTile;
                    if (s.counterCapital > 0)
                        st.e0CounterCap[u] += s.counterCapital;
                    st.e0ShotNet[u] += std::max<MilliFunds>(0, s.targetCapital - s.counterCapital);
                }
            }
            if (s.targetKnowledge >= 0 && static_cast<std::size_t>(s.targetKnowledge) < m_unitCount)
            {
                const std::size_t t = static_cast<std::size_t>(s.targetKnowledge);
                if (st.ownTargetShotCount[t] == 0)
                {
                    st.ownTargetSingleShooter[t] = s.shooterIndex;
                    st.ownTargetFirstRealBefore[t] = s.realBefore;
                }
                ++st.ownTargetShotCount[t];
            }
        }
        for (const auto & [eKi, _tile] : m_static->enemyUnits)
        {
            (void)_tile;
            const std::size_t u = static_cast<std::size_t>(eKi);
            if (st.isDeterredShooter[u] == 0)
            {
                // The reply already includes the counter paid by each participating shooter.
                if (const auto exact = eval.realAfterReply.find(eKi); exact != eval.realAfterReply.end())
                    st.hpAfterReply[u] = std::min(st.hpAfterOwn[u], exact->second);
                else if (const auto rounded = eval.enemyReplyHp.find(eKi); rounded != eval.enemyReplyHp.end())
                    st.hpAfterReply[u] = std::min(st.hpAfterOwn[u], static_cast<double>(rounded->second));
            }
            if (st.isDeterredShooter[u] == 0 && u < eval.combatLocations.size() &&
                eval.combatLocations[u] != INVALID_TILE)
            {
                st.posAfterReply[u] = eval.combatLocations[u];
            }
            st.aliveAfterOwn[u] = (st.hpAfterOwn[u] > 0.0 && st.posAfterOwn[u] != INVALID_TILE) ? 1 : 0;
            st.aliveAfterReply[u] = (st.hpAfterReply[u] > 0.0 && st.posAfterReply[u] != INVALID_TILE) ? 1 : 0;
        }
        st.preF1AliveAfterReply = st.aliveAfterReply;
        st.preF1HpAfterReply = st.hpAfterReply;
    }

    void UnifiedTeamEvaluator::applyVacateHandoffs(PostReplyBoardState &state,
                                                 std::span<const VacateRetaliationStrike> strikes)
    {
        for (const auto &strike : strikes)
        {
            if (strike.vacates.empty())
                continue;
            for (const auto &order : strike.vacates)
                state.posAfterReply[order.unitIndex] = order.destination;
            state.posAfterReply[strike.attackerKi] = strike.firingTile;
            state.hpAfterReply[strike.attackerKi] = strike.attackerHp;
            state.aliveAfterReply[strike.attackerKi] = strike.attackerHp > 0.0;
            state.firedInE0[strike.attackerKi] = 1;
            state.e0FiringTile[strike.attackerKi] = strike.firingTile;
            state.hpAfterReply[strike.targetKi] = strike.targetHp;
            state.aliveAfterReply[strike.targetKi] = strike.targetHp > 0.0;
        }
    }

    UnifiedTeamEvaluator::PostReplyBoardState UnifiedTeamEvaluator::buildPostReplyBoardState(
        const ReplyPassEvaluation & eval,
        std::span<const int> vacateKills,
        std::span<const int> deterredShooters) const
    {
        PostReplyBoardState st;
        buildPostReplyBoardStateInto(eval, vacateKills, deterredShooters, st);
        return st;
    }

    UnifiedTeamEvaluator::PostReplyBoardState UnifiedTeamEvaluator::resolvePostReplyState(
        const ReplyPassEvaluation & eval,
        std::span<const int> vacateKills,
        std::span<const int> deterredShooters,
        const PostReplyBoardState * stateOverride) const
    {
        if (stateOverride != nullptr)
            return *stateOverride;
        if (m_fast && m_fast->postReplyState.sourceEval == &eval &&
            vacateKills.empty() && deterredShooters.empty())
            return m_fast->postReplyState;
        return buildPostReplyBoardState(eval, vacateKills, deterredShooters);
    }

    void UnifiedTeamEvaluator::reconcilePostF1BoardStateInto(
        const PostReplyBoardState & baseState,
        const F1RetaliationResult * f1Res,
        const F1ForwardOutcome & f1Fwd,
        PostReplyBoardState & st) const
    {
        st = baseState;
        st.preF1AliveAfterReply = baseState.aliveAfterReply;
        st.preF1HpAfterReply = baseState.hpAfterReply;
        if (st.usedInF1.size() != m_unitCount)
            st.usedInF1.assign(m_unitCount, 0);
        if (st.diedInF1Counter.size() != m_unitCount)
            st.diedInF1Counter.assign(m_unitCount, 0);

        if (f1Res != nullptr)
        {
            for (const int uKi : f1Res->usedFriendlies)
            {
                if (uKi >= 0 && static_cast<std::size_t>(uKi) < m_unitCount)
                    st.usedInF1[static_cast<std::size_t>(uKi)] = 1;
            }
            for (const auto & [uKi, nPos] : f1Res->friendlyNextPos)
            {
                if (uKi >= 0 && static_cast<std::size_t>(uKi) < m_unitCount && nPos != INVALID_TILE)
                    st.posAfterReply[static_cast<std::size_t>(uKi)] = nPos;
            }
            for (const auto & [uKi, hp] : f1Res->friendlyAfterF1)
            {
                if (uKi >= 0 && static_cast<std::size_t>(uKi) < m_unitCount)
                {
                    const std::size_t u = static_cast<std::size_t>(uKi);
                    st.hpAfterReply[u] = std::max(0.0, std::min(st.hpAfterReply[u], hp));
                    if (st.hpAfterReply[u] <= 0.0)
                    {
                        st.aliveAfterReply[u] = 0;
                        st.diedInF1Counter[u] = 1;
                    }
                }
            }
            for (const auto & [eKi, hp] : f1Res->enemyAfterF1)
            {
                if (eKi >= 0 && static_cast<std::size_t>(eKi) < m_unitCount)
                {
                    const std::size_t e = static_cast<std::size_t>(eKi);
                    st.hpAfterReply[e] = std::max(0.0, std::min(st.hpAfterReply[e], hp));
                    if (st.hpAfterReply[e] <= 0.0)
                        st.aliveAfterReply[e] = 0;
                }
            }
        }

        const int capPts = m_stockField.capturePointsToCapture() > 0
            ? m_stockField.capturePointsToCapture() : UNIFIED_PROD_DEFAULT_CAP_POINTS;
        for (std::size_t ki = 0; ki < m_unitCount; ++ki)
        {
            const bool isEnemy = ki < m_local.units.size() && m_local.units[ki].enemy;
            bool e0CapCompleted = false;
            if (isEnemy && ki < m_knowledge.units().size())
            {
                const auto & known = m_knowledge.units()[ki];
                if (m_local.units[ki].capper && known.capturePoints > 0 && st.firedInE0[ki] == 0 &&
                    st.aliveAfterReply[ki] != 0)
                {
                    const int origHp = known.hpRounded > 0 ? known.hpRounded : UNIT_HP_STEPS;
                    const int origRate = known.captureRate > 0 ? known.captureRate : origHp;
                    const int curSteps = std::max(1, ceilHpSteps(st.hpAfterReply[ki]));
                    const int e0Rate = std::max(
                        1, replyCaptureRate(origRate, std::max(0, origHp - curSteps), false, origHp));
                    e0CapCompleted = (known.capturePoints + e0Rate >= capPts);
                }
            }
            if (ki < f1Fwd.unitUsedInF1.size() && f1Fwd.unitUsedInF1[ki] != 0)
                st.usedInF1[ki] = 1;
            if (!isEnemy && ki < f1Fwd.unitPosAfterF1.size() && f1Fwd.unitPosAfterF1[ki] != INVALID_TILE)
                st.posAfterReply[ki] = f1Fwd.unitPosAfterF1[ki];
            // Keep E0-completing cappers and leave E1 forward hits to downstream E1 evaluators.
            if (!e0CapCompleted && ki < f1Fwd.unitHpAfterF1.size() && f1Fwd.unitHpAfterF1[ki] >= 0.0)
            {
                if (isEnemy || (ki < f1Fwd.unitUsedInF1.size() && f1Fwd.unitUsedInF1[ki] != 0))
                {
                    st.hpAfterReply[ki] = std::max(0.0, std::min(st.hpAfterReply[ki], f1Fwd.unitHpAfterF1[ki]));
                    if (st.hpAfterReply[ki] <= 0.0)
                        st.aliveAfterReply[ki] = 0;
                }
            }
            if (ki < f1Fwd.unitDiedInF1Counter.size() && f1Fwd.unitDiedInF1Counter[ki] != 0)
                st.diedInF1Counter[ki] = 1;
        }
    }

    UnifiedTeamEvaluator::PostReplyBoardState UnifiedTeamEvaluator::reconcilePostF1BoardState(
        const PostReplyBoardState & baseState,
        const F1RetaliationResult * f1Res,
        const F1ForwardOutcome & f1Fwd) const
    {
        PostReplyBoardState st;
        reconcilePostF1BoardStateInto(baseState, f1Res, f1Fwd, st);
        return st;
    }

    void UnifiedTeamEvaluator::populateEvalSnapshot(const ReplyPassEvaluation & eval) const
    {
        if (!m_fast)
            return;
        buildPostReplyBoardStateInto(eval, {}, {}, m_fast->postReplyState);
    }

    std::int64_t UnifiedTeamEvaluator::computeGeodesicProgress(std::span<const int> choices) const
    {
        return quoteGeodesicProgress(choices, nullptr).value_or(0);
    }

    void UnifiedTeamEvaluator::populateGeoKilled(
        std::span<const int> choices, const ReplyPassEvaluation * replay,
        std::vector<std::uint8_t> & killed, bool & anyKilled) const
    {
        anyKilled = false;
        if (replay != nullptr)
        {
            killed.assign(m_unitCount, 0);
            for (const auto & [ki, hp] : replay->enemyAfterOwn)
            {
                if (ki >= 0 && static_cast<std::size_t>(ki) < killed.size() && hp <= 0)
                {
                    killed[static_cast<std::size_t>(ki)] = 1;
                    anyKilled = true;
                }
            }
        }
        else
            fillKilledEnemiesInChoices(choices, killed, anyKilled);
    }

    std::uint32_t UnifiedTeamEvaluator::populateGeoTransportGen(std::span<const int> choices) const
    {
        if (!m_static || m_static->friendlyTransports.empty() || !m_fast)
            return 0;
        if (++m_fast->curGeoTrGen == 0)
        {
            std::fill(m_fast->geoLoadGen.begin(), m_fast->geoLoadGen.end(), 0);
            std::fill(m_fast->geoUnloadGen.begin(), m_fast->geoUnloadGen.end(), 0);
            std::fill(m_fast->geoUnloadedCargoGen.begin(), m_fast->geoUnloadedCargoGen.end(), 0);
            m_fast->curGeoTrGen = 1;
        }
        const std::uint32_t trGen = m_fast->curGeoTrGen;
        for (const auto & member : m_problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (slot < 0 || slot >= static_cast<int>(choices.size()))
                continue;
            const int opt = choices[static_cast<std::size_t>(slot)];
            if (opt < 0 || opt >= static_cast<int>(member.candidates.size()))
                continue;
            isActorLoadOrUnloadTarget(
                member.candidates[static_cast<std::size_t>(opt)], m_unitCount,
                m_fast->geoUnloadGen, m_fast->geoLoadGen, m_fast->geoUnloadedCargoGen,
                m_fast->geoUnloadedCargoTile, member.knowledgeUnitIndex, trGen);
        }
        return trGen;
    }

    std::optional<std::int64_t> UnifiedTeamEvaluator::quoteGeodesicProgress(
        std::span<const int> choices, const ReplyPassEvaluation * replay) const
    {
        if (!m_static)
            return 0;
        std::int64_t progress = 0;
        std::vector<std::uint8_t> localKilled;
        auto & killed = m_fast ? m_fast->geoKilledScratch : localKilled;
        bool anyKilled = false;
        populateGeoKilled(choices, replay, killed, anyKilled);

        std::vector<GeoCapperChoiceRef> localCappers;
        auto & cappers = m_fast ? m_fast->geoCappersScratch : localCappers;
        cappers.clear();
        const std::uint32_t trGen = populateGeoTransportGen(choices);
        const int obsId = m_knowledge.observerId();
        const std::int64_t unreachableGeoCap = std::min<std::int64_t>(
            UNIFIED_GEO_UNREACHABLE_CAP,
            static_cast<std::int64_t>(m_static->maxDist) * TeamValueDetail::GEO_UNREACHABLE_MULT);

        for (const auto & member : m_problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (slot < 0 || slot >= static_cast<int>(choices.size()))
                continue;
            const int opt = choices[static_cast<std::size_t>(slot)];
            if (opt < 0 || opt >= static_cast<int>(member.candidates.size()))
                continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
            const int ki = member.knowledgeUnitIndex;
            const int actorMove = (ki >= 0 && ki < static_cast<int>(m_local.units.size()))
                ? std::max(1, m_local.units[static_cast<std::size_t>(ki)].movement) : 1;
            const bool sameTurnLoadUnload = isTransportLoadBundle(cand.source.bundle) &&
                m_fast && trGen != 0 && ki >= 0 &&
                static_cast<std::size_t>(ki) < m_fast->geoUnloadedCargoGen.size() &&
                m_fast->geoUnloadedCargoGen[static_cast<std::size_t>(ki)] == trGen;
            const TilePoint effDest = sameTurnLoadUnload
                ? m_fast->geoUnloadedCargoTile[static_cast<std::size_t>(ki)] : cand.destination;
            const TilePoint originTile = (ki >= 0 && ki < static_cast<int>(m_local.units.size()))
                ? m_local.units[static_cast<std::size_t>(ki)].tile : cand.origin;
            const bool crossBarrierSameTurnUnload = sameTurnLoadUnload &&
                originTile != INVALID_TILE && effDest != INVALID_TILE &&
                tilePathDistance(ki, originTile, effDest, false) >= UNIFIED_UNREACHABLE_COST;
            if (isTransportLoadBundle(cand.source.bundle) && !sameTurnLoadUnload)
                continue;

            int d = UNIFIED_UNREACHABLE_COST;
            if (member.stockRow != NO_STOCK_ROW && !m_static->unownedProperties.empty())
            {
                const int footPropState = unownedPropertyPathDistance(ki, effDest);
                if (!cand.capture.has_value() && footPropState >= UNIFIED_UNREACHABLE_COST &&
                    m_static->hasOwnFriendlyTransport)
                {
                    d = transportObjectivePathDistance(ki, effDest);
                }
                if (d >= UNIFIED_UNREACHABLE_COST)
                {
                    cappers.push_back({ki, effDest, actorMove, obsId, true, cand.capture.has_value(),
                                       sameTurnLoadUnload, crossBarrierSameTurnUnload});
                    continue;
                }
                progress -= static_cast<std::int64_t>(d);
                if (sameTurnLoadUnload)
                    progress += (crossBarrierSameTurnUnload && d < unreachableGeoCap) ? unreachableGeoCap : -1;
                continue;
            }

            const bool isPureTransport = ki >= 0 && ki < static_cast<int>(m_local.units.size()) &&
                m_local.units[static_cast<std::size_t>(ki)].transportCapacity &&
                m_local.units[static_cast<std::size_t>(ki)].loadingPlace > 0 &&
                !unitHasNativeWeapon(ki);
            const auto targets = enemyPositionsFor(ki);
            if (isPureTransport)
            {
                const auto & trPawn = m_local.units[static_cast<std::size_t>(ki)];
                const bool isUnloading = m_fast && trGen != 0 &&
                    static_cast<std::size_t>(ki) < m_fast->geoUnloadGen.size() &&
                    m_fast->geoUnloadGen[static_cast<std::size_t>(ki)] == trGen;
                const bool isLoading = m_fast && trGen != 0 &&
                    static_cast<std::size_t>(ki) < m_fast->geoLoadGen.size() &&
                    m_fast->geoLoadGen[static_cast<std::size_t>(ki)] == trGen;
                int unloadedNow = 0;
                if (isUnloading)
                {
                    for (const auto & comp : cand.source.bundle.components)
                    {
                        if (comp.kind == ComponentKind::Service &&
                            comp.service.serviceKind == ServiceActionKind::Unload)
                            ++unloadedNow;
                    }
                }
                int loadedNow = 0;
                if (isLoading)
                {
                    for (const auto & other : m_problem.actors())
                    {
                        const int oSlot = other.canonicalSlot;
                        if (oSlot < 0 || oSlot >= static_cast<int>(choices.size()))
                            continue;
                        const int oOpt = choices[static_cast<std::size_t>(oSlot)];
                        if (oOpt < 0 || oOpt >= static_cast<int>(other.candidates.size()))
                            continue;
                        for (const auto & comp : other.candidates[static_cast<std::size_t>(oOpt)].source.bundle.components)
                        {
                            if (comp.kind == ComponentKind::Service &&
                                comp.service.serviceKind == ServiceActionKind::Load &&
                                comp.service.partnerUnitId == ki)
                                ++loadedNow;
                        }
                    }
                }
                const bool loadedAfter = (trPawn.loadedUnitCount + loadedNow - unloadedNow) > 0;
                d = transportObjectivePathDistance(ki, effDest, loadedAfter, loadedAfter);
            }
            else
            {
                d = !targets.empty()
                    ? enemyPathDistance(ki, effDest)
                    : combatObjectivePathDistance(ki, effDest);
                if (anyKilled && !targets.empty() && d == 0)
                {
                    const auto [minR, maxR] = unitAttackRange(ki);
                    int liveMin = UNIFIED_UNREACHABLE_COST;
                    for (const auto & [eKi, eTile] : m_static->enemyUnits)
                    {
                        if (eKi >= 0 && static_cast<std::size_t>(eKi) < killed.size() &&
                            killed[static_cast<std::size_t>(eKi)] != 0)
                            continue;
                        if ((m_local.weapon || m_local.weaponSlots) && maxWeaponBaseDamage(ki, eKi, minR) <= 0.0)
                            continue;
                        liveMin = std::min(liveMin, unitAttackRingTurnSteppedState(ki, effDest, eTile, actorMove, minR, maxR));
                    }
                    if (liveMin < UNIFIED_UNREACHABLE_COST)
                        d = liveMin;
                }
                if (d >= UNIFIED_UNREACHABLE_COST && !m_static->friendlyTransports.empty())
                    d = transportObjectivePathDistance(ki, effDest);
                if (d >= UNIFIED_UNREACHABLE_COST)
                {
                    int escortBest = UNIFIED_UNREACHABLE_COST;
                    for (const auto & trP : m_local.units)
                    {
                        if (!trP.present || trP.enemy || !trP.transportCapacity || trP.loadingPlace <= 0 ||
                            trP.tile == INVALID_TILE)
                            continue;
                        escortBest = std::min(
                            escortBest, unitTurnSteppedState(ki, effDest, trP.tile, actorMove, false));
                    }
                    d = escortBest;
                }
            }
            const std::int64_t geoDist = d < UNIFIED_UNREACHABLE_COST
                ? static_cast<std::int64_t>(d) : unreachableGeoCap;
            progress -= geoDist;
            if (sameTurnLoadUnload)
                progress += (crossBarrierSameTurnUnload && geoDist < unreachableGeoCap) ? unreachableGeoCap : -1;
        }

        const std::size_t ownCapperCount = cappers.size();
        if (!m_static->unownedProperties.empty() && ownCapperCount > 0)
        {
            if (cappers.size() == 1)
            {
                const int d = unownedPropertyPathDistance(cappers[0].ki, cappers[0].dest);
                const std::int64_t geoDist = d < UNIFIED_UNREACHABLE_COST
                    ? static_cast<std::int64_t>(d) : unreachableGeoCap;
                progress -= geoDist;
                if (cappers[0].sameTurnUnload)
                {
                    progress += (cappers[0].crossBarrierUnload && d < UNIFIED_UNREACHABLE_COST)
                        ? unreachableGeoCap : -1;
                }
            }
            else if (m_fast && m_fast->hasLastGeoCappers && cappers == m_fast->lastGeoCappers)
            {
                progress += m_fast->lastGeoCapperProgress;
            }
            else
            {
                std::vector<GeoCapPropPair> localPairs;
                auto & pairs = m_fast ? m_fast->geoPairsScratch : localPairs;
                pairs.clear();
                pairs.reserve(cappers.size() * m_static->unownedProperties.size());
                for (std::size_t ci = 0; ci < cappers.size(); ++ci)
                {
                    const auto & cap = cappers[ci];
                    for (std::size_t pi = 0; pi < m_static->unownedProperties.size(); ++pi)
                    {
                        const int state = unitTurnSteppedState(cap.ki, cap.dest, m_static->unownedProperties[pi], cap.move, false);
                        if (state >= UNIFIED_UNREACHABLE_COST)
                            continue;
                        int round = 0;
                        if (state == 0 && cap.capturingNow)
                            round = 0;
                        else
                        {
                            const int rawRounds = TeamValueDetail::turnSteppedTurns(state, cap.move);
                            round = cap.own
                                ? rawRounds
                                : ((cap.ownerId > obsId) ? std::max(0, rawRounds - 1) : rawRounds);
                        }
                        pairs.push_back({round, cap.ownerId, state, ci, pi});
                    }
                }
                std::stable_sort(pairs.begin(), pairs.end(), [](const GeoCapPropPair & a, const GeoCapPropPair & b) {
                    return std::tuple{a.arriveRound, a.turnSlot, a.dist, a.ci, a.pi} <
                        std::tuple{b.arriveRound, b.turnSlot, b.dist, b.ci, b.pi};
                });
                std::vector<std::uint8_t> localCapAssigned;
                std::vector<std::uint8_t> localPropAssigned;
                auto & capAssigned = m_fast ? m_fast->geoCapAssigned : localCapAssigned;
                auto & propAssigned = m_fast ? m_fast->geoPropAssigned : localPropAssigned;
                capAssigned.assign(cappers.size(), 0);
                propAssigned.assign(m_static->unownedProperties.size(), 0);
                std::int64_t capperDelta = 0;
                for (const auto & pr : pairs)
                {
                    if (capAssigned[pr.ci] != 0 || propAssigned[pr.pi] != 0)
                        continue;
                    capAssigned[pr.ci] = 1;
                    propAssigned[pr.pi] = 1;
                    if (cappers[pr.ci].own)
                        capperDelta -= static_cast<std::int64_t>(pr.dist);
                }
                for (std::size_t ci = 0; ci < ownCapperCount; ++ci)
                {
                    if (capAssigned[ci] == 0)
                    {
                        const int d = unownedPropertyPathDistance(cappers[ci].ki, cappers[ci].dest);
                        const std::int64_t geoDist = d < UNIFIED_UNREACHABLE_COST
                            ? static_cast<std::int64_t>(d) : unreachableGeoCap;
                        capperDelta -= geoDist;
                    }
                    if (cappers[ci].sameTurnUnload)
                    {
                        capperDelta += (cappers[ci].crossBarrierUnload && capAssigned[ci] != 0)
                            ? unreachableGeoCap : -1;
                    }
                }
                if (m_fast)
                {
                    m_fast->lastGeoCappers = cappers;
                    m_fast->lastGeoCapperProgress = capperDelta;
                    m_fast->hasLastGeoCappers = true;
                }
                progress += capperDelta;
            }
        }
        return progress;
    }

    std::optional<std::int64_t> UnifiedTeamEvaluator::quoteIndirectScreenProgress(
        std::span<const int> choices, const ReplyPassEvaluation * replay) const
    {
        if (!m_static)
            return 0;
        bool hasIndirectActor = false;
        for (const auto & member : m_problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (slot < 0 || slot >= static_cast<int>(choices.size()))
                continue;
            const int opt = choices[static_cast<std::size_t>(slot)];
            if (opt < 0 || opt >= static_cast<int>(member.candidates.size()))
                continue;
            if (member.stockRow != NO_STOCK_ROW && !m_static->unownedProperties.empty())
                continue;
            const int ki = member.knowledgeUnitIndex;
            const bool isPureTransport = ki >= 0 && ki < static_cast<int>(m_local.units.size()) &&
                m_local.units[static_cast<std::size_t>(ki)].transportCapacity &&
                m_local.units[static_cast<std::size_t>(ki)].loadingPlace > 0 &&
                !unitHasNativeWeapon(ki);
            if (!isPureTransport && unitAttackRange(ki).first > 1 && !enemyPositionsFor(ki).empty())
            {
                hasIndirectActor = true;
                break;
            }
        }
        if (!hasIndirectActor)
            return 0;

        std::vector<std::uint8_t> localKilled;
        auto & killed = m_fast ? m_fast->geoKilledScratch : localKilled;
        bool anyKilled = false;
        populateGeoKilled(choices, replay, killed, anyKilled);
        const std::uint32_t trGen = populateGeoTransportGen(choices);
        const auto screenPlacement = screenFootprint(choices, replay);

        std::int64_t progress = 0;
        for (const auto & member : m_problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (slot < 0 || slot >= static_cast<int>(choices.size()))
                continue;
            const int opt = choices[static_cast<std::size_t>(slot)];
            if (opt < 0 || opt >= static_cast<int>(member.candidates.size()))
                continue;
            if (member.stockRow != NO_STOCK_ROW && !m_static->unownedProperties.empty())
                continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
            const int ki = member.knowledgeUnitIndex;
            const bool sameTurnLoadUnload = isTransportLoadBundle(cand.source.bundle) &&
                m_fast && trGen != 0 && ki >= 0 &&
                static_cast<std::size_t>(ki) < m_fast->geoUnloadedCargoGen.size() &&
                m_fast->geoUnloadedCargoGen[static_cast<std::size_t>(ki)] == trGen;
            if (isTransportLoadBundle(cand.source.bundle) && !sameTurnLoadUnload)
                continue;
            const bool isPureTransport = ki >= 0 && ki < static_cast<int>(m_local.units.size()) &&
                m_local.units[static_cast<std::size_t>(ki)].transportCapacity &&
                m_local.units[static_cast<std::size_t>(ki)].loadingPlace > 0 &&
                !unitHasNativeWeapon(ki);
            if (isPureTransport || unitAttackRange(ki).first <= 1 || enemyPositionsFor(ki).empty())
                continue;
            const TilePoint effDest = sameTurnLoadUnload
                ? m_fast->geoUnloadedCargoTile[static_cast<std::size_t>(ki)] : cand.destination;
            const auto screen = indirectScreenContactCountWithKilled(
                ki, effDest, screenPlacement, killed, anyKilled);
            if (!screen)
                return std::nullopt;
            progress += *screen;
        }
        return progress;
    }

    void UnifiedTeamEvaluator::computeBreakableProfiles(StaticCache & cache, bool forEnemy)
    {
        auto & profilesOut = forEnemy ? cache.breakableProfilesEnemy : cache.breakableProfilesFriendly;
        auto & valTilesOut = forEnemy ? cache.valuableBreakablesEnemy : cache.valuableBreakablesFriendly;
        profilesOut.clear();
        valTilesOut.clear();
        if (m_local.breakableTerrains.empty() || m_local.width <= 0 || m_local.height <= 0 || m_local.grids.empty())
            return;
        const int horizon = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        const int capPts = m_stockField.capturePointsToCapture() > 0
            ? m_stockField.capturePointsToCapture() : UNIFIED_PROD_DEFAULT_CAP_POINTS;
        const int width = m_local.width;
        const auto distAt = [width](const std::vector<std::int32_t> & d, TilePoint p) -> int {
            if (p.x < 0 || p.y < 0 || p.x >= width)
                return std::numeric_limits<std::int32_t>::max();
            const std::size_t idx = static_cast<std::size_t>(p.y) * static_cast<std::size_t>(width) +
                static_cast<std::size_t>(p.x);
            return idx < d.size() ? d[idx] : std::numeric_limits<std::int32_t>::max();
        };

        struct CapperCap
        {
            int gridId{-1};
            TilePoint origin{INVALID_TILE};
            int move{1};
            int capTurns{1};
        };
        struct AttackerCap
        {
            int ki{NO_UNIT};
            int gridId{-1};
            TilePoint origin{INVALID_TILE};
            int move{1};
            int minR{1};
            int maxR{1};
            ProductionUnitTemplate tmpl{};
            double hp{UNIFIED_HP_STEPS_DOUBLE};
        };
        std::vector<CapperCap> cappers;
        std::vector<AttackerCap> attackers;
        const bool hasWeaponModel = static_cast<bool>(m_local.weapon || m_local.weaponSlots);
        const bool hasEnvWeaponModel = static_cast<bool>(m_local.envWeapon || m_prewarmed);
        for (int ki = 0; ki < static_cast<int>(m_local.units.size()); ++ki)
        {
            const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
            if (!pawn.present || (pawn.enemy != forEnemy) || pawn.tile == INVALID_TILE)
                continue;
            const int gridId = pawnTravelGrid(pawn);
            if (gridId < 0 || gridId >= static_cast<int>(m_local.grids.size()))
                continue;
            const int move = std::max(1, pawn.movement);
            if (pawn.capper)
            {
                const int capRate = ki < static_cast<int>(m_knowledge.units().size())
                    ? std::max(1, m_knowledge.units()[static_cast<std::size_t>(ki)].captureRate)
                    : UNIT_HP_STEPS;
                cappers.push_back({gridId, pawn.tile, move, std::max(0, (capPts + capRate - 1) / capRate - 1)});
            }
            if (hasWeaponModel || hasEnvWeaponModel)
            {
                const auto [minR, maxR] = unitAttackRange(ki);
                const double hp = pawn.realHp >= 0.0 ? pawn.realHp
                    : (ki < static_cast<int>(m_knowledge.units().size())
                           ? static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(ki)].hpRounded)
                           : UNIFIED_HP_STEPS_DOUBLE);
                if (hp <= 0.0)
                    continue;
                ProductionUnitTemplate tmpl;
                tmpl.cost = pawn.replacementCost;
                tmpl.canMoveAndFire = unitCanMoveAndFire(ki);
                tmpl.canCounterOnRangeAttacks = unitCanCounterOnRangeAttacks(ki);
                tmpl.minRange = minR;
                tmpl.maxRange = maxR;
                attackers.push_back({ki, gridId, pawn.tile, move, minR, maxR, tmpl, hp});
            }
        }

        struct TargetPropInfo
        {
            TilePoint tile{INVALID_TILE};
            PropertyIncome income{};
            OwnerSign ownerBefore{OwnerSign::Neutral};
        };
        std::vector<TargetPropInfo> propInfos;
        const OwnerSign targetSign = forEnemy ? OwnerSign::Enemy : OwnerSign::Ours;
        for (const auto & prop : m_properties)
        {
            const Relation rel = m_knowledge.relation(prop.ownerId);
            const bool isTarget = forEnemy
                ? (prop.capturable && (prop.ownerId == NO_OWNER || rel == Relation::Own || rel == Relation::Allied))
                : (prop.capturable && (prop.ownerId == NO_OWNER ||
                    (m_knowledge.observerId() == NO_OWNER ? true : rel == Relation::Enemy)));
            if (!isTarget)
                continue;
            PropertyIncome inc = captureIncome(prop);
            OwnerSign ownerBefore = OwnerSign::Neutral;
            if (prop.ownerId != NO_OWNER)
                ownerBefore = forEnemy ? OwnerSign::Ours : OwnerSign::Enemy;
            if (const int colSlot = m_stockField.columnSlotAt({prop.x, prop.y}); colSlot != NO_STOCK_COLUMN)
            {
                if (!forEnemy && m_stockField.enemyOptimum() > 0)
                {
                    const auto col = mirroredColumn(m_stockField.enemyColumn(colSlot));
                    inc = col.income;
                    ownerBefore = col.ownerBefore;
                }
                else if (forEnemy && m_stockField.ourOptimum() > 0)
                {
                    const auto & col = m_stockField.ourColumn(colSlot);
                    inc = col.income;
                    ownerBefore = col.ownerBefore;
                }
            }
            propInfos.push_back({{prop.x, prop.y}, inc, ownerBefore});
        }
        if (m_properties.empty())
        {
            for (const TilePoint p : cache.unownedProperties)
                propInfos.push_back({p, PropertyIncome{}, OwnerSign::Neutral});
        }

        const auto terrainShotDamage = [](double raw) {
            return std::isfinite(raw) && raw <= std::numeric_limits<std::int32_t>::max()
                ? static_cast<std::int32_t>(engineShotDamage(raw)) : 0;
        };
        std::vector<std::pair<int, std::int32_t>> maxDmgByTarget;
        if (!forEnemy)
        {
            for (const auto & member : m_problem.actors())
            {
                for (const auto & cand : member.candidates)
                {
                    if (!cand.plannable || !isTerrainTargetId(cand.targetUnitId))
                        continue;
                    if (const auto * comp = singleComponentOf(cand.source.bundle);
                        comp != nullptr && comp->kind == ComponentKind::Fire)
                    {
                        const auto damage = terrainShotDamage(comp->fire.isolated.damage);
                        bool updated = false;
                        for (auto & entry : maxDmgByTarget)
                        {
                            if (entry.first == cand.targetUnitId)
                            {
                                entry.second = std::max(entry.second, damage);
                                updated = true;
                                break;
                            }
                        }
                        if (!updated)
                            maxDmgByTarget.emplace_back(cand.targetUnitId, damage);
                    }
                }
            }
        }

        const auto & oppUnits = forEnemy ? cache.friendlyUnits : cache.enemyUnits;
        for (const auto & bt : m_local.breakableTerrains)
        {
            pumpUiEventsIfDue();
            const int targetId = encodeTerrainTargetId(bt.tile);
            BreakableProfile prof;
            prof.targetId = targetId;
            prof.tile = bt.tile;
            std::int32_t maxActorSingle = 0;
            for (const auto & entry : maxDmgByTarget)
            {
                if (entry.first == targetId)
                {
                    maxActorSingle = entry.second;
                    break;
                }
            }
            std::int32_t maxReachZero = 0;
            std::int32_t maxReachAny = 0;
            if (m_local.envWeapon || m_prewarmed)
            {
                for (const auto & att : attackers)
                {
                    const std::int32_t shotDmg = terrainShotDamage(queryEnvWeaponDamage(att.ki, bt.tile));
                    if (shotDmg <= 0)
                        continue;
                    const int reachTurns = gridAttackRingTurnSteppedTurns(
                        att.gridId, att.origin, bt.tile, att.move, att.minR, att.maxR);
                    if (reachTurns >= UNIFIED_UNREACHABLE_COST)
                        continue;
                    const int firstShotTurns = (reachTurns > 0 && att.tmpl.canMoveAndFire)
                        ? (reachTurns - 1)
                        : reachTurns;
                    prof.breachAttackers.push_back({firstShotTurns, shotDmg});
                    maxReachAny = std::max(maxReachAny, shotDmg);
                    if (firstShotTurns == 0)
                        maxReachZero = std::max(maxReachZero, shotDmg);
                }
            }
            if (prof.breachAttackers.empty() && maxActorSingle > 0)
            {
                prof.breachAttackers.push_back({0, maxActorSingle});
                maxReachZero = maxActorSingle;
                maxReachAny = maxActorSingle;
            }
            prof.maxSingleTurnDamage = maxReachZero > 0 ? maxReachZero : maxReachAny;
            prof.surplusByBreachDelay.assign(static_cast<std::size_t>(horizon) + 2, 0);

            std::vector<std::optional<MobilityCostGrid>> openGrids(m_local.grids.size());
            const auto getOpenGrid = [&](int gridId) -> const MobilityCostGrid & {
                auto & slot = openGrids[static_cast<std::size_t>(gridId)];
                if (!slot.has_value())
                {
                    MobilityCostGrid g = m_local.grids[static_cast<std::size_t>(gridId)];
                    for (const TilePoint o : bt.openedTiles)
                        if (g.onGrid(o.x, o.y))
                            g.setTileCost(o.x, o.y, 1);
                    slot = std::move(g);
                }
                return *slot;
            };

            for (const auto & pInfo : propInfos)
            {
                int closedBestTurns = horizon + 1;
                int openBestTurns = horizon + 1;
                struct OpenCapKey
                {
                    int g{0};
                    int mv{0};
                    std::vector<std::int32_t> field;
                };
                std::vector<OpenCapKey> openCache;
                for (const auto & cap : cappers)
                {
                    const int closedT = gridTurnSteppedTurns(cap.gridId, cap.origin, pInfo.tile, cap.move, false);
                    if (closedT < UNIFIED_UNREACHABLE_COST)
                        closedBestTurns = std::min(closedBestTurns, closedT + cap.capTurns);
                    std::vector<std::int32_t> * oField = nullptr;
                    for (auto & oc : openCache)
                    {
                        if (oc.g == cap.gridId && oc.mv == cap.move)
                        {
                            oField = &oc.field;
                            break;
                        }
                    }
                    if (oField == nullptr)
                    {
                        const int origMin = gridMinStepCost(cap.gridId);
                        const int origMax = gridMaxFiniteCost(cap.gridId);
                        openCache.push_back({cap.gridId, cap.move,
                                             buildReverseTurnSteppedTurnsOnGrid(
                                                 getOpenGrid(cap.gridId),
                                                 std::span<const TilePoint>(&pInfo.tile, 1),
                                                 cap.move, 0, 0, origMin >= 1 ? 1 : -1,
                                                 origMax >= 1 ? std::max(1, origMax) : -1)});
                        oField = &openCache.back().field;
                    }
                    const int od = distAt(*oField, cap.origin);
                    if (od < std::numeric_limits<std::int32_t>::max())
                        openBestTurns = std::min(openBestTurns, od + cap.capTurns);
                }
                if (openBestTurns < closedBestTurns)
                {
                    const auto signedSwing = [&](int remaining) {
                        const MilliFunds raw = incomeSwing(pInfo.income, remaining, pInfo.ownerBefore, targetSign);
                        return forEnemy ? -raw : raw;
                    };
                    const MilliFunds closedGain = closedBestTurns < horizon
                        ? scalePaybackToRelevanceHorizon(signedSwing(horizon - closedBestTurns), horizon)
                        : 0;
                    for (int d = 0; d < horizon; ++d)
                    {
                        const int turnsAtD = d + openBestTurns;
                        if (turnsAtD < closedBestTurns && turnsAtD < horizon)
                        {
                            const MilliFunds openGain =
                                scalePaybackToRelevanceHorizon(signedSwing(horizon - turnsAtD), horizon);
                            if (openGain > closedGain)
                                checkedAdd(
                                    prof.surplusByBreachDelay[static_cast<std::size_t>(d)], openGain - closedGain);
                        }
                    }
                }
            }

            if (hasWeaponModel)
            {
                for (const auto & [eKi, eTile] : oppUnits)
            {
                const auto & ep = m_local.units[static_cast<std::size_t>(eKi)];
                if (ep.replacementCost <= 0)
                    continue;
                const double eHp = ep.realHp >= 0.0 ? ep.realHp
                    : (eKi < static_cast<int>(m_knowledge.units().size())
                           ? static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(eKi)].hpRounded)
                           : UNIFIED_HP_STEPS_DOUBLE);
                const MilliFunds liveCap = static_cast<MilliFunds>(
                    std::llround((static_cast<double>(ep.replacementCost) * eHp) / UNIFIED_PROD_FULL_HP));
                if (liveCap <= 0)
                    continue;
                const auto [eMinR, eMaxR] = unitAttackRange(eKi);
                ProductionEnemyUnit eu;
                eu.replacementCost = ep.replacementCost;
                eu.hp = eHp;
                eu.canMoveAndFire = unitCanMoveAndFire(eKi);
                eu.canCounterOnRangeAttacks = unitCanCounterOnRangeAttacks(eKi);
                eu.minRange = eMinR;
                eu.maxRange = eMaxR;

                int closedEnemyTurns = horizon + 1;
                struct OpenAttackerTrade
                {
                    int openTurns{0};
                    MilliFunds netTrade{0};
                };
                std::vector<OpenAttackerTrade> unlockedTrades;
                struct OpenFieldKey
                {
                    int g{0};
                    int minR{1};
                    int maxR{1};
                    int mv{1};
                    std::vector<std::int32_t> field;
                };
                std::vector<OpenFieldKey> openFieldCache;
                for (const auto & att : attackers)
                {
                    const double baseDmg = maxWeaponBaseDamage(att.ki, eKi, att.minR);
                    if (baseDmg <= 0.0)
                        continue;
                    const double scaledDmg = baseDmg * (att.hp / UNIFIED_PROD_FULL_HP);
                    const double retDmg = unitCanCounterAtDistance(eKi, att.minR)
                        ? std::max(0.0, maxWeaponBaseDamage(eKi, att.ki, att.minR)) : 0.0;
                    const MilliFunds netTrade = static_cast<MilliFunds>(std::llround(
                        UnifiedProductionModel::firstStrikeNetTrade(att.tmpl, eu, scaledDmg, retDmg)));
                    if (netTrade <= 0)
                        continue;
                    const int closedT = gridAttackRingTurnSteppedTurns(
                        att.gridId, att.origin, eTile, att.move, att.minR, att.maxR);
                    if (closedT < UNIFIED_UNREACHABLE_COST)
                        closedEnemyTurns = std::min(closedEnemyTurns, closedT);
                    std::vector<std::int32_t> * openField = nullptr;
                    for (auto & entry : openFieldCache)
                    {
                        if (entry.g == att.gridId && entry.minR == att.minR &&
                            entry.maxR == att.maxR && entry.mv == att.move)
                        {
                            openField = &entry.field;
                            break;
                        }
                    }
                    if (openField == nullptr)
                    {
                        const int origMin = gridMinStepCost(att.gridId);
                        const int origMax = gridMaxFiniteCost(att.gridId);
                        const int optMin = origMin >= 1 ? 1 : -1;
                        const int optMax = origMax >= 1 ? std::max(1, origMax) : -1;
                        openFieldCache.push_back({
                            att.gridId, att.minR, att.maxR, att.move,
                            buildReverseTurnSteppedTurnsOnGrid(
                                getOpenGrid(att.gridId), std::span<const TilePoint>(&eTile, 1),
                                att.move, att.minR, att.maxR, optMin, optMax)});
                        openField = &openFieldCache.back().field;
                    }
                    const int od = distAt(*openField, att.origin);
                    if (od < std::numeric_limits<std::int32_t>::max())
                        unlockedTrades.push_back({od, netTrade});
                }
                if (!unlockedTrades.empty())
                {
                    for (int d = 0; d < horizon; ++d)
                    {
                        MilliFunds tradeSum = 0;
                        for (const auto & t : unlockedTrades)
                        {
                            const int arrival = d + t.openTurns;
                            if (arrival < closedEnemyTurns && arrival < horizon)
                                checkedAdd(tradeSum, t.netTrade);
                        }
                        if (tradeSum > 0)
                            checkedAdd(
                                prof.surplusByBreachDelay[static_cast<std::size_t>(d)], std::min(liveCap, tradeSum));
                    }
                }
            }
            }

            if (!forEnemy && bt.directWeaponStake > 0)
            {
                for (int d = 0; d < horizon; ++d)
                {
                    const MilliFunds timedWeaponStake =
                        (bt.directWeaponStake * (horizon - d)) / std::max(1, horizon);
                    checkedAdd(
                        prof.surplusByBreachDelay[static_cast<std::size_t>(d)], timedWeaponStake);
                }
            }
            if (!prof.surplusByBreachDelay.empty() && prof.surplusByBreachDelay.front() > 0 && bt.hpSteps > 0)
                valTilesOut.push_back(bt.tile);
            if (bt.hpSteps > 0)
                profilesOut.push_back(std::move(prof));
        }
        std::stable_sort(profilesOut.begin(), profilesOut.end(), [](const BreakableProfile & a, const BreakableProfile & b) {
            return a.targetId < b.targetId;
        });
    }

    const UnifiedTeamEvaluator::BreakableProfile * UnifiedTeamEvaluator::findBreakableProfile(
        const std::vector<BreakableProfile> & list, int targetId)
    {
        const auto it = std::lower_bound(
            list.begin(), list.end(), targetId,
            [](const BreakableProfile & p, int id) { return p.targetId < id; });
        if (it == list.end() || it->targetId != targetId ||
            it->surplusByBreachDelay.empty() || it->surplusByBreachDelay.front() <= 0)
            return nullptr;
        return &(*it);
    }

    MilliFunds UnifiedTeamEvaluator::sampleBreakableSurplus(
        const BreakableProfile * prof, std::int64_t hp)
    {
        if (prof == nullptr)
            return 0;
        if (hp <= 0)
            return prof->surplusByBreachDelay.front();
        std::size_t bestDelay = prof->surplusByBreachDelay.size() - 1;
        for (const auto & att : prof->breachAttackers)
        {
            if (att.shotDamage <= 0)
                continue;
            const std::size_t delay = static_cast<std::size_t>(att.firstShotTurns) + 1 +
                static_cast<std::size_t>((hp - 1) / att.shotDamage);
            bestDelay = std::min(bestDelay, delay);
        }
        if (prof->breachAttackers.empty() && prof->maxSingleTurnDamage > 0)
        {
            const std::size_t delay = static_cast<std::size_t>(1 + (hp - 1) / prof->maxSingleTurnDamage);
            bestDelay = std::min(bestDelay, delay);
        }
        return prof->surplusByBreachDelay[bestDelay];
    }

    MilliFunds UnifiedTeamEvaluator::computeBreakableTerrainValue(const ReplyPassEvaluation & eval) const
    {
        if (!m_static)
            return 0;
        const bool anyActiveHazard = m_static->hasActiveBreakableHazard;
        if (m_static->breakableProfilesFriendly.empty() && m_static->breakableProfilesEnemy.empty() && !anyActiveHazard)
            return 0;
        struct TerrainDamage
        {
            int targetId;
            std::int64_t startHp;
            std::int64_t remainingHp;
        };
        std::vector<TerrainDamage> dealtByTarget;
        for (const auto & actor : eval.actors)
        {
            if (!isTerrainTargetId(actor.ownShot.target))
                continue;
            const auto before = std::llround(actor.ownShot.targetBefore * TERRAIN_HP_PER_STEP);
            const auto after = std::llround(actor.ownShot.targetAfter * TERRAIN_HP_PER_STEP);
            if (before <= after)
                continue;
            const auto existing = std::ranges::find(dealtByTarget, actor.ownShot.target, &TerrainDamage::targetId);
            if (existing == dealtByTarget.end())
                dealtByTarget.push_back({actor.ownShot.target, before, after});
            else
                existing->remainingHp = after;
        }
        if (dealtByTarget.empty() && !anyActiveHazard)
            return 0;
        MilliFunds total = 0;
        for (const auto & [targetId, startHp, remainingHp] : dealtByTarget)
        {
            const BreakableProfile * profFriendly = findBreakableProfile(m_static->breakableProfilesFriendly, targetId);
            const BreakableProfile * profEnemy = findBreakableProfile(m_static->breakableProfilesEnemy, targetId);
            const MilliFunds dOurs =
                sampleBreakableSurplus(profFriendly, remainingHp) - sampleBreakableSurplus(profFriendly, startHp);
            const MilliFunds dOpps =
                sampleBreakableSurplus(profEnemy, remainingHp) - sampleBreakableSurplus(profEnemy, startHp);
            checkedAdd(total, dOurs - dOpps);
        }
        if (anyActiveHazard)
        {
            const auto tileInAnyHazard = [&](TilePoint dst) -> bool {
                if (m_static->hazardCellAny.empty() || m_local.width <= 0 || m_local.height <= 0)
                    return true;
                if (dst.x < 0 || dst.x >= m_local.width || dst.y < 0 || dst.y >= m_local.height)
                    return false;
                return m_static->hazardCellAny[static_cast<std::size_t>(dst.y) * static_cast<std::size_t>(m_local.width) +
                                               static_cast<std::size_t>(dst.x)] != 0;
            };
            const bool hasState = m_fast && m_fast->postReplyState.sourceEval == &eval;
            std::vector<std::tuple<TilePoint, MilliFunds, std::int32_t>> survivingFriendlies;
            survivingFriendlies.reserve(eval.actors.size());
            std::vector<std::uint8_t> seenActor(m_local.units.size(), 0);
            for (const auto & actor : eval.actors)
            {
                const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const int ki = member.knowledgeUnitIndex;
                if (ki >= 0 && ki < static_cast<int>(seenActor.size()))
                    seenActor[static_cast<std::size_t>(ki)] = 1;
                if (actor.stepsAfterReply <= 0)
                    continue;
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                if (isTransportLoadBundle(cand.source.bundle))
                    continue;
                const TilePoint dst = cand.destination;
                if (!tileInAnyHazard(dst))
                    continue;
                const MilliFunds cost = (ki >= 0 && ki < static_cast<int>(m_local.units.size()))
                    ? m_local.units[static_cast<std::size_t>(ki)].replacementCost : 0;
                if (cost > 0)
                    survivingFriendlies.emplace_back(dst, cost, actor.stepsAfterReply);
            }
            for (int ki = 0; ki < static_cast<int>(m_local.units.size()); ++ki)
            {
                if (seenActor[static_cast<std::size_t>(ki)] != 0)
                    continue;
                const auto & p = m_local.units[static_cast<std::size_t>(ki)];
                if (!p.present || p.enemy || p.replacementCost <= 0 || p.tile == INVALID_TILE)
                    continue;
                if (!tileInAnyHazard(p.tile))
                    continue;
                int steps = ki < static_cast<int>(m_knowledge.units().size())
                    ? m_knowledge.units()[static_cast<std::size_t>(ki)].hpRounded : UNIT_HP_STEPS;
                if (hasState && static_cast<std::size_t>(ki) < m_fast->postReplyState.hpAfterReply.size())
                    steps = ceilHpSteps(m_fast->postReplyState.hpAfterReply[static_cast<std::size_t>(ki)]);
                else if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                    steps = ceilHpSteps(it->second);
                if (steps > 0)
                    survivingFriendlies.emplace_back(p.tile, p.replacementCost, steps);
            }
            if (!survivingFriendlies.empty())
            {
                for (const auto & bt : m_local.breakableTerrains)
                {
                    if (!bt.hazardActiveE0 || bt.hazardDamageSteps <= 0 || bt.hazardTiles.empty())
                        continue;
                    if (bt.hpSteps > 0)
                    {
                        const int tid = encodeTerrainTargetId(bt.tile);
                        const auto damage = std::ranges::find(dealtByTarget, tid, &TerrainDamage::targetId);
                        if (damage != dealtByTarget.end() && damage->remainingHp <= 0)
                            continue;
                    }
                    MilliFunds singleWorst = 0;
                    MilliFunds aoeSum = 0;
                    for (const auto & [dst, cost, steps] : survivingFriendlies)
                    {
                        if (std::ranges::find(bt.hazardTiles, dst) == bt.hazardTiles.end())
                            continue;
                        const std::int32_t maxDmgSteps = m_local.specialDestruction
                            ? steps : std::max<std::int32_t>(0, steps - 1);
                        const std::int32_t dealtSteps = std::min(bt.hazardDamageSteps, maxDmgSteps);
                        const MilliFunds dmgVal = dealtSteps > 0 ? bookDamage(cost, dealtSteps) : 0;
                        if (bt.hazardSingleTarget)
                            singleWorst = std::max(singleWorst, dmgVal);
                        else
                            checkedAdd(aoeSum, dmgVal);
                    }
                    const MilliFunds hazardLoss = bt.hazardSingleTarget ? singleWorst : aoeSum;
                    if (hazardLoss > 0)
                        checkedSubtract(total, hazardLoss);
                }
            }
        }
        return total;
    }

    void UnifiedTeamEvaluator::buildPathDistances(StaticCache & cache)
    {
        if (m_local.width <= 0 || m_local.height <= 0)
            return;
        const std::size_t gridCount = m_local.grids.size();
        cache.unownedPropPathDistByGrid.assign(gridCount, {});
        cache.enemyPropPathDistByGrid.assign(gridCount, {});
        cache.openPropPathDistByGrid.assign(gridCount, {});
        cache.unownedFactoryPathDistByGrid.assign(gridCount, {});
        cache.repairDistIdxByKi.assign(m_unitCount, -1);
        cache.repairMaskIdxByKi.assign(m_unitCount, -1);
        cache.targetableEnemiesByKi.assign(m_unitCount, {});
        cache.assignedEnemyTargetsByKi.assign(m_unitCount, {});
        cache.alternateFrontAnchorsByKi.assign(m_unitCount, {});
        cache.enemyPathSetIdxByKi.assign(m_unitCount, -1);

        std::vector<PendingGridDistJob> pendingGridJobs;

        // Pre-size target vectors so parallel flush writes directly to stable memory.
        std::vector<std::uint8_t> seenUnownedPropGrid(gridCount, 0);
        std::vector<std::uint8_t> seenOpenPropGrid(gridCount, 0);
        std::vector<std::uint8_t> seenUnownedFacGrid(gridCount, 0);
        std::vector<std::uint8_t> seenEnemyPropGrid(gridCount, 0);
        std::vector<FriendlyCombatRouter> combatRouters;
        const bool hasWeaponModel = static_cast<bool>(m_local.weapon || m_local.weaponSlots);

        struct RepairDistKeyRef
        {
            int gridId{0};
            std::vector<std::uint8_t> siteMask;
            std::int32_t cacheIdx{-1};
        };
        std::vector<RepairDistKeyRef> repairKeys;

        const auto findOrCreateEnemySetIdx = [&](int effGrid, int minR, int maxR,
                                                 const std::vector<int> & targetIds) -> std::int32_t {
            for (std::size_t i = 0; i < cache.enemyPathTargetSets.size(); ++i)
            {
                const auto & e = cache.enemyPathTargetSets[i];
                if (e.effGrid == effGrid && e.minRange == minR && e.maxRange == maxR &&
                    e.targetEnemyKis == targetIds)
                    return static_cast<std::int32_t>(i);
            }
            cache.enemyPathTargetSets.push_back({effGrid, minR, maxR, targetIds, {}});
            return static_cast<std::int32_t>(cache.enemyPathTargetSets.size() - 1);
        };
        cache.enemyPathTargetSets.reserve(m_unitCount);
        cache.repairDistCache.reserve(gridCount * 2 + 1);

        struct DeferredEnemySetJob
        {
            std::int32_t setIdx{-1};
            int gridId{-1};
            int minR{1};
            int maxR{1};
            bool useOpenGrid{false};
            bool useFallbackEnemyPos{false};
            std::vector<TilePoint> targets;
        };
        std::vector<DeferredEnemySetJob> deferredEnemyJobs;
        std::vector<std::pair<int, std::int32_t>> repairDistPairs;

        for (int ki = 0; ki < static_cast<int>(m_local.units.size()); ++ki)
        {
            const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
            if (!pawn.present || pawn.enemy)
                continue;
            const int gridId = pawnTravelGrid(pawn);
            if (gridId < 0 || gridId >= static_cast<int>(gridCount))
                continue;
            const std::size_t uG = static_cast<std::size_t>(gridId);

            if (!cache.friendlyRepairSites.empty())
            {
                std::vector<std::uint8_t> allowed(cache.friendlyRepairSites.size(), 0);
                bool anyAllowed = false;
                for (std::size_t si = 0; si < cache.friendlyRepairSites.size(); ++si)
                {
                    if (!m_local.canRepairOnTerrain || m_local.canRepairOnTerrain(ki, cache.friendlyRepairSites[si]))
                    {
                        allowed[si] = 1;
                        anyAllowed = true;
                    }
                }
                if (anyAllowed)
                {
                    cache.repairMaskIdxByKi[static_cast<std::size_t>(ki)] =
                        PathsHelper::getOrAddRepairMaskIdx(*this, cache, allowed);
                    std::int32_t distIdx = -1;
                    for (const auto & rk : repairKeys)
                    {
                        if (rk.gridId == gridId && rk.siteMask == allowed)
                        {
                            distIdx = rk.cacheIdx;
                            break;
                        }
                    }
                    if (distIdx < 0)
                    {
                        cache.repairDistCache.push_back({gridId, allowed, {}});
                        distIdx = static_cast<std::int32_t>(cache.repairDistCache.size() - 1);
                        repairKeys.push_back({gridId, allowed, distIdx});
                        repairDistPairs.emplace_back(gridId, distIdx);
                    }
                    cache.repairDistIdxByKi[static_cast<std::size_t>(ki)] = distIdx;
                }
            }
            if (!cache.unownedProperties.empty() && seenUnownedPropGrid[uG] == 0)
            {
                seenUnownedPropGrid[uG] = 1;
                pendingGridJobs.push_back(
                    {&cache.unownedPropPathDistByGrid[uG], gridId, 0, 0, false, {}, cache.unownedProperties});
                if (!cache.valuableBreakablesFriendly.empty() && seenOpenPropGrid[uG] == 0)
                {
                    seenOpenPropGrid[uG] = 1;
                    pendingGridJobs.push_back(
                        {&cache.openPropPathDistByGrid[uG], gridId, 0, 0, true, {}, cache.unownedProperties});
                }
            }
            if (!cache.unownedFactories.empty() && seenUnownedFacGrid[uG] == 0)
            {
                seenUnownedFacGrid[uG] = 1;
                pendingGridJobs.push_back(
                    {&cache.unownedFactoryPathDistByGrid[uG], gridId, 0, 0, false, {}, cache.unownedFactories});
            }
            if (!cache.enemyOwnedProperties.empty() && seenEnemyPropGrid[uG] == 0)
            {
                seenEnemyPropGrid[uG] = 1;
                pendingGridJobs.push_back(
                    {&cache.enemyPropPathDistByGrid[uG], gridId, 0, 0, false, {}, cache.enemyOwnedProperties});
            }

            const bool unitHasWeapons = ki < static_cast<int>(m_knowledge.units().size())
                ? m_knowledge.units()[static_cast<std::size_t>(ki)].hasWeapons
                : hasWeaponModel;
            if (!unitHasWeapons && !pawn.capper && (pawn.supportsUnits || pawn.transportCapacity))
            {
                std::vector<TilePoint> targetTiles;
                std::vector<int> targetIds;
                int supMinR = 0;
                int supMaxR = 0;
                if (pawn.supportsUnits)
                {
                    supMinR = 1;
                    supMaxR = 1;
                    for (int fKi = 0; fKi < static_cast<int>(m_local.units.size()); ++fKi)
                    {
                        if (fKi == ki)
                            continue;
                        const auto & ally = m_local.units[static_cast<std::size_t>(fKi)];
                        if (!ally.present || ally.enemy || ally.tile == INVALID_TILE)
                            continue;
                        if (unitHasNativeWeapon(fKi) && !ally.ammoByWeapon.empty() && ally.ammoByWeapon[0] == 0)
                        {
                            targetTiles.push_back(ally.tile);
                            targetIds.push_back(RESUPPLY_TARGET_TAG_BASE - fKi);
                        }
                    }
                    if (targetTiles.empty())
                    {
                        for (int fKi = 0; fKi < static_cast<int>(m_local.units.size()); ++fKi)
                        {
                            if (fKi == ki)
                                continue;
                            const auto & ally = m_local.units[static_cast<std::size_t>(fKi)];
                            if (!ally.present || ally.enemy || ally.tile == INVALID_TILE || ally.ignoresCollision)
                                continue;
                            if (unitHasNativeWeapon(fKi) && !ally.capper)
                            {
                                targetTiles.push_back(ally.tile);
                                targetIds.push_back(SUPPORT_ESCORT_TAG_BASE - fKi);
                            }
                        }
                    }
                }
                if (targetTiles.empty())
                {
                    supMinR = 0;
                    supMaxR = 0;
                    if (!cache.unownedProperties.empty())
                    {
                        targetTiles = cache.unownedProperties;
                        targetIds.push_back(SUPPORT_PROP_TAG_BASE - gridId);
                    }
                    else if (!cache.enemyOwnedProperties.empty())
                    {
                        targetTiles = cache.enemyOwnedProperties;
                        targetIds.push_back(SUPPORT_PROP_TAG_BASE - gridId);
                    }
                }
                if (!targetTiles.empty())
                {
                    cache.assignedEnemyTargetsByKi[static_cast<std::size_t>(ki)] = targetTiles;
                    const std::int32_t sIdx = findOrCreateEnemySetIdx(gridId, supMinR, supMaxR, targetIds);
                    if (sIdx >= 0)
                    {
                        cache.enemyPathSetIdxByKi[static_cast<std::size_t>(ki)] = sIdx;
                        if (static_cast<std::size_t>(sIdx) >= deferredEnemyJobs.size())
                            deferredEnemyJobs.push_back({sIdx, gridId, supMinR, supMaxR, false, false, std::move(targetTiles)});
                    }
                }
                continue;
            }

            if (cache.enemyPositions.empty() && cache.valuableBreakablesFriendly.empty())
                continue;
            const auto [minR, maxR] = unitAttackRange(ki);
            if (!hasWeaponModel || pawn.capper)
            {
                std::vector<TilePoint> targetTiles;
                std::vector<int> targetIds;
                if (hasWeaponModel)
                {
                    for (const auto & [eKi, eTile] : cache.enemyUnits)
                    {
                        if (maxWeaponBaseDamage(ki, eKi, minR) > 0.0)
                        {
                            targetTiles.push_back(eTile);
                            targetIds.push_back(eKi);
                        }
                    }
                }
                const bool useFallback = targetTiles.empty();
                const std::vector<TilePoint> ownedCopy = targetTiles;
                if (!targetTiles.empty())
                    cache.targetableEnemiesByKi[static_cast<std::size_t>(ki)] = std::move(targetTiles);
                if (!useFallback || !cache.enemyPositions.empty())
                {
                    if (!useFallback)
                        cache.assignedEnemyTargetsByKi[static_cast<std::size_t>(ki)] = ownedCopy;
                    const std::int32_t sIdx = findOrCreateEnemySetIdx(gridId, minR, maxR, targetIds);
                    if (sIdx >= 0)
                    {
                        cache.enemyPathSetIdxByKi[static_cast<std::size_t>(ki)] = sIdx;
                        const bool alreadyAdded = std::ranges::any_of(deferredEnemyJobs, [sIdx](const DeferredEnemySetJob & dj) {
                            return dj.setIdx == sIdx;
                        });
                        if (!alreadyAdded)
                            deferredEnemyJobs.push_back({sIdx, gridId, minR, maxR, false, useFallback, ownedCopy});
                    }
                }
                continue;
            }

            FriendlyCombatRouter router;
            router.ki = ki;
            router.gridId = gridId;
            router.minR = minR;
            router.maxR = maxR;
            router.move = std::max(1, pawn.movement);
            router.hp = pawn.realHp >= 0.0 ? pawn.realHp
                : (ki < static_cast<int>(m_knowledge.units().size())
                       ? static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(ki)].hpRounded)
                       : UNIFIED_HP_STEPS_DOUBLE);
            router.cost = pawn.replacementCost;
            router.origin = pawn.tile;
            router.netTradeVsEnemy.assign(cache.enemyUnits.size(), 0.0);

            std::vector<TilePoint> allDamageableTiles;
            ProductionUnitTemplate fTmpl;
            fTmpl.cost = router.cost;
            fTmpl.canMoveAndFire = unitCanMoveAndFire(ki);
            fTmpl.canCounterOnRangeAttacks = unitCanCounterOnRangeAttacks(ki);
            fTmpl.minRange = minR;
            fTmpl.maxRange = maxR;
            for (std::size_t ei = 0; ei < cache.enemyUnits.size(); ++ei)
            {
                const auto [eKi, eTile] = cache.enemyUnits[ei];
                const double baseDmg = maxWeaponBaseDamage(ki, eKi, minR);
                if (baseDmg <= 0.0)
                    continue;
                allDamageableTiles.push_back(eTile);
                router.damageableEnemyIndices.push_back(ei);
                const auto & ep = m_local.units[static_cast<std::size_t>(eKi)];
                const auto [eMinR, eMaxR] = unitAttackRange(eKi);
                ProductionEnemyUnit eu;
                eu.replacementCost = ep.replacementCost;
                eu.hp = ep.realHp >= 0.0 ? ep.realHp : UNIFIED_HP_STEPS_DOUBLE;
                eu.canMoveAndFire = unitCanMoveAndFire(eKi);
                eu.canCounterOnRangeAttacks = unitCanCounterOnRangeAttacks(eKi);
                eu.minRange = eMinR;
                eu.maxRange = eMaxR;
                const double scaledDmg = baseDmg * (router.hp / UNIFIED_PROD_FULL_HP);
                const double retDmg = unitCanCounterAtDistance(eKi, minR)
                    ? std::max(0.0, maxWeaponBaseDamage(eKi, ki, minR)) : 0.0;
                const double netTrade = UnifiedProductionModel::firstStrikeNetTrade(fTmpl, eu, scaledDmg, retDmg);
                router.netTradeVsEnemy[ei] = netTrade;
                const double eStrike = std::max(0.0, maxWeaponBaseDamage(eKi, ki, eMinR));
                const double fCounter = unitCanCounterAtDistance(ki, eMinR)
                    ? std::max(0.0, maxWeaponBaseDamage(ki, eKi, eMinR)) : 0.0;
                const double threat = UnifiedProductionModel::enemyFirstStrikeNetThreat(fTmpl, eu, eStrike, fCounter);
                if (netTrade > 0.0 && (netTrade >= threat || !fTmpl.canMoveAndFire || minR > 1))
                {
                    router.favorableEnemyIndices.push_back(ei);
                    if (router.origin != INVALID_TILE)
                    {
                        const int pd = projectedSpawnAttackRingCost(
                            router.gridId, router.origin, eTile, router.minR, router.maxR);
                        router.minFavDist = std::min(router.minFavDist, pd);
                    }
                }
            }
            for (const TilePoint btTile : cache.valuableBreakablesFriendly)
            {
                if (!m_local.envWeapon || queryEnvWeaponDamage(ki, btTile) > 0.0)
                    allDamageableTiles.push_back(btTile);
            }
            if (!allDamageableTiles.empty())
                cache.targetableEnemiesByKi[static_cast<std::size_t>(ki)] = std::move(allDamageableTiles);
            combatRouters.push_back(std::move(router));
        }

        for (const auto & rp : repairDistPairs)
        {
            auto & entry = cache.repairDistCache[static_cast<std::size_t>(rp.second)];
            std::vector<TilePoint> allowedSites;
            allowedSites.reserve(cache.friendlyRepairSites.size());
            for (std::size_t si = 0; si < cache.friendlyRepairSites.size(); ++si)
            {
                if (entry.siteMask[si] != 0)
                    allowedSites.push_back(cache.friendlyRepairSites[si]);
            }
            pendingGridJobs.push_back({&entry.distField, rp.first, 0, 0, false, std::move(allowedSites), {}});
        }

        std::stable_sort(combatRouters.begin(), combatRouters.end(),
                         [](const FriendlyCombatRouter & a, const FriendlyCombatRouter & b) {
            const std::size_t aFav = a.favorableEnemyIndices.empty()
                ? a.damageableEnemyIndices.size() : a.favorableEnemyIndices.size();
            const std::size_t bFav = b.favorableEnemyIndices.empty()
                ? b.damageableEnemyIndices.size() : b.favorableEnemyIndices.size();
            return std::tuple{aFav, a.minFavDist, a.ki} < std::tuple{bFav, b.minFavDist, b.ki};
        });

        const int horizon = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        std::vector<double> frontCoverage(cache.enemyUnits.size(), 0.0);
        for (const auto & router : combatRouters)
        {
            const auto & pool = !router.favorableEnemyIndices.empty()
                ? router.favorableEnemyIndices : router.damageableEnemyIndices;
            std::vector<std::pair<std::size_t, int>> reachablePool;
            for (const std::size_t ei : pool)
            {
                const int st = gridAttackRingTurnSteppedState(
                    router.gridId, router.origin, cache.enemyUnits[ei].second, router.move, router.minR, router.maxR);
                if (st < UNIFIED_UNREACHABLE_COST)
                    reachablePool.emplace_back(ei, st);
            }
            std::vector<TilePoint> assignedTiles;
            std::vector<int> assignedIds;
            bool useOpenGrid = false;
            if (!reachablePool.empty())
            {
                const bool isIndirectRouter = (router.minR > 1);
                std::size_t bestEi = reachablePool.front().first;
                double bestPriority = -std::numeric_limits<double>::infinity();
                const bool hasUncoveredInPool = !isIndirectRouter && std::ranges::any_of(reachablePool, [&](const auto & pair) {
                    return std::max(0.0, 1.0 - std::max(0.0, frontCoverage[pair.first])) > 0.0;
                });
                for (const auto & [ei, closedDist] : reachablePool)
                {
                    const auto [eKi, _eTile] = cache.enemyUnits[ei];
                    (void)_eTile;
                    const double remaining = (!isIndirectRouter && hasUncoveredInPool)
                        ? std::max(0.0, 1.0 - std::max(0.0, frontCoverage[ei])) : 1.0;
                    if (remaining <= 0.0)
                        continue;
                    const int arriveTurns = TeamValueDetail::turnSteppedTurns(closedDist, router.move);
                    const double trade = router.netTradeVsEnemy[ei] > 0.0
                        ? router.netTradeVsEnemy[ei]
                        : static_cast<double>(std::max<MilliFunds>(1, m_local.units[static_cast<std::size_t>(eKi)].replacementCost));
                    const double inHorizonFactor = arriveTurns < horizon
                        ? static_cast<double>(horizon - arriveTurns) / static_cast<double>(horizon) : 0.0;
                    const double prio = inHorizonFactor > 0.0
                        ? (trade * remaining * inHorizonFactor)
                        : -static_cast<double>(closedDist);
                    if (prio > bestPriority)
                    {
                        bestPriority = prio;
                        bestEi = ei;
                    }
                }
                const TilePoint anchorTile = cache.enemyUnits[bestEi].second;
                std::vector<std::pair<double, TilePoint>> otherFronts;
                for (const auto & [ei, closedDist] : reachablePool)
                {
                    const auto [eKi, eTile] = cache.enemyUnits[ei];
                    if (ei == bestEi ||
                        gridAttackRingTurnSteppedTurns(
                            router.gridId, anchorTile, eTile, router.move, router.minR, router.maxR) <= 1)
                    {
                        assignedTiles.push_back(eTile);
                        assignedIds.push_back(eKi);
                    }
                    else
                    {
                        const int arriveTurns = TeamValueDetail::turnSteppedTurns(closedDist, router.move);
                        const double trade = router.netTradeVsEnemy[ei] > 0.0
                            ? router.netTradeVsEnemy[ei]
                            : static_cast<double>(std::max<MilliFunds>(1, m_local.units[static_cast<std::size_t>(eKi)].replacementCost));
                        const double inHorizonFactor = arriveTurns < horizon
                            ? static_cast<double>(horizon - arriveTurns) / static_cast<double>(horizon) : 0.0;
                        const double prio = inHorizonFactor > 0.0
                            ? (trade * inHorizonFactor) : -static_cast<double>(closedDist);
                        otherFronts.emplace_back(prio, eTile);
                    }
                }
                if (!otherFronts.empty())
                {
                    std::stable_sort(otherFronts.begin(), otherFronts.end(), [](const auto & a, const auto & b) {
                        if (a.first != b.first)
                            return a.first > b.first;
                        return std::tie(a.second.y, a.second.x) < std::tie(b.second.y, b.second.x);
                    });
                    std::vector<TilePoint> altAnchors;
                    for (const auto & [prio, eTile] : otherFronts)
                    {
                        (void)prio;
                        const bool distinct = std::ranges::all_of(altAnchors, [&](TilePoint prev) {
                            return gridAttackRingTurnSteppedTurns(
                                router.gridId, prev, eTile, router.move, router.minR, router.maxR) > 1;
                        });
                        if (distinct)
                            altAnchors.push_back(eTile);
                    }
                    if (!altAnchors.empty())
                        cache.alternateFrontAnchorsByKi[static_cast<std::size_t>(router.ki)] = std::move(altAnchors);
                }
                const int bestEKi = cache.enemyUnits[bestEi].first;
                const auto & bestEp = m_local.units[static_cast<std::size_t>(bestEKi)];
                const double bestHp = bestEp.realHp >= 0.0 ? bestEp.realHp : UNIFIED_HP_STEPS_DOUBLE;
                const double liveCap = (static_cast<double>(bestEp.replacementCost) * bestHp) / UNIFIED_PROD_FULL_HP;
                const double deltaCov = liveCap > 0.0 && router.netTradeVsEnemy[bestEi] > 0.0
                    ? std::min(1.0, router.netTradeVsEnemy[bestEi] / liveCap) : 1.0;
                frontCoverage[bestEi] += deltaCov;
            }
            else if (!cache.valuableBreakablesFriendly.empty())
            {
                for (const TilePoint btTile : cache.valuableBreakablesFriendly)
                {
                    if (m_local.envWeapon && queryEnvWeaponDamage(router.ki, btTile) <= 0.0)
                        continue;
                    if (projectedSpawnAttackRingCost(router.gridId, router.origin, btTile, router.minR, router.maxR) <
                        UNIFIED_UNREACHABLE_COST)
                    {
                        assignedTiles.push_back(btTile);
                        assignedIds.push_back(encodeTerrainTargetId(btTile));
                    }
                }
                if (assignedTiles.empty() && !cache.enemyPositions.empty())
                {
                    useOpenGrid = true;
                    assignedIds.push_back(BREAKABLE_OPEN_GRID_TAG_BASE - router.gridId);
                }
            }
            const bool useFallback = assignedTiles.empty();
            if (!useFallback || !cache.enemyPositions.empty())
            {
                if (!useFallback)
                    cache.assignedEnemyTargetsByKi[static_cast<std::size_t>(router.ki)] = assignedTiles;
                const std::int32_t sIdx = findOrCreateEnemySetIdx(router.gridId, router.minR, router.maxR, assignedIds);
                if (sIdx >= 0)
                {
                    cache.enemyPathSetIdxByKi[static_cast<std::size_t>(router.ki)] = sIdx;
                    const bool alreadyAdded = std::ranges::any_of(deferredEnemyJobs, [sIdx](const DeferredEnemySetJob & dj) {
                        return dj.setIdx == sIdx;
                    });
                    if (!alreadyAdded)
                    {
                        deferredEnemyJobs.push_back(
                            {sIdx, router.gridId, router.minR, router.maxR, useOpenGrid, useFallback,
                             std::move(assignedTiles)});
                    }
                }
            }
        }
        for (auto & dj : deferredEnemyJobs)
        {
            pendingGridJobs.push_back({
                &cache.enemyPathTargetSets[static_cast<std::size_t>(dj.setIdx)].distField,
                dj.gridId, dj.minR, dj.maxR, dj.useOpenGrid,
                dj.useFallbackEnemyPos ? std::vector<TilePoint>{} : std::move(dj.targets),
                dj.useFallbackEnemyPos ? std::span<const TilePoint>(cache.enemyPositions)
                                       : std::span<const TilePoint>{}});
        }
        PathsHelper::flushGridJobs(*this, cache, pendingGridJobs);
    }

    bool UnifiedTeamEvaluator::repairReplacementBudgetExhausted() const
    {
        return m_static && !m_static->repairReplacementFieldsComplete;
    }

    void UnifiedTeamEvaluator::prewarmRepairReplacementPaths(StaticCache & cache)
    {
        QHash<qint32, QHash<QString, std::vector<std::size_t>>> factoriesByOwnerAndUnit;
        const auto width = static_cast<std::size_t>(m_local.width);
        for (const auto & property : m_properties)
        {
            if (!property.canProduce || property.ownerId == NO_OWNER || property.productionList.isEmpty() ||
                property.x < 0 || property.x >= m_local.width || property.y < 0 || property.y >= m_local.height)
            {
                continue;
            }
            auto & factoriesByUnit = factoriesByOwnerAndUnit[property.ownerId];
            const auto cell = static_cast<std::size_t>(property.y) * width + static_cast<std::size_t>(property.x);
            for (const QString & id : property.productionList)
                factoriesByUnit[id].push_back(cell);
        }
        if (factoriesByOwnerAndUnit.isEmpty())
            return;
        for (auto & factoriesByUnit : factoriesByOwnerAndUnit)
        {
            for (auto & cells : factoriesByUnit)
            {
                std::ranges::sort(cells);
                cells.erase(std::ranges::unique(cells).begin(), cells.end());
            }
        }

        const auto & knownUnits = m_knowledge.units();
        const std::size_t unitCount = std::min(knownUnits.size(), m_local.units.size());
        cache.repairReplacementFieldByUnit.resize(unitCount);
        using FieldKey = std::tuple<int, int, std::vector<std::size_t>>;
        std::map<FieldKey, std::size_t> fieldByProfile;
        for (std::size_t ki = 0; ki < unitCount; ++ki)
        {
            const auto & pawn = m_local.units[ki];
            if (!pawn.present)
                continue;
            const auto owner = factoriesByOwnerAndUnit.constFind(knownUnits[ki].ownerId);
            if (owner == factoriesByOwnerAndUnit.constEnd())
                continue;
            const auto factories = owner->constFind(knownUnits[ki].unitId);
            if (factories == owner->constEnd())
                continue;
            const int rawGrid = pawnTravelGrid(pawn);
            const bool hasGrid = rawGrid >= 0 && static_cast<std::size_t>(rawGrid) < m_local.grids.size();
            const int grid = hasGrid ? rawGrid : -1;
            const int move = pawn.movementBeforeFuel >= 0 ? pawn.movementBeforeFuel : pawn.movement;
            const auto [field, inserted] = fieldByProfile.try_emplace(
                FieldKey{grid, move, *factories}, cache.repairReplacementFields.size());
            if (inserted)
            {
                StaticCache::RepairReplacementField deployment;
                deployment.movement = move;
                deployment.factoryCells = *factories;
                // One multi-source field gives the earliest terrain ETA across all compatible sites.
                if (grid >= 0 && move > 0)
                {
                    std::vector<TilePoint> sources;
                    sources.reserve(factories->size());
                    for (const std::size_t cell : *factories)
                    {
                        sources.push_back({static_cast<int>(cell % width), static_cast<int>(cell / width)});
                    }
                    deployment.movementStates = buildForwardTurnSteppedTurns(grid, sources, move, &m_work);
                    if (deployment.movementStates.empty())
                    {
                        cache.repairReplacementFieldsComplete = false;
                        return;
                    }
                }
                cache.repairReplacementFields.push_back(std::move(deployment));
            }
            cache.repairReplacementFieldByUnit[ki] = field->second;
        }
    }

    int UnifiedTeamEvaluator::deployTurnsFromFactories(int ki, TilePoint tile, int horizon) const
    {
        if (!m_static || ki < 0 || horizon <= 0 || tile.x < 0 || tile.x >= m_local.width ||
            tile.y < 0 || tile.y >= m_local.height)
        {
            return 0;
        }
        const auto unit = static_cast<std::size_t>(ki);
        if (unit >= m_static->repairReplacementFieldByUnit.size())
            return 0;
        const auto index = m_static->repairReplacementFieldByUnit[unit];
        if (!index.has_value())
            return 0;
        const auto & field = m_static->repairReplacementFields[*index];
        const auto target = static_cast<std::size_t>(tile.y) * static_cast<std::size_t>(m_local.width) +
            static_cast<std::size_t>(tile.x);
        if (std::ranges::binary_search(field.factoryCells, target))
            return 1;
        if (field.movementStates.empty() || field.movementStates[target] >= UNIFIED_UNREACHABLE_COST)
            return 0;
        const int travel = TeamValueDetail::turnSteppedTurns(field.movementStates[target], field.movement);
        return std::min(horizon, 1 + std::max(1, travel));
    }

    std::shared_ptr<UnifiedTeamEvaluator::OccReachState> UnifiedTeamEvaluator::createOccReachState(std::size_t unitCount)
    {
        auto state = std::make_shared<OccReachState>();
        state->init(unitCount);
        return state;
    }

    void UnifiedTeamEvaluator::resetOccReachState(OccReachState * state)
    {
        if (state != nullptr)
            state->clear();
    }
} // namespace Coordinator
