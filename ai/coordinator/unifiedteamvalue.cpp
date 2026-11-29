#include "ai/coordinator/unifiedteamvalue.h"
#include <bit>

namespace Coordinator
{
    namespace
    {
        constexpr std::size_t TEAM_HASH_MIX = 0x9e3779b97f4a7c15ULL;
        constexpr std::size_t TEAM_HASH_LEFT_SHIFT = 6;
        constexpr std::size_t TEAM_BITS_PER_WORD = 64;
        constexpr std::size_t TEAM_BIT_WORD_SHIFT = 6;
        constexpr std::size_t TEAM_BIT_WORD_MASK = TEAM_BITS_PER_WORD - 1;
        constexpr std::size_t TEAM_REACH_INITIAL_BUCKETS = 64;
        constexpr std::size_t TEAM_SEQ_CACHE_INITIAL_BUCKETS = 1024;
        constexpr std::size_t TEAM_OPEN_SITE_CACHE_BUCKETS = 64;
        constexpr std::size_t TEAM_UNLOAD_DROP_CACHE_BUCKETS = 64;
        constexpr std::int32_t MAX_DIAL_COST = 16;
        constexpr std::size_t DIAL_BUCKET_COUNT = static_cast<std::size_t>(MAX_DIAL_COST) + 1;
        constexpr int UNIFIED_MAX_NESTED_TRANSPORT_DEPTH = 4;
        constexpr std::size_t UNIFIED_TRANSPORT_DEPTH_SLOTS =
            static_cast<std::size_t>(UNIFIED_MAX_NESTED_TRANSPORT_DEPTH) + 1;
        constexpr std::int64_t BIPARTITE_FLOW_SCALE = 10'000;
        constexpr std::int64_t BIPARTITE_FLOW_INF = std::numeric_limits<std::int64_t>::max() / 4;

        struct BipartiteFlowArc
        {
            std::size_t left{0};
            std::size_t right{0};
            std::int64_t cap{0};
            MilliFunds unitProfitFull{0};
        };

        struct BipartiteFlowResult
        {
            MilliFunds totalProfit{0};
            std::vector<std::int64_t> rightUsedFlow;
        };

        struct BipartiteFlowScratch
        {
            struct ResidualEdge
            {
                int to{0};
                int rev{0};
                std::int64_t cap{0};
                std::int64_t cost{0};
            };
            struct TrackedArc
            {
                std::size_t edgeIdx{0};
                std::size_t left{0};
                std::size_t right{0};
                std::int64_t initCap{0};
                MilliFunds unitProfitFull{0};
            };
            std::vector<int> deg;
            std::vector<int> head;
            std::vector<int> cur;
            std::vector<ResidualEdge> edges;
            std::vector<TrackedArc> tracked;
            std::vector<std::int64_t> pot;
            std::vector<std::size_t> sinkEdgeIdx;
            std::vector<std::int64_t> dist;
            std::vector<int> parentNode;
            std::vector<int> parentEdge;
            std::vector<std::uint8_t> visited;
            std::vector<std::uint64_t> frontierWords;
            std::vector<std::int64_t> rightUsedFlow;
            std::vector<std::int64_t> leftUsedFlow;
            std::vector<MilliFunds> leftProfit;
            std::vector<MilliFunds> rightProfit;
            std::vector<int> leftPrimaryRight;
            std::vector<std::int64_t> leftPrimaryFlow;
        };

        // Exact fractional max-weight bipartite flow preserving original edge order and shortest-path tie-breaking.
        MilliFunds solveMaxWeightBipartiteFlowWithScratch(
            std::size_t leftCount, std::size_t rightCount, std::span<const BipartiteFlowArc> arcs,
            BipartiteFlowScratch & scratch)
        {
            scratch.rightUsedFlow.assign(rightCount, 0);
            scratch.leftUsedFlow.assign(leftCount, 0);
            scratch.leftProfit.assign(leftCount, 0);
            scratch.rightProfit.assign(rightCount, 0);
            scratch.leftPrimaryRight.assign(leftCount, NO_UNIT);
            scratch.leftPrimaryFlow.assign(leftCount, 0);
            if (leftCount == 0 || rightCount == 0 || arcs.empty())
                return 0;

            const int source = 0;
            const int leftBase = 1;
            const int rightBase = leftBase + static_cast<int>(leftCount);
            const int sink = rightBase + static_cast<int>(rightCount);
            const int nodeCount = sink + 1;
            const std::size_t nNodes = static_cast<std::size_t>(nodeCount);

            scratch.deg.assign(nNodes, 0);
            scratch.deg[static_cast<std::size_t>(source)] = static_cast<int>(leftCount);
            for (std::size_t l = 0; l < leftCount; ++l)
                scratch.deg[static_cast<std::size_t>(leftBase + static_cast<int>(l))] = 1;
            std::size_t validArcs = 0;
            for (const BipartiteFlowArc & a : arcs)
            {
                if (a.left >= leftCount || a.right >= rightCount || a.cap <= 0 || a.unitProfitFull <= 0)
                    continue;
                ++validArcs;
                ++scratch.deg[static_cast<std::size_t>(leftBase + static_cast<int>(a.left))];
                ++scratch.deg[static_cast<std::size_t>(rightBase + static_cast<int>(a.right))];
            }
            if (validArcs == 0)
                return 0;
            for (std::size_t r = 0; r < rightCount; ++r)
                ++scratch.deg[static_cast<std::size_t>(rightBase + static_cast<int>(r))];
            scratch.deg[static_cast<std::size_t>(sink)] = static_cast<int>(rightCount);

            scratch.head.resize(nNodes + 1);
            scratch.head[0] = 0;
            for (std::size_t i = 0; i < nNodes; ++i)
                scratch.head[i + 1] = scratch.head[i] + scratch.deg[i];
            scratch.cur.assign(scratch.head.begin(), scratch.head.begin() + static_cast<std::ptrdiff_t>(nNodes));
            scratch.edges.resize(static_cast<std::size_t>(scratch.head[nNodes]));

            const auto addEdge = [&](int u, int v, std::int64_t cap, std::int64_t cost) -> std::size_t {
                const int idxU = scratch.cur[static_cast<std::size_t>(u)]++;
                const int idxV = scratch.cur[static_cast<std::size_t>(v)]++;
                scratch.edges[static_cast<std::size_t>(idxU)] = {v, idxV, cap, cost};
                scratch.edges[static_cast<std::size_t>(idxV)] = {u, idxU, 0, -cost};
                return static_cast<std::size_t>(idxU);
            };

            for (std::size_t l = 0; l < leftCount; ++l)
                addEdge(source, leftBase + static_cast<int>(l), BIPARTITE_FLOW_SCALE, 0);

            scratch.tracked.clear();
            scratch.tracked.reserve(validArcs);
            scratch.pot.assign(nNodes, 0);
            for (const BipartiteFlowArc & a : arcs)
            {
                if (a.left >= leftCount || a.right >= rightCount || a.cap <= 0 || a.unitProfitFull <= 0)
                    continue;
                const int u = leftBase + static_cast<int>(a.left);
                const int v = rightBase + static_cast<int>(a.right);
                const std::int64_t negCost = -a.unitProfitFull;
                const std::size_t eIdx = addEdge(u, v, a.cap, negCost);
                scratch.tracked.push_back({eIdx, a.left, a.right, a.cap, a.unitProfitFull});
                scratch.pot[static_cast<std::size_t>(v)] = std::min(scratch.pot[static_cast<std::size_t>(v)], negCost);
            }

            scratch.sinkEdgeIdx.resize(rightCount);
            std::int64_t minRightPot = 0;
            for (std::size_t r = 0; r < rightCount; ++r)
            {
                const int v = rightBase + static_cast<int>(r);
                scratch.sinkEdgeIdx[r] = addEdge(v, sink, BIPARTITE_FLOW_SCALE, 0);
                minRightPot = std::min(minRightPot, scratch.pot[static_cast<std::size_t>(v)]);
            }
            scratch.pot[static_cast<std::size_t>(sink)] = minRightPot;

            scratch.dist.resize(nNodes);
            scratch.parentNode.resize(nNodes);
            scratch.parentEdge.resize(nNodes);
            scratch.visited.resize(nNodes);
            const std::size_t wordCount = (nNodes + TEAM_BITS_PER_WORD - 1) / TEAM_BITS_PER_WORD;
            scratch.frontierWords.resize(wordCount);

            while (true)
            {
                std::fill(scratch.dist.begin(), scratch.dist.end(), BIPARTITE_FLOW_INF);
                std::fill(scratch.visited.begin(), scratch.visited.end(), 0);
                std::fill(scratch.frontierWords.begin(), scratch.frontierWords.end(), 0ULL);
                scratch.dist[static_cast<std::size_t>(source)] = 0;
                scratch.frontierWords[0] = 1ULL;

                while (true)
                {
                    int u = -1;
                    std::int64_t bestD = BIPARTITE_FLOW_INF;
                    for (std::size_t w = 0; w < wordCount; ++w)
                    {
                        std::uint64_t mask = scratch.frontierWords[w];
                        while (mask != 0ULL)
                        {
                            const unsigned bit = static_cast<unsigned>(std::countr_zero(mask));
                            mask &= (mask - 1ULL);
                            const std::size_t i = (w << TEAM_BIT_WORD_SHIFT) | static_cast<std::size_t>(bit);
                            if (scratch.dist[i] < bestD)
                            {
                                bestD = scratch.dist[i];
                                u = static_cast<int>(i);
                            }
                        }
                    }
                    if (u < 0)
                        break;
                    const std::size_t uIdx = static_cast<std::size_t>(u);
                    scratch.visited[uIdx] = 1;
                    scratch.frontierWords[uIdx >> TEAM_BIT_WORD_SHIFT] &= ~(1ULL << (uIdx & TEAM_BIT_WORD_MASK));
                    const std::int64_t potU = scratch.pot[uIdx];
                    const int eBegin = scratch.head[uIdx];
                    const int eEnd = scratch.head[uIdx + 1];
                    for (int ei = eBegin; ei < eEnd; ++ei)
                    {
                        const auto & e = scratch.edges[static_cast<std::size_t>(ei)];
                        if (e.cap <= 0)
                            continue;
                        const std::size_t toIdx = static_cast<std::size_t>(e.to);
                        const std::int64_t nd = bestD + e.cost + potU - scratch.pot[toIdx];
                        if (nd < scratch.dist[toIdx])
                        {
                            scratch.dist[toIdx] = nd;
                            scratch.parentNode[toIdx] = u;
                            scratch.parentEdge[toIdx] = ei;
                            if (scratch.visited[toIdx] == 0)
                                scratch.frontierWords[toIdx >> TEAM_BIT_WORD_SHIFT] |=
                                    (1ULL << (toIdx & TEAM_BIT_WORD_MASK));
                        }
                    }
                }
                if (scratch.dist[static_cast<std::size_t>(sink)] >= BIPARTITE_FLOW_INF)
                    break;
                for (std::size_t i = 0; i < nNodes; ++i)
                {
                    if (scratch.dist[i] < BIPARTITE_FLOW_INF)
                        scratch.pot[i] += scratch.dist[i];
                }
                if (scratch.pot[static_cast<std::size_t>(sink)] >= 0)
                    break;
                std::int64_t push = BIPARTITE_FLOW_INF;
                for (int v = sink; v != source; v = scratch.parentNode[static_cast<std::size_t>(v)])
                {
                    const int ei = scratch.parentEdge[static_cast<std::size_t>(v)];
                    push = std::min(push, scratch.edges[static_cast<std::size_t>(ei)].cap);
                }
                if (push <= 0)
                    break;
                for (int v = sink; v != source; v = scratch.parentNode[static_cast<std::size_t>(v)])
                {
                    const int ei = scratch.parentEdge[static_cast<std::size_t>(v)];
                    auto & fwd = scratch.edges[static_cast<std::size_t>(ei)];
                    fwd.cap -= push;
                    scratch.edges[static_cast<std::size_t>(fwd.rev)].cap += push;
                }
            }

            MilliFunds totalProfit = 0;
            for (const auto & ta : scratch.tracked)
            {
                const std::int64_t used = ta.initCap - scratch.edges[ta.edgeIdx].cap;
                if (used <= 0)
                    continue;
                const MilliFunds edgeGain = static_cast<MilliFunds>(std::llround(
                    (static_cast<double>(used) * static_cast<double>(ta.unitProfitFull)) /
                    static_cast<double>(BIPARTITE_FLOW_SCALE)));
                RelativeStockDetail::checkedAdd(totalProfit, edgeGain);
                scratch.leftUsedFlow[ta.left] += used;
                RelativeStockDetail::checkedAdd(scratch.leftProfit[ta.left], edgeGain);
                RelativeStockDetail::checkedAdd(scratch.rightProfit[ta.right], edgeGain);
                if (used > scratch.leftPrimaryFlow[ta.left])
                {
                    scratch.leftPrimaryFlow[ta.left] = used;
                    scratch.leftPrimaryRight[ta.left] = static_cast<int>(ta.right);
                }
            }
            for (std::size_t r = 0; r < rightCount; ++r)
            {
                scratch.rightUsedFlow[r] = BIPARTITE_FLOW_SCALE - scratch.edges[scratch.sinkEdgeIdx[r]].cap;
            }
            return totalProfit;
        }

        inline void teamHashCombine(std::size_t & seed, std::size_t v) noexcept
        {
            seed ^= v + TEAM_HASH_MIX + (seed << TEAM_HASH_LEFT_SHIFT) + (seed >> 2);
        }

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
                std::size_t h = static_cast<std::size_t>(k.moverKi) * TEAM_HASH_MIX;
                teamHashCombine(h, static_cast<std::size_t>(k.effGrid));
                teamHashCombine(h, static_cast<std::size_t>(k.startIdx));
                teamHashCombine(h, static_cast<std::size_t>(k.moveBudget));
                teamHashCombine(h, static_cast<std::size_t>(k.ignoredIdx));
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

        struct OccReachCache
        {
            std::unordered_map<ReachCacheKey, ReachBitEntry, ReachCacheKeyHash> entries;
            std::vector<std::uint64_t> bitPool;
            std::vector<DirectBaseSlot> baseByKi;
            std::uint32_t epoch{1};

            void init(std::size_t unitCount)
            {
                entries.reserve(TEAM_REACH_INITIAL_BUCKETS);
                baseByKi.assign(unitCount, DirectBaseSlot{});
                epoch = 1;
            }

            void clear()
            {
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

        struct SeqStockCacheKey
        {
            ContinuationKey key;
            std::vector<std::uint8_t> blocked;
            friend bool operator==(const SeqStockCacheKey &, const SeqStockCacheKey &) = default;
        };

        struct SeqStockCacheKeyHash
        {
            std::size_t operator()(const SeqStockCacheKey & k) const noexcept
            {
                std::size_t h = k.key.size() * TEAM_HASH_MIX;
                CanonicalPlanActionKeyHash actHash;
                for (const auto & act : k.key)
                    teamHashCombine(h, actHash(act));
                for (const std::uint8_t b : k.blocked)
                    teamHashCombine(h, static_cast<std::size_t>(b));
                return h;
            }
        };

        struct GeoCapperChoiceRef
        {
            int ki{NO_UNIT};
            TilePoint dest{INVALID_TILE};
            int move{1};
            int ownerId{NO_OWNER};
            bool own{true};
            bool capturingNow{false};
            friend bool operator==(const GeoCapperChoiceRef &, const GeoCapperChoiceRef &) = default;
        };

        struct GeoCapPropPair
        {
            int arriveRound{0};
            int turnSlot{0};
            int dist{0};
            std::size_t ci{0};
            std::size_t pi{0};
        };

        struct UnloadExactDropKey
        {
            int gridId{-1};
            std::size_t unloadCellIdx{0};
            bool forCapper{true};
            bool isNested{false};
            friend bool operator==(const UnloadExactDropKey &, const UnloadExactDropKey &) = default;
        };

        struct UnloadExactDropKeyHash
        {
            std::size_t operator()(const UnloadExactDropKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.gridId) * TEAM_HASH_MIX;
                teamHashCombine(h, k.unloadCellIdx);
                teamHashCombine(h, static_cast<std::size_t>(k.forCapper ? 1 : 0));
                teamHashCombine(h, static_cast<std::size_t>(k.isNested ? 1 : 0));
                return h;
            }
        };

        struct EvalSnapshot
        {
            const ReplyPassEvaluation * activeEval{nullptr};
            std::uint32_t gen{0};
            std::vector<std::uint32_t> realAfterReplyGen;
            std::vector<double> realAfterReplyVal;
            std::vector<std::uint32_t> enemyAfterOwnGen;
            std::vector<int> enemyAfterOwnVal;
            std::vector<std::uint32_t> enemyRealAfterOwnGen;
            std::vector<double> enemyRealAfterOwnVal;
            std::vector<std::uint32_t> enemyReplyHpGen;
            std::vector<int> enemyReplyHpVal;
            std::vector<std::uint32_t> enemyFiredGen;
            std::vector<TilePoint> enemyFirstFiringTile;
            std::vector<TilePoint> enemyFirstValidFiringTile;
            std::vector<std::uint32_t> enemyE0CounterCapGen;
            std::vector<MilliFunds> enemyE0CounterCapVal;
            std::vector<std::uint32_t> enemyE0ShotNetGen;
            std::vector<MilliFunds> enemyE0ShotNetVal;
            std::vector<std::uint32_t> targetShotGen;
            std::vector<std::uint32_t> targetShotCount;
            std::vector<int> targetSingleShooter;
            std::vector<double> targetFirstRealBefore;

            void init(std::size_t unitCount)
            {
                realAfterReplyGen.assign(unitCount, 0);
                realAfterReplyVal.assign(unitCount, 0.0);
                enemyAfterOwnGen.assign(unitCount, 0);
                enemyAfterOwnVal.assign(unitCount, 0);
                enemyRealAfterOwnGen.assign(unitCount, 0);
                enemyRealAfterOwnVal.assign(unitCount, 0.0);
                enemyReplyHpGen.assign(unitCount, 0);
                enemyReplyHpVal.assign(unitCount, 0);
                enemyFiredGen.assign(unitCount, 0);
                enemyFirstFiringTile.assign(unitCount, INVALID_TILE);
                enemyFirstValidFiringTile.assign(unitCount, INVALID_TILE);
                enemyE0CounterCapGen.assign(unitCount, 0);
                enemyE0CounterCapVal.assign(unitCount, 0);
                enemyE0ShotNetGen.assign(unitCount, 0);
                enemyE0ShotNetVal.assign(unitCount, 0);
                targetShotGen.assign(unitCount, 0);
                targetShotCount.assign(unitCount, 0);
                targetSingleShooter.assign(unitCount, NO_UNIT);
                targetFirstRealBefore.assign(unitCount, -1.0);
                gen = 0;
                activeEval = nullptr;
            }

            std::uint32_t nextGen()
            {
                if (++gen == 0)
                {
                    std::fill(realAfterReplyGen.begin(), realAfterReplyGen.end(), 0);
                    std::fill(enemyAfterOwnGen.begin(), enemyAfterOwnGen.end(), 0);
                    std::fill(enemyRealAfterOwnGen.begin(), enemyRealAfterOwnGen.end(), 0);
                    std::fill(enemyReplyHpGen.begin(), enemyReplyHpGen.end(), 0);
                    std::fill(enemyFiredGen.begin(), enemyFiredGen.end(), 0);
                    std::fill(enemyE0CounterCapGen.begin(), enemyE0CounterCapGen.end(), 0);
                    std::fill(enemyE0ShotNetGen.begin(), enemyE0ShotNetGen.end(), 0);
                    std::fill(targetShotGen.begin(), targetShotGen.end(), 0);
                    gen = 1;
                }
                return gen;
            }
        };

        static constexpr std::size_t UNLOAD_E0_MAX_COMBO_ATTACKERS = 3;
        static constexpr std::size_t UNLOAD_E0_MAX_CANDIDATE_ATTACKERS = 6;
        static constexpr std::size_t UNLOAD_E0_ADJ_SHIFT = 4;
        static constexpr std::size_t UNLOAD_E0_COMBO_DOM_STATES =
            (static_cast<std::size_t>(1) << UNLOAD_E0_MAX_CANDIDATE_ATTACKERS) *
            (static_cast<std::size_t>(1) << UNLOAD_E0_ADJ_SHIFT);
        static constexpr int UNLOAD_E0_HP_BUCKETS = UNIT_HP_STEPS + 1;
        static constexpr double UNLOAD_E0_HP_KEY_SCALE = 10000.0;
        static constexpr int FERRY_DEFENSE_THREAT_WALK_TURNS = 4;

        struct GuardedSupportCacheEntry
        {
            std::uint32_t gen{0};
            bool forEnemy{false};
            MilliFunds liveGuardCap{0};
            MilliFunds onMapSupportCap{0};
            int onMapSupportMaxArriveTurn{0};
            MilliFunds convoySupportCap{0};
            int convoySupportMaxArriveTurn{0};
            std::vector<int> liveGuardKis;
            std::vector<double> liveGuardHp;
            std::vector<TilePoint> liveGuardTile;
            std::vector<TerrainDefenseRule> liveGuardDef;
            std::vector<double> liveGuardOnMapDpt;
            std::vector<double> liveGuardConvoyDpt;
            std::vector<int> supportKis;
            std::vector<std::uint8_t> supportIsConvoy;
            std::vector<MilliFunds> supportUnitCap;
            std::vector<int> supportUnitTurns;
            std::vector<double> supportUnitShotByGuard;
            std::vector<std::pair<int, int>> convoyMeleeScreeners;
        };
    } // namespace

    struct UnifiedTeamEvaluator::FastCache
    {
        std::size_t bitWords{0};
        OccReachCache friendlyReach;
        OccReachCache enemyReach;
        std::vector<const std::vector<std::int32_t> *> flatTileDist;
        std::vector<const std::vector<std::int32_t> *> flatTileAdjDist;
        std::unordered_map<SeqStockCacheKey, MilliFunds, SeqStockCacheKeyHash> seqStockCache;
        std::unordered_map<std::uint64_t, MilliFunds> openSiteValueCache;
        std::vector<std::uint8_t> nodeNearEnemyFactory;

        // Precomputed grid and map metadata.
        std::vector<std::int32_t> gridMinStepCost;
        std::vector<std::int32_t> gridMaxFiniteCost;
        std::vector<int> actorStockRowByKi;
        std::unordered_map<std::int32_t, int> enemyKiByEngineId;
        std::vector<std::pair<MilliFunds, int>> observedExposedUnits;
        bool hasObservedExposedCapper{false};
        std::vector<std::int32_t> minEnemyManhGrid;
        std::vector<GeoCapperChoiceRef> alliedCappers;
        std::vector<std::uint8_t> enemyHasAsymmetricFriendly;
        std::vector<std::int32_t> nodeIndexByCell;
        std::vector<std::int8_t> friendlyFactoryIdxByCell;
        std::vector<std::int16_t> enemyFactoryIdxByCell;
        std::vector<std::optional<EnemySiteCounterThreat>> enemyFactoryCounter;
        bool anyEnemyCapturing{false};
        std::vector<int> capturingPropIdxByEnemyKi;
        std::vector<int> enemyCapperKis;
        std::vector<MilliFunds> neutralPropSwings;
        std::vector<MilliFunds> actorEmbodiedCap;
        std::vector<TilePoint> actorOrigin;
        std::vector<std::int32_t> propRepairMaskByCell;
        bool hasActiveBreakableHazard{false};
        std::vector<std::uint8_t> hazardCellAny;

        // Transport ferry precomputed tables and memoization.
        std::vector<MilliFunds> ferryPropMarginalTable;
        std::vector<MilliFunds> ferryPropSecondMarginalTable;
        std::vector<MilliFunds> ferryGuardedMarginalTable;
        std::vector<int> ferryPropEnemyOccKi;
        bool anyFriendlyFerryPropEnemyOcc{false};
        std::vector<std::size_t> enemyTransportDropCells;
        std::vector<std::uint8_t> transportRelevantKi;
        std::vector<int> transportRelevantKiList;
        bool anyEnemyTransport{false};
        std::unordered_map<UnloadExactDropKey, FerryDropOption, UnloadExactDropKeyHash> unloadExactDropCache;
        std::vector<std::uint64_t> trCurKey;
        std::vector<std::uint64_t> trLastKey;
        bool hasTrLast{false};
        MilliFunds trLastVal{0};

        // Reusable pathfinding and flow scratch.
        std::array<std::vector<std::uint32_t>, DIAL_BUCKET_COUNT> revDialBuckets;
        std::array<std::vector<std::uint32_t>, DIAL_BUCKET_COUNT> floodDialBuckets;
        std::vector<std::pair<std::int32_t, TilePoint>> revBfsHeap;
        BipartiteFlowScratch flowScratch;
        EvalSnapshot evalSnap;

        // Geodesic and fire-order scratch.
        std::vector<std::uint8_t> geoKilledScratch;
        std::vector<std::int32_t> killedDmgByKi;
        std::vector<std::uint32_t> killedDmgGen;
        std::uint32_t curKilledDmgGen{0};
        std::vector<GeoCapperChoiceRef> geoCappersScratch;
        std::vector<GeoCapperChoiceRef> lastGeoCappers;
        bool hasLastGeoCappers{false};
        std::int64_t lastGeoCapperProgress{0};
        std::vector<GeoCapPropPair> geoPairsScratch;
        std::vector<std::uint8_t> geoCapAssigned;
        std::vector<std::uint8_t> geoPropAssigned;
        std::vector<std::uint32_t> geoLoadGen;
        std::vector<std::uint32_t> geoUnloadGen;
        std::vector<std::uint32_t> geoUnloadedCargoGen;
        std::vector<TilePoint> geoUnloadedCargoTile;
        std::uint32_t curGeoTrGen{0};
        std::vector<std::uint8_t> indSeenActor;
        std::vector<TilePoint> indLiveEnemies;

        // Evaluate scratch.
        std::vector<std::pair<MilliFunds, int>> exposedRankedScratch;
        std::vector<int> exposedIdsScratch;
        std::vector<std::pair<TacticalReply, int>> policiesScratch;

        // Forward coverage scratch.
        std::vector<BipartiteFlowArc> fwdOurFlowArcs;
        std::vector<BipartiteFlowArc> fwdEnemyFlowArcs;
        std::vector<MilliFunds> fwdRemCap;
        std::vector<MilliFunds> fwdRemFriendlyCap;

        // Vacate scratch grids.
        std::vector<std::uint32_t> vacFriendlyIdxGen;
        std::vector<std::size_t> vacFriendlyIdx;
        std::vector<std::uint32_t> vacEnemyIdxGen;
        std::vector<std::size_t> vacEnemyIdx;
        std::uint32_t curVacIdxGen{0};

        // Strategic bonus scratch grids.
        std::vector<std::uint32_t> stratWitnessGen;
        std::vector<std::int32_t> stratWitnessTurn;
        std::vector<std::uint32_t> stratEnemyOccGen;
        std::uint32_t curStratGen{0};

        // Transport continuation flat scratch arrays.
        std::uint32_t curTrEvalGen{0};
        std::vector<std::uint32_t> trActorDestGen;
        std::vector<TilePoint> trActorDestVal;
        std::vector<std::uint32_t> trActorAliveGen;
        std::vector<std::uint8_t> trActorAliveVal;
        std::vector<double> trActorHpVal;
        std::vector<std::uint32_t> trLoadingPassGen;
        std::vector<std::uint32_t> trCapturingGen;
        std::vector<int> trCapturingRemTurns;
        std::vector<int> trCapturingList;
        std::vector<std::uint32_t> trUnloadingGen;
        std::vector<int> trUnloadCargoKi;
        std::vector<TilePoint> trUnloadTile;
        std::vector<std::uint32_t> trLoadingIntoGen;
        std::vector<std::uint32_t> trLoadingIntoHead;
        std::vector<std::pair<int, int>> trLoadingIntoLinks;
        std::vector<std::uint32_t> trUsedWaitGen;
        std::vector<std::uint32_t> trClaimedNestedGen;
        std::vector<std::uint32_t> trUsedEnemyWaitGen;
        std::vector<std::uint32_t> trClaimedEnemyNestedGen;
        std::vector<std::uint32_t> trKilledEnemyGen;
        std::vector<std::uint32_t> trFriendlyFinalGen;
        std::vector<std::uint8_t> trClaimedProps;
        std::vector<std::uint8_t> trClaimedEnemyProps;
        std::vector<std::uint8_t> trClaimedGuarded;
        std::vector<std::uint8_t> trClaimedEnemyGuarded;
        std::vector<int> trMinActByDrop;
        std::vector<int> trBestEmbIdxByDrop;
        std::vector<int> trMinTLoadByDrop;
        std::vector<int> trMinEmbSailByDrop;
        std::vector<int> trMinTrCostByDrop;
        std::vector<int> trCandProps;
        std::vector<int> trBestProps;
        std::vector<int> trCandGuarded;
        std::vector<int> trBestGuarded;
        std::vector<TilePoint> trWinTarget;
        std::vector<std::uint8_t> trWinTargetLoaded;
        std::vector<std::uint32_t> trWinTargetGen;
        std::uint32_t trLastWinGen{0};
        std::vector<std::uint32_t> trUsedVirtualSiteGen;
        std::vector<std::uint32_t> trUsedEnemyVirtualSiteGen;
        bool anyFriendlyVirtualPass{false};
        std::array<std::vector<std::uint8_t>, UNIFIED_TRANSPORT_DEPTH_SLOTS> trLocalClaimedByDepth;
        std::array<std::vector<std::uint8_t>, UNIFIED_TRANSPORT_DEPTH_SLOTS> trLocalGuardedByDepth;
        std::vector<GuardedSupportCacheEntry> trGuardedSupportCache;
        std::vector<std::pair<std::int64_t, MilliFunds>> trCombatHpMemo;
        std::uint32_t curComboDomGen{0};
        std::array<std::uint32_t, UNLOAD_E0_COMBO_DOM_STATES> comboDomGen{};
        std::array<double, UNLOAD_E0_COMBO_DOM_STATES> comboDomHp{};
        std::array<MilliFunds, UNLOAD_E0_COMBO_DOM_STATES> comboDomLoss{};
        struct LocalOvermatchSummary
        {
            std::uint32_t evalGen{0};
            std::vector<MilliFunds> friendlyOvermatchLoss;
            std::vector<std::int32_t> friendlyOvermatchTurn;
            std::vector<std::uint8_t> friendlyConcededMask;
            std::vector<MilliFunds> enemyOvermatchLoss;
            std::vector<std::int32_t> enemyOvermatchTurn;
            std::vector<std::uint8_t> enemyConcededMask;
            std::vector<std::int32_t> nodeEnemyOverrunTurn;
            std::vector<std::int32_t> ownPropOverrunTurn;
            std::vector<int> uncoveredEnemyKis;
            std::vector<double> uncoveredEnemyRemHp;
            std::vector<TilePoint> uncoveredEnemyPos;
        };
        LocalOvermatchSummary overmatch;
        std::uint32_t curOvermatchGen{0};
    };

    std::vector<PlanRowAction> buildPostReplyStockActions(
        const MasterAssignmentProblem & problem, const BattlefieldKnowledge & knowledge,
        const ReplyPassEvaluation & eval)
    {
        std::vector<PlanRowAction> actions;
        actions.reserve(eval.actors.size());
        for (const auto & actor : eval.actors)
        {
            const auto & member = problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            if (member.stockRow == NO_STOCK_ROW) continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            const bool offMapLoaded = isTransportLoadBundle(cand.source.bundle);
            const int initialSteps = knowledge.units()[static_cast<std::size_t>(member.knowledgeUnitIndex)].hpRounded;
            const int afterSteps = std::max(0, actor.stepsAfterReply);
            const int lostSteps = std::max(0, initialSteps - afterSteps);
            actions.push_back(PlanRowAction{
                .row = member.stockRow,
                .destination = cand.destination,
                .captures = !offMapLoaded && cand.capture.has_value(),
                .stepsLost = lostSteps,
                .destroyed = (afterSteps <= 0) || offMapLoaded,
            });
        }
        return actions;
    }

    int mostValuableExposedUnit(
        const MasterAssignmentProblem & problem, const CombatTerrain & local, std::span<const int> choices)
    {
        int bestUnit = NO_UNIT;
        MilliFunds bestCost = -1;
        for (const auto & member : problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (slot < 0 || slot >= static_cast<int>(choices.size())) continue;
            const int opt = choices[static_cast<std::size_t>(slot)];
            if (opt < 0 || opt >= static_cast<int>(member.candidates.size())) continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
            if (!cand.source.replyFacts || !cand.source.replyFacts->tile ||
                cand.source.replyFacts->tile->shooters.empty())
                continue;
            const int ki = member.knowledgeUnitIndex;
            if (ki < 0 || ki >= static_cast<int>(local.units.size())) continue;
            const MilliFunds cost = local.units[static_cast<std::size_t>(ki)].replacementCost;
            if (cost > bestCost || (cost == bestCost && (bestUnit == NO_UNIT || member.engineUnitId < bestUnit)))
            {
                bestCost = cost;
                bestUnit = member.engineUnitId;
            }
        }
        for (const auto & obs : local.observedDefenders)
        {
            if (!obs.facts || !obs.facts->tile || obs.facts->tile->shooters.empty())
                continue;
            if (obs.cost > bestCost || (obs.cost == bestCost && (bestUnit == NO_UNIT || obs.engineUnitId < bestUnit)))
            {
                bestCost = obs.cost;
                bestUnit = obs.engineUnitId;
            }
        }
        return bestUnit;
    }

    std::vector<int> allExposedUnits(
        const MasterAssignmentProblem & problem, const CombatTerrain & local, std::span<const int> choices)
    {
        std::vector<std::pair<MilliFunds, int>> ranked;
        for (const auto & member : problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (slot < 0 || slot >= static_cast<int>(choices.size())) continue;
            const int opt = choices[static_cast<std::size_t>(slot)];
            if (opt < 0 || opt >= static_cast<int>(member.candidates.size())) continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
            if (!cand.source.replyFacts || !cand.source.replyFacts->tile ||
                cand.source.replyFacts->tile->shooters.empty())
                continue;
            const int ki = member.knowledgeUnitIndex;
            if (ki < 0 || ki >= static_cast<int>(local.units.size())) continue;
            ranked.emplace_back(local.units[static_cast<std::size_t>(ki)].replacementCost, member.engineUnitId);
        }
        for (const auto & obs : local.observedDefenders)
        {
            if (obs.facts && obs.facts->tile && !obs.facts->tile->shooters.empty())
                ranked.emplace_back(obs.cost, obs.engineUnitId);
        }
        std::stable_sort(ranked.begin(), ranked.end(), [](const auto & a, const auto & b) {
            return a.first != b.first ? a.first > b.first : a.second < b.second;
        });
        std::vector<int> ids;
        ids.reserve(ranked.size());
        for (const auto & [cost, unitId] : ranked)
        {
            (void)cost;
            ids.push_back(unitId);
        }
        return ids;
    }

    std::vector<int> allExposedActiveCappers(
        const MasterAssignmentProblem & problem, const BattlefieldKnowledge & knowledge,
        const CombatTerrain & local, std::span<const int> choices)
    {
        std::vector<std::pair<MilliFunds, int>> ranked;
        for (const auto & member : problem.actors())
        {
            if (member.stockRow == NO_STOCK_ROW) continue;
            const int slot = member.canonicalSlot;
            if (slot < 0 || slot >= static_cast<int>(choices.size())) continue;
            const int opt = choices[static_cast<std::size_t>(slot)];
            if (opt < 0 || opt >= static_cast<int>(member.candidates.size())) continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
            if (!cand.capture.has_value() || !cand.source.replyFacts || !cand.source.replyFacts->tile ||
                cand.source.replyFacts->tile->shooters.empty())
                continue;
            const int ki = member.knowledgeUnitIndex;
            const MilliFunds cost = (ki >= 0 && ki < static_cast<int>(local.units.size()))
                ? local.units[static_cast<std::size_t>(ki)].replacementCost
                : cand.source.actor.replacementCost;
            (void)knowledge;
            ranked.emplace_back(cost, member.engineUnitId);
        }
        for (const auto & obs : local.observedDefenders)
        {
            if (!obs.facts || !obs.facts->tile || obs.facts->tile->shooters.empty())
                continue;
            if (obs.knowledgeIndex >= 0 && obs.knowledgeIndex < static_cast<int>(knowledge.units().size()) &&
                knowledge.units()[static_cast<std::size_t>(obs.knowledgeIndex)].capturePoints > 0)
            {
                ranked.emplace_back(obs.cost, obs.engineUnitId);
            }
        }
        std::stable_sort(ranked.begin(), ranked.end(), [](const auto & a, const auto & b) {
            return a.first != b.first ? a.first > b.first : a.second < b.second;
        });
        std::vector<int> ids;
        ids.reserve(ranked.size());
        for (const auto & [cost, unitId] : ranked)
        {
            (void)cost;
            ids.push_back(unitId);
        }
        return ids;
    }

    UnifiedTeamEvaluator::UnifiedTeamEvaluator(const MasterAssignmentProblem & problem, const BattlefieldKnowledge & knowledge,
                         const PropertyStockField & field, std::span<const PropertyFacts> properties,
                         CombatTerrain & local, const ReplyBoard & actingBoard, std::int64_t replayTariff,
                         std::int64_t & work, UnifiedHqRankFn hqRankFn, UnifiedBuildSlotsFn buildSlotsFn,
                         const UnifiedProductionModel * productionModel)
        : m_problem(problem),
          m_knowledge(knowledge),
          m_stockField(field),
          m_stockContext(field),
          m_properties(properties),
          m_local(local),
          m_actingBoard(actingBoard),
          m_replayTariff(replayTariff),
          m_work(work),
          m_hqRankFn(std::move(hqRankFn)),
          m_buildSlotsFn(std::move(buildSlotsFn)),
          m_productionModel(productionModel),
          m_maxDist(std::max(1, local.width + local.height)),
          m_unitCount(local.units.size()),
          m_cellCount(static_cast<std::size_t>(std::max(0, local.width)) *
                      static_cast<std::size_t>(std::max(0, local.height)))
    {
        const auto ctorStart = m_profileEnabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        constexpr std::size_t PATH_CACHE_INITIAL_BUCKETS = 256;
        m_tilePathDistCache.reserve(PATH_CACHE_INITIAL_BUCKETS);
        m_indirectTilePathCache.reserve(PATH_CACHE_INITIAL_BUCKETS);
        m_fast = std::make_shared<FastCache>();
        m_fast->bitWords = (m_cellCount + TEAM_BITS_PER_WORD - 1) / TEAM_BITS_PER_WORD;
        m_fast->friendlyReach.init(m_unitCount);
        m_fast->enemyReach.init(m_unitCount);
        // Map production-model grids into m_local.grids before sizing flat distance caches so virtual passengers use exact grids.
        if (m_productionModel != nullptr && m_productionModel->valid())
        {
            const auto & prodGrids = m_productionModel->input().grids;
            m_prodGridToLocalGrid.assign(prodGrids.size(), -1);
            for (std::size_t pg = 0; pg < prodGrids.size(); ++pg)
            {
                int matched = -1;
                for (std::size_t lg = 0; lg < m_local.grids.size(); ++lg)
                {
                    if (m_local.grids[lg] == prodGrids[pg])
                    {
                        matched = static_cast<int>(lg);
                        break;
                    }
                }
                if (matched < 0)
                {
                    matched = static_cast<int>(m_local.grids.size());
                    m_local.grids.push_back(prodGrids[pg]);
                }
                m_prodGridToLocalGrid[pg] = matched;
            }
        }
        const std::size_t flatSlots = local.grids.size() * m_cellCount;
        m_fast->flatTileDist.assign(flatSlots, nullptr);
        m_fast->flatTileAdjDist.assign(flatSlots, nullptr);
        m_fast->seqStockCache.reserve(TEAM_SEQ_CACHE_INITIAL_BUCKETS);
        m_fast->openSiteValueCache.reserve(TEAM_OPEN_SITE_CACHE_BUCKETS);
        m_fast->unloadExactDropCache.reserve(TEAM_UNLOAD_DROP_CACHE_BUCKETS);
        m_fast->evalSnap.init(m_unitCount);
        m_fast->gridMinStepCost.assign(local.grids.size(), 0);
        m_fast->gridMaxFiniteCost.assign(local.grids.size(), 0);
        for (std::size_t g = 0; g < local.grids.size(); ++g)
        {
            const auto & grid = local.grids[g];
            std::int32_t minC = std::numeric_limits<std::int32_t>::max();
            std::int32_t maxC = 0;
            for (int y = 0; y < local.height; ++y)
            {
                for (int x = 0; x < local.width; ++x)
                {
                    if (!grid.onGrid(x, y)) continue;
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        const std::int32_t c = grid.cost(x, y, dir);
                        if (c == IMPASSABLE_COST) continue;
                        if (c < minC) minC = c;
                        if (c > maxC) maxC = c;
                    }
                }
            }
            if (minC < std::numeric_limits<std::int32_t>::max())
            {
                m_fast->gridMinStepCost[g] = minC;
                m_fast->gridMaxFiniteCost[g] = maxC;
            }
        }
        m_fast->killedDmgByKi.assign(m_unitCount, 0);
        m_fast->killedDmgGen.assign(m_unitCount, 0);
        m_fast->geoLoadGen.assign(m_unitCount, 0);
        m_fast->geoUnloadGen.assign(m_unitCount, 0);
        m_fast->geoUnloadedCargoGen.assign(m_unitCount, 0);
        m_fast->geoUnloadedCargoTile.assign(m_unitCount, INVALID_TILE);
        m_fast->indSeenActor.assign(m_unitCount, 0);
        m_fast->vacFriendlyIdxGen.assign(m_cellCount, 0);
        m_fast->vacFriendlyIdx.assign(m_cellCount, 0);
        m_fast->vacEnemyIdxGen.assign(m_cellCount, 0);
        m_fast->vacEnemyIdx.assign(m_cellCount, 0);
        m_fast->stratWitnessGen.assign(m_cellCount, 0);
        m_fast->stratWitnessTurn.assign(m_cellCount, 0);
        m_fast->stratEnemyOccGen.assign(m_cellCount, 0);
        m_fast->trActorDestGen.assign(m_unitCount, 0);
        m_fast->trActorDestVal.assign(m_unitCount, INVALID_TILE);
        m_fast->trActorAliveGen.assign(m_unitCount, 0);
        m_fast->trActorAliveVal.assign(m_unitCount, 0);
        m_fast->trActorHpVal.assign(m_unitCount, 0.0);
        m_fast->trLoadingPassGen.assign(m_unitCount, 0);
        m_fast->trCapturingGen.assign(m_unitCount, 0);
        m_fast->trCapturingRemTurns.assign(m_unitCount, 0);
        m_fast->trUnloadingGen.assign(m_unitCount, 0);
        m_fast->trUnloadCargoKi.assign(m_unitCount, NO_UNIT);
        m_fast->trUnloadTile.assign(m_unitCount, INVALID_TILE);
        m_fast->trLoadingIntoGen.assign(m_unitCount, 0);
        m_fast->trLoadingIntoHead.assign(m_unitCount, 0);
        m_fast->trUsedWaitGen.assign(m_unitCount, 0);
        m_fast->trClaimedNestedGen.assign(m_unitCount, 0);
        m_fast->trUsedEnemyWaitGen.assign(m_unitCount, 0);
        m_fast->trClaimedEnemyNestedGen.assign(m_unitCount, 0);
        m_fast->trKilledEnemyGen.assign(m_unitCount, 0);
        m_fast->trFriendlyFinalGen.assign(m_cellCount, 0);
        m_fast->trWinTarget.assign(m_unitCount, INVALID_TILE);
        m_fast->trWinTargetLoaded.assign(m_unitCount, 0);
        m_fast->trWinTargetGen.assign(m_unitCount, 0);
        m_fast->trLastWinGen = 0;
        m_fast->trUsedVirtualSiteGen.assign(m_cellCount, 0);
        m_fast->trUsedEnemyVirtualSiteGen.assign(m_cellCount, 0);
        m_fast->anyFriendlyVirtualPass = false;
        m_fast->actorStockRowByKi.assign(m_unitCount, NO_STOCK_ROW);
        m_fast->capturingPropIdxByEnemyKi.assign(m_unitCount, -1);
        m_fast->friendlyFactoryIdxByCell.assign(m_cellCount, -1);
        m_fast->enemyFactoryIdxByCell.assign(m_cellCount, -1);
        m_fast->propRepairMaskByCell.assign(m_cellCount, -1);
        m_fast->nodeIndexByCell.assign(m_cellCount, -1);
        m_bfsDist.assign(m_cellCount, std::numeric_limits<std::int32_t>::max());
        m_bfsGen.assign(m_cellCount, 0);
        m_occFriendlyGen.assign(m_cellCount, 0);
        m_occFriendlyKi.assign(m_cellCount, NO_UNIT);
        m_occEnemyGen.assign(m_cellCount, 0);
        m_occEnemyKi.assign(m_cellCount, NO_UNIT);
        m_unitRanges.resize(m_unitCount, {1, 1});
        for (int ki = 0; ki < static_cast<int>(m_unitCount); ++ki)
            m_unitRanges[static_cast<std::size_t>(ki)] = unitAttackRangeUncached(ki);
        for (std::size_t i = 0; i < local.units.size(); ++i)
        {
            const auto & pawn = local.units[i];
            if (pawn.present && pawn.enemy && pawn.tile != INVALID_TILE)
            {
                m_enemyPositions.push_back(pawn.tile);
                m_enemyUnits.emplace_back(static_cast<int>(i), pawn.tile);
                if (pawn.engineUnitId != NO_UNIT)
                    m_fast->enemyKiByEngineId.emplace(pawn.engineUnitId, static_cast<int>(i));
            }
            if (pawn.present && pawn.enemy && pawn.capper)
            {
                m_fast->enemyCapperKis.push_back(static_cast<int>(i));
                if (i < knowledge.units().size() && knowledge.units()[i].capturePoints > 0 &&
                    knowledge.units()[i].captureRate > 0)
                    m_fast->anyEnemyCapturing = true;
            }
            if (m_sampleCapperKi == NO_UNIT && pawn.present && !pawn.enemy && pawn.capper)
                m_sampleCapperKi = static_cast<int>(i);
        }
        for (const auto & obs : local.observedDefenders)
        {
            if (obs.facts && obs.facts->tile && !obs.facts->tile->shooters.empty())
            {
                m_fast->observedExposedUnits.emplace_back(obs.cost, obs.engineUnitId);
                if (obs.knowledgeIndex >= 0 && obs.knowledgeIndex < static_cast<int>(knowledge.units().size()) &&
                    knowledge.units()[static_cast<std::size_t>(obs.knowledgeIndex)].capturePoints > 0)
                    m_fast->hasObservedExposedCapper = true;
            }
        }
        for (int ki = 0; ki < static_cast<int>(knowledge.units().size()); ++ki)
        {
            const auto & ku = knowledge.units()[static_cast<std::size_t>(ki)];
            if (ku.carrier != KnownUnit::NO_CARRIER || ku.hpRounded <= 0 || !ku.canCapture ||
                knowledge.relation(ku.ownerId) != Relation::Allied)
                continue;
            const int mv = std::max(1, ku.movementPoints);
            m_fast->alliedCappers.push_back({ki, TilePoint{ku.x, ku.y}, mv, ku.ownerId, false, ku.capturePoints > 0});
        }
        if (m_cellCount > 0 && !m_enemyPositions.empty())
        {
            m_fast->minEnemyManhGrid.assign(m_cellCount, std::numeric_limits<std::int32_t>::max());
            std::vector<std::uint32_t> manhQueue;
            manhQueue.reserve(m_cellCount);
            for (const TilePoint ep : m_enemyPositions)
            {
                if (ep.x < 0 || ep.x >= local.width || ep.y < 0 || ep.y >= local.height) continue;
                const std::size_t idx = static_cast<std::size_t>(ep.y) * static_cast<std::size_t>(local.width) +
                    static_cast<std::size_t>(ep.x);
                if (m_fast->minEnemyManhGrid[idx] > 0)
                {
                    m_fast->minEnemyManhGrid[idx] = 0;
                    manhQueue.push_back(static_cast<std::uint32_t>(idx));
                }
            }
            for (std::size_t qh = 0; qh < manhQueue.size(); ++qh)
            {
                const std::size_t curIdx = manhQueue[qh];
                const int cx = static_cast<int>(curIdx % static_cast<std::size_t>(local.width));
                const int cy = static_cast<int>(curIdx / static_cast<std::size_t>(local.width));
                const std::int32_t nd = m_fast->minEnemyManhGrid[curIdx] + 1;
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector step = entryStep(dir);
                    const int nx = cx + step.dx;
                    const int ny = cy + step.dy;
                    if (nx < 0 || nx >= local.width || ny < 0 || ny >= local.height) continue;
                    const std::size_t nIdx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(local.width) +
                        static_cast<std::size_t>(nx);
                    if (nd < m_fast->minEnemyManhGrid[nIdx])
                    {
                        m_fast->minEnemyManhGrid[nIdx] = nd;
                        manhQueue.push_back(static_cast<std::uint32_t>(nIdx));
                    }
                }
            }
        }
        for (std::size_t propIdx = 0; propIdx < properties.size(); ++propIdx)
        {
            const auto & prop = properties[propIdx];
            const Relation rel = knowledge.relation(prop.ownerId);
            const bool isEnemyProp = prop.ownerId != NO_OWNER &&
                (knowledge.observerId() == NO_OWNER ? true : rel == Relation::Enemy);
            const bool unownedOrEnemy = prop.ownerId == NO_OWNER || isEnemyProp;
            const bool onBoard = prop.x >= 0 && prop.x < local.width && prop.y >= 0 && prop.y < local.height;
            const std::size_t pCell = onBoard
                ? (static_cast<std::size_t>(prop.y) * static_cast<std::size_t>(local.width) +
                   static_cast<std::size_t>(prop.x))
                : m_cellCount;
            if (onBoard && m_fast->propRepairMaskByCell[pCell] < 0)
                m_fast->propRepairMaskByCell[pCell] = prop.repairTypeMask;
            if (prop.capturable && prop.capturerIndex >= 0 &&
                static_cast<std::size_t>(prop.capturerIndex) < m_unitCount && prop.capturePoints > 0 &&
                m_fast->capturingPropIdxByEnemyKi[static_cast<std::size_t>(prop.capturerIndex)] < 0)
            {
                m_fast->capturingPropIdxByEnemyKi[static_cast<std::size_t>(prop.capturerIndex)] =
                    static_cast<int>(propIdx);
            }
            if (prop.capturable && unownedOrEnemy)
            {
                m_unownedProperties.push_back({prop.x, prop.y});
                if (isEnemyProp)
                    m_enemyOwnedProperties.push_back({prop.x, prop.y});
                if (prop.ownerId == NO_OWNER)
                    m_unownedNeutralProperties.push_back({prop.x, prop.y});
                if (prop.canProduce)
                    m_unownedFactories.push_back({prop.x, prop.y});
            }
            if (prop.canProduce && isEnemyProp)
            {
                const std::size_t efIdx = m_enemyFactories.size();
                m_enemyFactories.push_back({prop.x, prop.y});
                if (onBoard && efIdx < static_cast<std::size_t>(std::numeric_limits<std::int16_t>::max()))
                    m_fast->enemyFactoryIdxByCell[pCell] = static_cast<std::int16_t>(efIdx);
                if (prop.canProduceCapper)
                    m_enemyCapperFactories.push_back({prop.x, prop.y});
            }
            if (prop.canProduce && prop.ownerId == knowledge.observerId())
            {
                const std::size_t ffIdx = m_friendlyFactories.size();
                m_friendlyFactories.push_back({prop.x, prop.y});
                if (onBoard && ffIdx < static_cast<std::size_t>(std::numeric_limits<std::int8_t>::max()))
                    m_fast->friendlyFactoryIdxByCell[pCell] = static_cast<std::int8_t>(ffIdx);
                if (prop.canProduceCapper)
                    m_friendlyCapperFactories.push_back({prop.x, prop.y});
            }
            if (prop.ownerId == knowledge.observerId())
                m_friendlyRepairSites.push_back({prop.x, prop.y});
            const bool protectCapture = prop.ownerId == knowledge.observerId() || rel == Relation::Allied;
            if (prop.capturable && protectCapture)
            {
                m_ownCapturableProperties.push_back(OwnCapturableProperty{
                    .tile = {prop.x, prop.y},
                    .income = captureIncome(prop),
                    .isHq = prop.objective == ObjectiveKind::Headquarters,
                });
            }
        }
        {
            const bool anyProd = !m_friendlyFactories.empty() || !m_enemyFactories.empty() || !m_unownedFactories.empty();
            const bool anyStockIncome = std::ranges::any_of(properties, [](const PropertyFacts & p) {
                return p.incomePerTurn > 0 || p.baseIncome > 0;
            });
            const bool anyRepairOrRawProp = std::ranges::any_of(properties, [](const PropertyFacts & p) {
                return p.capturable && (p.rawIncomePerTurn > 0 || p.repairTypeMask != 0);
            });
            m_zeroFactoryRepairMode = !anyProd && !anyStockIncome && anyRepairOrRawProp;
        }
        m_local.terrainAwareFiringTile = true;
        if (m_productionModel != nullptr && m_productionModel->valid())
        {
            m_strategicBonusTiles = m_productionModel->strategicCaptureTiles();
        }
        if (m_stockContext.valid())
        {
            for (std::size_t n = 0; n < m_stockContext.nodeCount(); ++n)
            {
                if (m_stockContext.nodeOwner(n) != OwnerSign::Neutral) continue;
                const TilePoint tile = m_stockContext.nodeTile(n);
                if (tile == INVALID_TILE) continue;
                if (!m_stockContext.enemyClaimsNeutralBeforeUs(n))
                    m_deliverableNeutralProperties.push_back(tile);
            }
        }
        else
        {
            m_deliverableNeutralProperties = m_unownedNeutralProperties;
        }
        computeBreakableProfiles();
        precomputeWeaponTables();
        precomputeForwardEnemies();
        {
            const std::int32_t initH = m_stockField.horizonTurns() > 0
                ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
            auto & ov = m_fast->overmatch;
            ov.evalGen = 0;
            ov.friendlyOvermatchLoss.assign(m_unitCount, 0);
            ov.friendlyOvermatchTurn.assign(m_unitCount, initH);
            ov.friendlyConcededMask.assign(m_unitCount, 0);
            ov.enemyOvermatchLoss.assign(m_unitCount, 0);
            ov.enemyOvermatchTurn.assign(m_unitCount, initH);
            ov.enemyConcededMask.assign(m_unitCount, 0);
            ov.nodeEnemyOverrunTurn.assign(m_stockContext.valid() ? m_stockContext.nodeCount() : 0, initH);
            ov.ownPropOverrunTurn.assign(m_ownCapturableProperties.size(), initH);
            ov.uncoveredEnemyKis.reserve(m_forwardEnemies.size());
            ov.uncoveredEnemyRemHp.reserve(m_forwardEnemies.size());
            ov.uncoveredEnemyPos.reserve(m_forwardEnemies.size());
        }
        m_fast->enemyHasAsymmetricFriendly.assign(m_forwardEnemies.size(), 0);
        if (m_local.weapon || m_local.weaponSlots)
        {
            for (std::size_t ei = 0; ei < m_forwardEnemies.size(); ++ei)
            {
                const auto & fe = m_forwardEnemies[ei];
                for (int ki = 0; ki < static_cast<int>(m_unitCount); ++ki)
                {
                    const auto & fp = m_local.units[static_cast<std::size_t>(ki)];
                    if (!fp.present || fp.enemy || fp.replacementCost <= 0)
                        continue;
                    if (ki < static_cast<int>(m_knowledge.units().size()) &&
                        !m_knowledge.units()[static_cast<std::size_t>(ki)].hasWeapons)
                        continue;
                    const auto [fMinR, fMaxR] = unitAttackRange(ki);
                    (void)fMaxR;
                    if (maxWeaponBaseDamage(ki, fe.ki, fMinR) <= 0.0 &&
                        maxWeaponBaseDamage(fe.ki, ki, fe.minRange) > 0.0)
                    {
                        m_fast->enemyHasAsymmetricFriendly[ei] = 1;
                        break;
                    }
                }
            }
        }
        buildPathDistances();
        m_fast->neutralPropSwings.reserve(m_unownedNeutralProperties.size());
        for (const TilePoint p : m_unownedNeutralProperties)
            m_fast->neutralPropSwings.push_back(propertyOneTurnSwingAt(p));
        if (m_productionModel != nullptr && !m_enemyFactories.empty() && m_unitCount > 0)
        {
            m_fast->enemyFactoryCounter.resize(m_enemyFactories.size() * m_unitCount);
            for (std::size_t fi = 0; fi < m_enemyFactories.size(); ++fi)
            {
                const TilePoint f = m_enemyFactories[fi];
                for (int ki = 0; ki < static_cast<int>(m_unitCount); ++ki)
                {
                    const auto & up = m_local.units[static_cast<std::size_t>(ki)];
                    if (!up.present || up.enemy)
                        continue;
                    m_fast->enemyFactoryCounter[fi * m_unitCount + static_cast<std::size_t>(ki)] =
                        m_productionModel->bestEnemyCounterFromSite(f, ki);
                }
            }
        }
        for (const auto & bt : m_local.breakableTerrains)
        {
            if (bt.hazardActiveE0 && bt.hazardDamageSteps > 0 && !bt.hazardTiles.empty())
            {
                m_fast->hasActiveBreakableHazard = true;
                if (m_fast->hazardCellAny.empty() && m_cellCount > 0)
                    m_fast->hazardCellAny.assign(m_cellCount, 0);
                for (const TilePoint ht : bt.hazardTiles)
                {
                    if (ht.x >= 0 && ht.x < m_local.width && ht.y >= 0 && ht.y < m_local.height)
                        m_fast->hazardCellAny[static_cast<std::size_t>(ht.y) * static_cast<std::size_t>(m_local.width) +
                                              static_cast<std::size_t>(ht.x)] = 1;
                }
            }
        }
        m_actorHasSafeCandidate.assign(m_problem.actors().size(), 0);
        m_actorHasSafeStayCapture.assign(m_problem.actors().size(), 0);
        m_fast->actorEmbodiedCap.assign(m_problem.actors().size(), 0);
        m_fast->actorOrigin.assign(m_problem.actors().size(), INVALID_TILE);
        const int repairHorizon = std::max(1, m_stockField.horizonTurns());
        const bool zeroFactoryForPrecomp = m_friendlyFactories.empty();
        ContinuationKey initCapKey;
        for (std::size_t actorIdx = 0; actorIdx < m_problem.actors().size(); ++actorIdx)
        {
            const auto & member = m_problem.actors()[actorIdx];
            if (member.knowledgeUnitIndex >= 0 &&
                static_cast<std::size_t>(member.knowledgeUnitIndex) < m_unitCount)
            {
                m_fast->actorStockRowByKi[static_cast<std::size_t>(member.knowledgeUnitIndex)] = member.stockRow;
            }
            if (!member.candidates.empty() && member.knowledgeUnitIndex >= 0 &&
                static_cast<std::size_t>(member.knowledgeUnitIndex) < m_unitCount)
            {
                const TilePoint orig = member.candidates.front().source.bundle.origin;
                m_fast->actorOrigin[actorIdx] = orig;
                const MilliFunds cost = m_local.units[static_cast<std::size_t>(member.knowledgeUnitIndex)].replacementCost;
                const int dTurns = zeroFactoryForPrecomp ? 0 : deployTurnsFromFactory(member.knowledgeUnitIndex, orig);
                m_fast->actorEmbodiedCap[actorIdx] = (cost * dTurns) / repairHorizon;
            }
            const int slot = member.canonicalSlot;
            if (slot < 0 || slot >= static_cast<int>(m_actorHasSafeCandidate.size()))
                continue;
            const bool hasSafe = std::ranges::any_of(member.candidates, [](const MasterCandidate & c) {
                return c.plannable &&
                    (!c.source.replyFacts || !c.source.replyFacts->tile ||
                     c.source.replyFacts->tile->shooters.empty());
            });
            if (hasSafe)
                m_actorHasSafeCandidate[static_cast<std::size_t>(slot)] = 1;
            const int ki = member.knowledgeUnitIndex;
            const bool hasPartialCarry = ki >= 0 && ki < static_cast<int>(m_knowledge.units().size()) &&
                m_knowledge.units()[static_cast<std::size_t>(ki)].canCapture &&
                m_knowledge.units()[static_cast<std::size_t>(ki)].capturePoints > 0;
            const bool hasSafeStayCap = hasPartialCarry && std::ranges::any_of(member.candidates, [](const MasterCandidate & c) {
                return c.plannable && c.capture.has_value() && c.destination == c.origin &&
                    (!c.source.replyFacts || !c.source.replyFacts->tile ||
                     c.source.replyFacts->tile->shooters.empty());
            });
            if (hasSafeStayCap)
                m_actorHasSafeStayCapture[static_cast<std::size_t>(slot)] = 1;
            if (m_stockContext.valid() && member.stockRow != NO_STOCK_ROW &&
                member.stockRow >= 0 && static_cast<std::size_t>(member.stockRow) < m_stockContext.rowCount())
            {
                const MasterCandidate * chosenInit = nullptr;
                for (const auto & c : member.candidates)
                {
                    if (!c.plannable || !c.capture.has_value())
                        continue;
                    const bool safe = !c.source.replyFacts || !c.source.replyFacts->tile ||
                        c.source.replyFacts->tile->shooters.empty();
                    if (c.capture->turnsUntilOwned <= 0 || safe)
                    {
                        chosenInit = &c;
                        if (c.capture->turnsUntilOwned <= 0)
                            break;
                    }
                }
                if (chosenInit != nullptr)
                    initCapKey.push_back(CanonicalPlanActionKey::fromAction(
                        member.stockRow, chosenInit->destination.x, chosenInit->destination.y, true));
                else if (!member.candidates.empty())
                    initCapKey.push_back(CanonicalPlanActionKey::fromAction(
                        member.stockRow, member.candidates.front().origin.x, member.candidates.front().origin.y, false));
            }
        }
        if (m_stockContext.valid() && !initCapKey.empty())
        {
            std::sort(initCapKey.begin(), initCapKey.end());
            const auto tuned = m_stockContext.tune(initCapKey, UNIFIED_STOCK_TUNE_ROUNDS);
            m_stockTuned = true;
            if (tuned.status == ReplyStockStatus::Valid && tuned.floor.status == ReplyStockStatus::Valid)
                m_baselineFloor = tuned.floor;
            if (m_stockContext.priceVersion() == 0)
            {
                const std::vector<MilliFunds> zeroPrices(m_stockContext.nodeCount(), 0);
                m_stockContext.installPrices(zeroPrices);
            }
        }
        if (m_fast && m_stockContext.valid())
        {
            const std::size_t nodeCount = m_stockContext.nodeCount();
            m_fast->nodeNearEnemyFactory.assign(nodeCount, 0);
            for (std::size_t n = 0; n < nodeCount; ++n)
            {
                const TilePoint tile = m_stockContext.nodeTile(n);
                if (tile == INVALID_TILE)
                    continue;
                if (tile.x >= 0 && tile.x < m_local.width && tile.y >= 0 && tile.y < m_local.height)
                {
                    const std::size_t nCell = static_cast<std::size_t>(tile.y) * static_cast<std::size_t>(m_local.width) +
                        static_cast<std::size_t>(tile.x);
                    if (m_fast->nodeIndexByCell[nCell] < 0)
                        m_fast->nodeIndexByCell[nCell] = static_cast<std::int32_t>(n);
                }
                for (const TilePoint f : m_enemyCapperFactories)
                {
                    if (enemyFactoryThreatensTile(f, tile))
                    {
                        m_fast->nodeNearEnemyFactory[n] = 1;
                        break;
                    }
                }
            }
        }
        if (m_profileEnabled)
            m_profCtorNs += std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - ctorStart).count();
    }

    int UnifiedTeamEvaluator::pawnTravelGrid(const CombatPawn & pawn)
    {
        return pawn.travelGrid >= 0 ? pawn.travelGrid : pawn.grid;
    }

    std::span<const TilePoint> UnifiedTeamEvaluator::enemyPositionsFor(int ki) const
    {
        if (const auto it = m_targetableEnemiesByKi.find(ki);
            it != m_targetableEnemiesByKi.end() && !it->second.empty())
            return it->second;
        return m_enemyPositions;
    }

    std::span<const TilePoint> UnifiedTeamEvaluator::alternateFrontAnchorsFor(int ki) const
    {
        if (const auto it = m_alternateFrontAnchorsByKi.find(ki); it != m_alternateFrontAnchorsByKi.end())
            return it->second;
        return {};
    }

    int UnifiedTeamEvaluator::gridMinStepCost(int effGrid) const
    {
        if (m_fast && effGrid >= 0 && static_cast<std::size_t>(effGrid) < m_fast->gridMinStepCost.size())
            return m_fast->gridMinStepCost[static_cast<std::size_t>(effGrid)];
        return 0;
    }

    const std::vector<std::int32_t> * UnifiedTeamEvaluator::reverseTileDistField(
        int effGrid, TilePoint goal, bool allowAdjacent) const
    {
        const std::size_t goalCell = static_cast<std::size_t>(goal.y) * static_cast<std::size_t>(m_local.width) +
            static_cast<std::size_t>(goal.x);
        const std::size_t flatSlot = static_cast<std::size_t>(effGrid) * m_cellCount + goalCell;
        auto * flatTable = m_fast ? (allowAdjacent ? &m_fast->flatTileAdjDist : &m_fast->flatTileDist) : nullptr;
        if (flatTable != nullptr && flatSlot < flatTable->size() && (*flatTable)[flatSlot] != nullptr)
            return (*flatTable)[flatSlot];
        const int range = allowAdjacent ? 1 : 0;
        const PathDistKey key{effGrid, goal.x, goal.y, range, range};
        auto it = m_tilePathDistCache.find(key);
        if (it == m_tilePathDistCache.end())
        {
            it = m_tilePathDistCache.emplace(
                key, buildReversePathDistances(effGrid, std::span<const TilePoint>(&goal, 1), range, range)).first;
        }
        const std::vector<std::int32_t> * distPtr = &it->second;
        if (flatTable != nullptr && flatSlot < flatTable->size())
            (*flatTable)[flatSlot] = distPtr;
        return distPtr;
    }

    const std::vector<std::int32_t> * UnifiedTeamEvaluator::reverseRingDistField(
        int effGrid, TilePoint target, int effMin, int effMax) const
    {
        if (effMin == 1 && effMax == 1)
            return reverseTileDistField(effGrid, target, true);
        const PathDistKey key{effGrid, target.x, target.y, effMin, effMax};
        auto it = m_indirectTilePathCache.find(key);
        if (it == m_indirectTilePathCache.end())
        {
            it = m_indirectTilePathCache.emplace(
                key, buildReversePathDistances(effGrid, std::span<const TilePoint>(&target, 1), effMin, effMax)).first;
        }
        return &it->second;
    }

    void UnifiedTeamEvaluator::populateEvalSnapshot(const ReplyPassEvaluation & eval) const
    {
        if (!m_fast)
            return;
        auto & snap = m_fast->evalSnap;
        const std::uint32_t gen = snap.nextGen();
        snap.activeEval = &eval;
        for (const auto & [ki, hp] : eval.realAfterReply)
        {
            if (ki >= 0 && static_cast<std::size_t>(ki) < m_unitCount)
            {
                const std::size_t u = static_cast<std::size_t>(ki);
                snap.realAfterReplyGen[u] = gen;
                snap.realAfterReplyVal[u] = hp;
            }
        }
        for (const auto & [ki, hp] : eval.enemyAfterOwn)
        {
            if (ki >= 0 && static_cast<std::size_t>(ki) < m_unitCount)
            {
                const std::size_t u = static_cast<std::size_t>(ki);
                snap.enemyAfterOwnGen[u] = gen;
                snap.enemyAfterOwnVal[u] = hp;
            }
        }
        for (const auto & actor : eval.actors)
        {
            const int tgt = actor.ownShot.target;
            if (tgt >= 0 && static_cast<std::size_t>(tgt) < m_unitCount)
            {
                const std::size_t u = static_cast<std::size_t>(tgt);
                if (snap.enemyRealAfterOwnGen[u] != gen)
                {
                    snap.enemyRealAfterOwnGen[u] = gen;
                    snap.enemyRealAfterOwnVal[u] = actor.ownShot.targetAfter;
                }
                else
                {
                    snap.enemyRealAfterOwnVal[u] = std::min(snap.enemyRealAfterOwnVal[u], actor.ownShot.targetAfter);
                }
            }
        }
        for (const auto & [ki, hp] : eval.enemyReplyHp)
        {
            if (ki >= 0 && static_cast<std::size_t>(ki) < m_unitCount)
            {
                const std::size_t u = static_cast<std::size_t>(ki);
                snap.enemyReplyHpGen[u] = gen;
                snap.enemyReplyHpVal[u] = hp;
            }
        }
        for (const ReplyPassShot & s : eval.shots)
        {
            if (s.shooterIndex >= 0 && static_cast<std::size_t>(s.shooterIndex) < m_unitCount)
            {
                const std::size_t u = static_cast<std::size_t>(s.shooterIndex);
                if (snap.enemyFiredGen[u] != gen)
                {
                    snap.enemyFiredGen[u] = gen;
                    snap.enemyFirstFiringTile[u] = s.firingTile;
                    snap.enemyFirstValidFiringTile[u] = s.firingTile;
                }
                else if (snap.enemyFirstValidFiringTile[u] == INVALID_TILE && s.firingTile != INVALID_TILE)
                {
                    snap.enemyFirstValidFiringTile[u] = s.firingTile;
                }
                if (s.counterCapital > 0)
                {
                    if (snap.enemyE0CounterCapGen[u] != gen)
                    {
                        snap.enemyE0CounterCapGen[u] = gen;
                        snap.enemyE0CounterCapVal[u] = s.counterCapital;
                    }
                    else
                    {
                        snap.enemyE0CounterCapVal[u] += s.counterCapital;
                    }
                }
                const MilliFunds sNet = std::max<MilliFunds>(0, s.targetCapital - s.counterCapital);
                if (snap.enemyE0ShotNetGen[u] != gen)
                {
                    snap.enemyE0ShotNetGen[u] = gen;
                    snap.enemyE0ShotNetVal[u] = sNet;
                }
                else
                {
                    snap.enemyE0ShotNetVal[u] += sNet;
                }
            }
            if (s.targetKnowledge >= 0 && static_cast<std::size_t>(s.targetKnowledge) < m_unitCount)
            {
                const std::size_t t = static_cast<std::size_t>(s.targetKnowledge);
                if (snap.targetShotGen[t] != gen)
                {
                    snap.targetShotGen[t] = gen;
                    snap.targetShotCount[t] = 1;
                    snap.targetSingleShooter[t] = s.shooterIndex;
                    snap.targetFirstRealBefore[t] = s.realBefore;
                }
                else
                {
                    ++snap.targetShotCount[t];
                }
            }
        }
    }

    bool UnifiedTeamEvaluator::hasAnyExposedActiveCapper(std::span<const int> choices) const
    {
        if (m_fast && m_fast->hasObservedExposedCapper)
            return true;
        for (const auto & member : m_problem.actors())
        {
            if (member.stockRow == NO_STOCK_ROW) continue;
            const int slot = member.canonicalSlot;
            if (slot < 0 || slot >= static_cast<int>(choices.size())) continue;
            const int opt = choices[static_cast<std::size_t>(slot)];
            if (opt < 0 || opt >= static_cast<int>(member.candidates.size())) continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
            if (cand.capture.has_value() && cand.source.replyFacts && cand.source.replyFacts->tile &&
                !cand.source.replyFacts->tile->shooters.empty())
                return true;
        }
        if (!m_fast)
        {
            for (const auto & obs : m_local.observedDefenders)
            {
                if (!obs.facts || !obs.facts->tile || obs.facts->tile->shooters.empty())
                    continue;
                if (obs.knowledgeIndex >= 0 && obs.knowledgeIndex < static_cast<int>(m_knowledge.units().size()) &&
                    m_knowledge.units()[static_cast<std::size_t>(obs.knowledgeIndex)].capturePoints > 0)
                    return true;
            }
        }
        return false;
    }

    void UnifiedTeamEvaluator::fillKilledEnemiesInChoices(
        std::span<const int> choices, std::vector<std::uint8_t> & killed, bool & anyKilled) const
    {
        killed.assign(m_local.units.size(), 0);
        anyKilled = false;
        if (choices.empty() || m_enemyUnits.empty())
            return;
        if (m_fast && m_fast->killedDmgGen.size() == m_unitCount)
        {
            if (++m_fast->curKilledDmgGen == 0)
            {
                std::fill(m_fast->killedDmgGen.begin(), m_fast->killedDmgGen.end(), 0);
                m_fast->curKilledDmgGen = 1;
            }
            const std::uint32_t gen = m_fast->curKilledDmgGen;
            bool anyDmg = false;
            for (const auto & member : m_problem.actors())
            {
                const int slot = member.canonicalSlot;
                if (slot < 0 || slot >= static_cast<int>(choices.size()))
                    continue;
                const int opt = choices[static_cast<std::size_t>(slot)];
                if (opt < 0 || opt >= static_cast<int>(member.candidates.size()))
                    continue;
                const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
                if (cand.targetUnitId == NO_UNIT || isTerrainTargetId(cand.targetUnitId))
                    continue;
                const auto eIt = m_fast->enemyKiByEngineId.find(cand.targetUnitId);
                if (eIt == m_fast->enemyKiByEngineId.end())
                    continue;
                const int eKi = eIt->second;
                if (eKi < 0 || static_cast<std::size_t>(eKi) >= m_unitCount)
                    continue;
                for (const auto & comp : cand.source.bundle.components)
                {
                    if (comp.kind == ComponentKind::Fire)
                    {
                        const std::size_t u = static_cast<std::size_t>(eKi);
                        if (m_fast->killedDmgGen[u] != gen)
                        {
                            m_fast->killedDmgGen[u] = gen;
                            m_fast->killedDmgByKi[u] = comp.fire.damageSteps;
                        }
                        else
                        {
                            m_fast->killedDmgByKi[u] += comp.fire.damageSteps;
                        }
                        anyDmg = true;
                        break;
                    }
                }
            }
            if (!anyDmg)
                return;
            for (const auto & [eKi, eTile] : m_enemyUnits)
            {
                (void)eTile;
                if (eKi < 0 || static_cast<std::size_t>(eKi) >= m_unitCount)
                    continue;
                const std::size_t u = static_cast<std::size_t>(eKi);
                if (m_fast->killedDmgGen[u] != gen)
                    continue;
                const std::int32_t hpSteps = eKi < static_cast<int>(m_knowledge.units().size())
                    ? std::max(1, m_knowledge.units()[u].hpRounded)
                    : UNIT_HP_STEPS;
                if (m_fast->killedDmgByKi[u] >= hpSteps)
                {
                    killed[u] = 1;
                    anyKilled = true;
                }
            }
            return;
        }
        std::unordered_map<std::int32_t, std::int32_t> dmgByEngineId;
        dmgByEngineId.reserve(m_problem.actors().size());
        for (const auto & member : m_problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (slot < 0 || slot >= static_cast<int>(choices.size()))
                continue;
            const int opt = choices[static_cast<std::size_t>(slot)];
            if (opt < 0 || opt >= static_cast<int>(member.candidates.size()))
                continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
            if (cand.targetUnitId == NO_UNIT || isTerrainTargetId(cand.targetUnitId))
                continue;
            for (const auto & comp : cand.source.bundle.components)
            {
                if (comp.kind == ComponentKind::Fire)
                {
                    dmgByEngineId[cand.targetUnitId] += comp.fire.damageSteps;
                    break;
                }
            }
        }
        if (dmgByEngineId.empty())
            return;
        for (const auto & [eKi, eTile] : m_enemyUnits)
        {
            (void)eTile;
            if (eKi < 0 || eKi >= static_cast<int>(m_local.units.size()))
                continue;
            const std::int32_t eid = m_local.units[static_cast<std::size_t>(eKi)].engineUnitId;
            if (eid == NO_UNIT)
                continue;
            const auto it = dmgByEngineId.find(eid);
            if (it == dmgByEngineId.end())
                continue;
            const std::int32_t hpSteps = eKi < static_cast<int>(m_knowledge.units().size())
                ? std::max(1, m_knowledge.units()[static_cast<std::size_t>(eKi)].hpRounded)
                : UNIT_HP_STEPS;
            if (it->second >= hpSteps)
            {
                killed[static_cast<std::size_t>(eKi)] = 1;
                anyKilled = true;
            }
        }
    }

    std::vector<std::uint8_t> UnifiedTeamEvaluator::killedEnemiesInChoices(std::span<const int> choices) const
    {
        std::vector<std::uint8_t> killed;
        bool anyKilled = false;
        fillKilledEnemiesInChoices(choices, killed, anyKilled);
        return killed;
    }

    std::vector<TilePoint> UnifiedTeamEvaluator::liveEnemyPositionsFor(int ki, std::span<const int> choices) const
    {
        if (choices.empty())
        {
            const auto span = enemyPositionsFor(ki);
            return std::vector<TilePoint>(span.begin(), span.end());
        }
        const std::vector<std::uint8_t> killed = killedEnemiesInChoices(choices);
        const bool hasWeapons = static_cast<bool>(m_local.weapon || m_local.weaponSlots);
        const auto [minR, maxR] = unitAttackRange(ki);
        (void)maxR;
        std::vector<TilePoint> live;
        live.reserve(m_enemyUnits.size());
        for (const auto & [eKi, eTile] : m_enemyUnits)
        {
            if (eKi >= 0 && eKi < static_cast<int>(killed.size()) && killed[static_cast<std::size_t>(eKi)] != 0)
                continue;
            if (hasWeapons && ki >= 0 && ki < static_cast<int>(m_local.units.size()) &&
                maxWeaponBaseDamage(ki, eKi, minR) <= 0.0)
                continue;
            live.push_back(eTile);
        }
        if (live.empty())
        {
            for (const auto & [eKi, eTile] : m_enemyUnits)
            {
                if (eKi >= 0 && eKi < static_cast<int>(killed.size()) && killed[static_cast<std::size_t>(eKi)] != 0)
                    continue;
                live.push_back(eTile);
            }
        }
        if (live.empty())
        {
            const auto span = enemyPositionsFor(ki);
            return std::vector<TilePoint>(span.begin(), span.end());
        }
        return live;
    }

    int UnifiedTeamEvaluator::enemyPathDistance(int ki, TilePoint dest) const
    {
        if (ki >= 0 && ki < static_cast<int>(m_local.units.size()) &&
            m_local.width > 0 && m_local.height > 0 &&
            dest.x >= 0 && dest.x < m_local.width && dest.y >= 0 && dest.y < m_local.height)
        {
            if (const auto it = m_enemyPathDistByKi.find(ki); it != m_enemyPathDistByKi.end())
            {
                const std::size_t idx = static_cast<std::size_t>(dest.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(dest.x);
                if (idx < it->second->size() && (*it->second)[idx] < std::numeric_limits<std::int32_t>::max())
                    return (*it->second)[idx];
            }
        }
        return UNIFIED_UNREACHABLE_COST;
    }

    int UnifiedTeamEvaluator::repairPathDistance(int ki, TilePoint dest) const
    {
        if (ki >= 0 && ki < static_cast<int>(m_repairPathDistByKi.size()) &&
            m_local.width > 0 && m_local.height > 0 &&
            dest.x >= 0 && dest.x < m_local.width && dest.y >= 0 && dest.y < m_local.height)
        {
            const auto * distVec = m_repairPathDistByKi[static_cast<std::size_t>(ki)];
            const auto * maskVec = m_repairSiteMaskByKi[static_cast<std::size_t>(ki)];
            if (distVec == nullptr || maskVec == nullptr)
                return UNIFIED_UNREACHABLE_COST;
            const std::size_t cIdx = static_cast<std::size_t>(dest.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(dest.x);
            if (cIdx < maskVec->size() && (*maskVec)[cIdx] != 0)
                return 0;
            if (cIdx < distVec->size() && (*distVec)[cIdx] < std::numeric_limits<std::int32_t>::max())
                return (*distVec)[cIdx];
        }
        return UNIFIED_UNREACHABLE_COST;
    }

    int UnifiedTeamEvaluator::unownedPropertyPathDistance(int ki, TilePoint dest) const
    {
        const int closedDist = cachedSetPathDistance(m_unownedPropPathDistByGrid, m_unownedProperties, ki, dest);
        if (closedDist < UNIFIED_UNREACHABLE_COST || m_openPropPathDistByGrid.empty())
            return closedDist;
        if (ki >= 0 && ki < static_cast<int>(m_local.units.size()) &&
            m_local.width > 0 && m_local.height > 0 &&
            dest.x >= 0 && dest.x < m_local.width && dest.y >= 0 && dest.y < m_local.height)
        {
            const int gridId = pawnTravelGrid(m_local.units[static_cast<std::size_t>(ki)]);
            if (const auto it = m_openPropPathDistByGrid.find(gridId); it != m_openPropPathDistByGrid.end())
            {
                const std::size_t idx = static_cast<std::size_t>(dest.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(dest.x);
                if (idx < it->second.size() && it->second[idx] < std::numeric_limits<std::int32_t>::max())
                    return m_maxDist + it->second[idx];
            }
        }
        return closedDist;
    }

    int UnifiedTeamEvaluator::unownedFactoryPathDistance(int ki, TilePoint dest) const
    {
        return cachedSetPathDistance(m_unownedFactoryPathDistByGrid, m_unownedFactories, ki, dest);
    }

    int UnifiedTeamEvaluator::combatObjectivePathDistance(int ki, TilePoint dest) const
    {
        if (!m_enemyOwnedProperties.empty())
        {
            const int ed = cachedSetPathDistance(m_enemyPropPathDistByGrid, m_enemyOwnedProperties, ki, dest);
            if (ed < UNIFIED_UNREACHABLE_COST)
                return ed;
        }
        return unownedPropertyPathDistance(ki, dest);
    }

    int UnifiedTeamEvaluator::gridTileDistance(int gridId, TilePoint from, TilePoint goal, bool allowAdjacent) const
    {
        if (from == goal) return 0;
        if (allowAdjacent && manhattanDistance(from, goal) <= 1) return 0;
        const int effGrid = (gridId >= 0 && gridId < static_cast<int>(m_local.grids.size()))
            ? gridId : (!m_local.grids.empty() ? 0 : -1);
        if (effGrid < 0 || m_local.width <= 0 || m_local.height <= 0 ||
            from.x < 0 || from.x >= m_local.width || from.y < 0 || from.y >= m_local.height ||
            goal.x < 0 || goal.x >= m_local.width || goal.y < 0 || goal.y >= m_local.height)
            return UNIFIED_UNREACHABLE_COST;
        const std::vector<std::int32_t> * distPtr = reverseTileDistField(effGrid, goal, allowAdjacent);
        const std::size_t idx = static_cast<std::size_t>(from.y) * static_cast<std::size_t>(m_local.width) +
            static_cast<std::size_t>(from.x);
        if (idx < distPtr->size() && (*distPtr)[idx] < std::numeric_limits<std::int32_t>::max())
            return (*distPtr)[idx];
        return UNIFIED_UNREACHABLE_COST;
    }

    int UnifiedTeamEvaluator::tilePathDistance(int ki, TilePoint from, TilePoint goal, bool allowAdjacent) const
    {
        if (from == goal) return 0;
        const int gridId = (ki >= 0 && ki < static_cast<int>(m_local.units.size()))
            ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(ki)]) : -1;
        return gridTileDistance(gridId, from, goal, allowAdjacent);
    }

    int UnifiedTeamEvaluator::gridMoveCostForUnit(int ki, TilePoint from, TilePoint to) const
    {
        return tilePathDistance(ki, from, to, false);
    }

    bool UnifiedTeamEvaluator::enemyFactoryThreatensTile(TilePoint f, TilePoint tile) const
    {
        if (m_sampleCapperKi >= 0 && m_sampleCapperKi < static_cast<int>(m_local.units.size()))
        {
            const int move = std::max(1, m_local.units[static_cast<std::size_t>(m_sampleCapperKi)].movement);
            return tilePathDistance(m_sampleCapperKi, f, tile, true) <= move;
        }
        return false;
    }

    bool UnifiedTeamEvaluator::canSpawnReachAttack(int gridId, int moveBudget, int minRange, int maxRange,
                             TilePoint from, TilePoint target) const
    {
        const int effMin = std::max(1, minRange);
        const int effMax = std::max(effMin, maxRange);
        const int manh = manhattanDistance(from, target);
        if (manh >= effMin && manh <= effMax) return true;
        if (moveBudget <= 0) return false;
        const int effGrid = (gridId >= 0 && gridId < static_cast<int>(m_local.grids.size()))
            ? gridId : (!m_local.grids.empty() ? 0 : -1);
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
        return idx < distPtr->size() && (*distPtr)[idx] <= moveBudget;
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

    int UnifiedTeamEvaluator::indirectScreenContactCountWithKilled(
        int ownKi, TilePoint ownPos, std::span<const int> choices,
        std::span<const std::uint8_t> killed, bool anyKilled) const
    {
        const auto [minR, maxR] = unitAttackRange(ownKi);
        if (minR <= 1 || maxR < minR || m_enemyPositions.empty() ||
            (!m_local.grids.empty() &&
             (ownPos.x < 0 || ownPos.x >= m_local.width || ownPos.y < 0 || ownPos.y >= m_local.height)))
            return 0;
        std::vector<TilePoint> localLiveEnemies;
        auto & liveEnemies = m_fast ? m_fast->indLiveEnemies : localLiveEnemies;
        liveEnemies.clear();
        std::span<const TilePoint> activeEnemies = m_enemyPositions;
        bool useStaticGrid = m_fast && !m_fast->minEnemyManhGrid.empty();
        if (!choices.empty() && anyKilled)
        {
            liveEnemies.reserve(m_enemyUnits.size());
            for (const auto & [eKi, eTile] : m_enemyUnits)
            {
                if (eKi >= 0 && eKi < static_cast<int>(killed.size()) && killed[static_cast<std::size_t>(eKi)] != 0)
                    continue;
                liveEnemies.push_back(eTile);
            }
            if (!liveEnemies.empty())
            {
                activeEnemies = liveEnemies;
                useStaticGrid = false;
            }
        }
        const auto minEnemyManh = [&](TilePoint t) -> int {
            if (useStaticGrid && t.x >= 0 && t.x < m_local.width && t.y >= 0 && t.y < m_local.height)
            {
                const std::size_t idx = static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(t.x);
                if (idx < m_fast->minEnemyManhGrid.size())
                    return m_fast->minEnemyManhGrid[idx];
            }
            int best = std::numeric_limits<int>::max();
            for (const TilePoint ep : activeEnemies)
                best = std::min(best, manhattanDistance(t, ep));
            return best;
        };
        const auto sameScreeningDomain = [&](int aKi, int bKi) -> bool {
            if (aKi < 0 || aKi >= static_cast<int>(m_local.units.size()) ||
                bKi < 0 || bKi >= static_cast<int>(m_local.units.size()))
                return false;
            const auto & a = m_local.units[static_cast<std::size_t>(aKi)];
            const auto & b = m_local.units[static_cast<std::size_t>(bKi)];
            if (a.ignoresCollision || b.ignoresCollision)
                return false;
            if (a.unitType != 0 && b.unitType != 0)
            {
                const bool aNaval = (a.unitType & GameEnums::UnitType_Naval) != 0;
                const bool bNaval = (b.unitType & GameEnums::UnitType_Naval) != 0;
                return aNaval == bNaval;
            }
            return true;
        };
        const int ownEnemyManh = minEnemyManh(ownPos);
        int bestCovered = 0;
        const auto scoreScreener = [&](int sKi, TilePoint sPos) {
            if (sKi == ownKi || sPos == INVALID_TILE || sPos == ownPos)
                return;
            if (!sameScreeningDomain(ownKi, sKi))
                return;
            const auto [sMinR, sMaxR] = unitAttackRange(sKi);
            (void)sMaxR;
            if (sMinR > 1)
                return;
            const int sEnemyManh = minEnemyManh(sPos);
            if (sEnemyManh >= ownEnemyManh)
                return;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const TilePoint adj{sPos.x + step.dx, sPos.y + step.dy};
                if (adj.x < 0 || adj.x >= m_local.width || adj.y < 0 || adj.y >= m_local.height)
                    continue;
                if (manhattanDistance(ownPos, adj) < minR && minEnemyManh(adj) <= sEnemyManh)
                    return;
            }
            const int reachAhead = maxR - minR + 1;
            int covered = 0;
            for (int dy = -reachAhead; dy <= reachAhead; ++dy)
            {
                for (int dx = -reachAhead; dx <= reachAhead; ++dx)
                {
                    if (std::abs(dx) + std::abs(dy) == 0 || std::abs(dx) + std::abs(dy) > reachAhead)
                        continue;
                    const TilePoint q{sPos.x + dx, sPos.y + dy};
                    if (q.x < 0 || q.x >= m_local.width || q.y < 0 || q.y >= m_local.height)
                        continue;
                    const int d = manhattanDistance(ownPos, q);
                    if (d < minR || d > maxR)
                        continue;
                    if (minEnemyManh(q) <= sEnemyManh)
                        ++covered;
                }
            }
            bestCovered = std::max(bestCovered, covered);
        };
        if (!choices.empty())
        {
            std::vector<std::uint8_t> localSeen;
            auto & seenActor = m_fast ? m_fast->indSeenActor : localSeen;
            seenActor.assign(m_local.units.size(), 0);
            for (const auto & m : m_problem.actors())
            {
                if (m.knowledgeUnitIndex >= 0 && m.knowledgeUnitIndex < static_cast<int>(seenActor.size()))
                    seenActor[static_cast<std::size_t>(m.knowledgeUnitIndex)] = 1;
                if (m.canonicalSlot < 0 || m.canonicalSlot >= static_cast<int>(choices.size()))
                    continue;
                const int opt = choices[static_cast<std::size_t>(m.canonicalSlot)];
                if (opt < 0 || opt >= static_cast<int>(m.candidates.size()))
                    continue;
                scoreScreener(m.knowledgeUnitIndex, m.candidates[static_cast<std::size_t>(opt)].destination);
            }
            for (int uKi = 0; uKi < static_cast<int>(m_local.units.size()); ++uKi)
            {
                if (seenActor[static_cast<std::size_t>(uKi)] != 0)
                    continue;
                const auto & fp = m_local.units[static_cast<std::size_t>(uKi)];
                if (fp.present && !fp.enemy)
                    scoreScreener(uKi, fp.tile);
            }
        }
        else
        {
            for (int uKi = 0; uKi < static_cast<int>(m_local.units.size()); ++uKi)
            {
                const auto & fp = m_local.units[static_cast<std::size_t>(uKi)];
                if (fp.present && !fp.enemy)
                    scoreScreener(uKi, fp.tile);
            }
        }
        return bestCovered;
    }

    int UnifiedTeamEvaluator::indirectScreenContactCount(int ownKi, TilePoint ownPos, std::span<const int> choices) const
    {
        const auto [minR, maxR] = unitAttackRange(ownKi);
        if (minR <= 1 || maxR < minR || m_enemyPositions.empty())
            return 0;
        if (choices.empty())
            return indirectScreenContactCountWithKilled(ownKi, ownPos, choices, {}, false);
        std::vector<std::uint8_t> localKilled;
        auto & killed = m_fast ? m_fast->geoKilledScratch : localKilled;
        bool anyKilled = false;
        fillKilledEnemiesInChoices(choices, killed, anyKilled);
        return indirectScreenContactCountWithKilled(ownKi, ownPos, choices, killed, anyKilled);
    }

    bool UnifiedTeamEvaluator::isJammedInReachableBlindSpot(int ownKi, TilePoint ownPos, int minR,
                                                            std::span<const int> choices) const
    {
        if (minR <= 1 || ownKi < 0 || ownKi >= static_cast<int>(m_local.units.size()))
            return false;
        bool anyClose = false;
        for (const auto & fe : m_forwardEnemies)
        {
            if (manhattanDistance(ownPos, fe.initialTile) < minR)
            {
                anyClose = true;
                break;
            }
        }
        if (!anyClose)
            return false;
        std::vector<std::uint8_t> localKilled;
        auto & killed = m_fast ? m_fast->geoKilledScratch : localKilled;
        bool anyKilled = false;
        if (!choices.empty())
            fillKilledEnemiesInChoices(choices, killed, anyKilled);
        for (const auto & fe : m_forwardEnemies)
        {
            if (anyKilled && fe.ki >= 0 && fe.ki < static_cast<int>(killed.size()) &&
                killed[static_cast<std::size_t>(fe.ki)] != 0)
                continue;
            if (manhattanDistance(ownPos, fe.initialTile) >= minR)
                continue;
            const int eMove = fe.canMoveAndFire ? fe.move : 0;
            if (canUnitReachAttack(fe.ki, fe.initialTile, ownPos, eMove, fe.minRange, fe.maxRange) &&
                maxWeaponBaseDamage(fe.ki, ownKi, fe.minRange) > 0.0)
                return true;
        }
        return false;
    }

    bool UnifiedTeamEvaluator::isUnitConceded(int ki) const
    {
        if (ki < 0 || static_cast<std::size_t>(ki) >= m_unitCount)
            return false;
        const std::size_t u = static_cast<std::size_t>(ki);
        if (m_fast && m_fast->overmatch.evalGen != 0 &&
            u < m_fast->overmatch.friendlyConcededMask.size() &&
            m_fast->overmatch.friendlyConcededMask[u] != 0)
            return true;
        return u < m_unitOriginConceded.size() && m_unitOriginConceded[u] != 0 && !m_local.units[u].enemy;
    }

    bool UnifiedTeamEvaluator::unitCanMoveAndFire(int ki) const
    {
        if (ki >= 0 && ki < static_cast<int>(m_knowledge.units().size()))
        {
            const auto & ku = m_knowledge.units()[static_cast<std::size_t>(ki)];
            // Pure melee (1..1) can always move and fire; stationary hybrid units (e.g. Anti-Tank) have maxRange > 1.
            if (ku.minRange <= 1 && ku.maxRange <= 1)
                return true;
            return ku.canMoveAndFire;
        }
        return unitAttackRange(ki).first <= 1;
    }

    bool UnifiedTeamEvaluator::unitCanCounterOnRangeAttacks(int ki) const
    {
        if (ki >= 0 && ki < static_cast<int>(m_knowledge.units().size()))
            return m_knowledge.units()[static_cast<std::size_t>(ki)].canCounterOnRangeAttacks;
        return false;
    }

    bool UnifiedTeamEvaluator::unitCanCounterAtDistance(int defenderKi, int fireDist) const
    {
        if (fireDist <= 0)
            return false;
        const auto [dMinR, dMaxR] = unitAttackRange(defenderKi);
        if (fireDist == 1)
            return dMinR <= 1;
        return unitCanCounterOnRangeAttacks(defenderKi) && fireDist >= dMinR && fireDist <= dMaxR;
    }

    bool UnifiedTeamEvaluator::indirectCoversMeleeSquares(
        int fcKi, TilePoint indirectPos, int moveBudget, int minR, int maxR,
        TilePoint defendedTile, std::uint8_t adjMask, std::uint32_t occEnemyGen) const
    {
        if (adjMask == 0 || minR <= 1 || maxR < minR)
            return false;
        for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
        {
            if ((adjMask & static_cast<std::uint8_t>(1u << dirIdx)) == 0)
                continue;
            const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
            const TilePoint adj{defendedTile.x + step.dx, defendedTile.y + step.dy};
            if (adj.x < 0 || adj.x >= m_local.width || adj.y < 0 || adj.y >= m_local.height)
                return false;
            if (moveBudget <= 0)
            {
                const int dist = manhattanDistance(indirectPos, adj);
                if (dist < minR || dist > maxR)
                    return false;
            }
            else if (!canFriendlyReachAttackOccupied(fcKi, indirectPos, adj, moveBudget, minR, maxR, occEnemyGen))
            {
                return false;
            }
        }
        return true;
    }

    bool UnifiedTeamEvaluator::canExertZocOn(int blockerKi, int moverKi) const
    {
        if (blockerKi < 0 || blockerKi >= static_cast<int>(m_local.units.size()) ||
            moverKi < 0 || moverKi >= static_cast<int>(m_local.units.size()))
            return false;
        const auto & blocker = m_local.units[static_cast<std::size_t>(blockerKi)];
        const auto & mover = m_local.units[static_cast<std::size_t>(moverKi)];
        if (blocker.ignoresCollision || mover.ignoresCollision || blocker.tile == INVALID_TILE)
            return false;
        const int moverGrid = pawnTravelGrid(mover);
        if (moverGrid < 0 || moverGrid >= static_cast<int>(m_local.grids.size()))
            return false;
        return tileEnterable(m_local.grids[static_cast<std::size_t>(moverGrid)], blocker.tile);
    }

    bool UnifiedTeamEvaluator::canScreenCaptureTile(int helperKi, TilePoint pos, TilePoint capDest,
                              std::span<const TilePoint> firingTiles) const
    {
        const auto [minR, maxR] = unitAttackRange(helperKi);
        if (minR > 1)
        {
            if (pos == capDest)
                return false;
            if (!firingTiles.empty())
            {
                for (const TilePoint ft : firingTiles)
                {
                    const int d = manhattanDistance(pos, ft);
                    if (d >= minR && d <= maxR)
                        return true;
                }
                return false;
            }
            const int capGrid = (m_sampleCapperKi >= 0 && m_sampleCapperKi < static_cast<int>(m_local.units.size()))
                ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(m_sampleCapperKi)]) : -1;
            const MobilityCostGrid * gridPtr = (capGrid >= 0 && capGrid < static_cast<int>(m_local.grids.size()))
                ? &m_local.grids[static_cast<std::size_t>(capGrid)] : nullptr;
            // Indirects defend capDest by covering melee firing squares adjacent to capDest, not capDest itself.
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const TilePoint adj{capDest.x + step.dx, capDest.y + step.dy};
                if (adj == pos || adj.x < 0 || adj.x >= m_local.width || adj.y < 0 || adj.y >= m_local.height)
                    continue;
                if (gridPtr != nullptr && !tileEnterable(*gridPtr, adj))
                    continue;
                const int d = manhattanDistance(pos, adj);
                if (d >= minR && d <= maxR)
                    return true;
            }
            return false;
        }
        for (const TilePoint ft : firingTiles)
        {
            if (pos == ft)
                return true;
        }
        if (helperKi >= 0 && helperKi < static_cast<int>(m_local.units.size()) &&
            m_sampleCapperKi >= 0 && m_sampleCapperKi < static_cast<int>(m_local.units.size()))
        {
            const auto & helper = m_local.units[static_cast<std::size_t>(helperKi)];
            const auto & capper = m_local.units[static_cast<std::size_t>(m_sampleCapperKi)];
            if (helper.unitType != 0 && capper.unitType != 0 &&
                ((helper.unitType & GameEnums::UnitType_Naval) != 0) !=
                ((capper.unitType & GameEnums::UnitType_Naval) != 0))
            {
                return false;
            }
        }
        const int move = (helperKi >= 0 && helperKi < static_cast<int>(m_local.units.size()))
            ? std::max(1, m_local.units[static_cast<std::size_t>(helperKi)].movement) : 1;
        return tilePathDistance(helperKi, pos, capDest, true) <= move;
    }

    std::int64_t UnifiedTeamEvaluator::computeGeodesicProgress(std::span<const int> choices) const
    {
        std::int64_t progress = 0;
        std::vector<std::uint8_t> localKilled;
        auto & killed = m_fast ? m_fast->geoKilledScratch : localKilled;
        bool anyKilled = false;
        fillKilledEnemiesInChoices(choices, killed, anyKilled);

        std::vector<GeoCapperChoiceRef> localCappers;
        auto & cappers = m_fast ? m_fast->geoCappersScratch : localCappers;
        cappers.clear();
        std::uint32_t trGen = 0;
        if (!m_friendlyTransports.empty() && m_fast)
        {
            if (++m_fast->curGeoTrGen == 0)
            {
                std::fill(m_fast->geoLoadGen.begin(), m_fast->geoLoadGen.end(), 0);
                std::fill(m_fast->geoUnloadGen.begin(), m_fast->geoUnloadGen.end(), 0);
                std::fill(m_fast->geoUnloadedCargoGen.begin(), m_fast->geoUnloadedCargoGen.end(), 0);
                m_fast->curGeoTrGen = 1;
            }
            trGen = m_fast->curGeoTrGen;
            for (const auto & member : m_problem.actors())
            {
                const int slot = member.canonicalSlot;
                if (slot < 0 || slot >= static_cast<int>(choices.size())) continue;
                const int opt = choices[static_cast<std::size_t>(slot)];
                if (opt < 0 || opt >= static_cast<int>(member.candidates.size())) continue;
                const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
                if (const auto * comp = singleComponentOf(cand.source.bundle);
                    comp != nullptr && comp->kind == ComponentKind::Service)
                {
                    if (comp->service.serviceKind == ServiceActionKind::Load)
                    {
                        const int pId = comp->service.partnerUnitId;
                        if (pId >= 0 && static_cast<std::size_t>(pId) < m_fast->geoLoadGen.size())
                            m_fast->geoLoadGen[static_cast<std::size_t>(pId)] = trGen;
                    }
                    else if (comp->service.serviceKind == ServiceActionKind::Unload)
                    {
                        const int uKi = member.knowledgeUnitIndex;
                        if (uKi >= 0 && static_cast<std::size_t>(uKi) < m_fast->geoUnloadGen.size())
                            m_fast->geoUnloadGen[static_cast<std::size_t>(uKi)] = trGen;
                        const int cKi = comp->service.cargoKnowledgeIndex;
                        if (cKi >= 0 && static_cast<std::size_t>(cKi) < m_fast->geoUnloadedCargoGen.size() &&
                            comp->service.unloadTile != INVALID_TILE)
                        {
                            m_fast->geoUnloadedCargoGen[static_cast<std::size_t>(cKi)] = trGen;
                            m_fast->geoUnloadedCargoTile[static_cast<std::size_t>(cKi)] = comp->service.unloadTile;
                        }
                    }
                }
            }
        }
        const auto postChoiceAllyTile = [&](int aKi) -> TilePoint {
            for (const auto & act : m_problem.actors())
            {
                if (act.knowledgeUnitIndex != aKi)
                    continue;
                const int s = act.canonicalSlot;
                if (s >= 0 && s < static_cast<int>(choices.size()))
                {
                    const int o = choices[static_cast<std::size_t>(s)];
                    if (o >= 0 && o < static_cast<int>(act.candidates.size()))
                        return act.candidates[static_cast<std::size_t>(o)].destination;
                }
                break;
            }
            return (aKi >= 0 && aKi < static_cast<int>(m_local.units.size()))
                ? m_local.units[static_cast<std::size_t>(aKi)].tile : INVALID_TILE;
        };
        const int obsId = m_knowledge.observerId();
        for (const auto & member : m_problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (slot < 0 || slot >= static_cast<int>(choices.size())) continue;
            const int opt = choices[static_cast<std::size_t>(slot)];
            if (opt < 0 || opt >= static_cast<int>(member.candidates.size())) continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
            const int ki = member.knowledgeUnitIndex;
            const bool sameTurnLoadUnload = isTransportLoadBundle(cand.source.bundle) &&
                m_fast && trGen != 0 && ki >= 0 &&
                static_cast<std::size_t>(ki) < m_fast->geoUnloadedCargoGen.size() &&
                m_fast->geoUnloadedCargoGen[static_cast<std::size_t>(ki)] == trGen;
            const TilePoint effDest = sameTurnLoadUnload
                ? m_fast->geoUnloadedCargoTile[static_cast<std::size_t>(ki)]
                : cand.destination;
            const bool concededActor = isUnitConceded(ki);
            const auto targets = enemyPositionsFor(ki);
            if (member.stockRow == NO_STOCK_ROW)
            {
                if (isTransportLoadBundle(cand.source.bundle) && !sameTurnLoadUnload)
                    continue;
                const bool isPureTransport =
                    ki >= 0 && ki < static_cast<int>(m_local.units.size()) &&
                    m_local.units[static_cast<std::size_t>(ki)].transportCapacity &&
                    m_local.units[static_cast<std::size_t>(ki)].loadingPlace > 0 &&
                    !m_local.units[static_cast<std::size_t>(ki)].hasNativeWeapon;
                int d = UNIFIED_UNREACHABLE_COST;
                if (isPureTransport)
                {
                    const auto & trPawn = m_local.units[static_cast<std::size_t>(ki)];
                    const bool isUnloading = m_fast && trGen != 0 &&
                        static_cast<std::size_t>(ki) < m_fast->geoUnloadGen.size() &&
                        m_fast->geoUnloadGen[static_cast<std::size_t>(ki)] == trGen;
                    const bool isLoading = m_fast && trGen != 0 &&
                        static_cast<std::size_t>(ki) < m_fast->geoLoadGen.size() &&
                        m_fast->geoLoadGen[static_cast<std::size_t>(ki)] == trGen;
                    const int remainCargo = trPawn.loadedUnitCount - (isUnloading ? 1 : 0);
                    const bool loadedAfter = remainCargo > 0 || isLoading;
                    d = transportObjectivePathDistance(ki, effDest, loadedAfter);
                }
                else
                {
                    if (concededActor)
                    {
                        const auto [minR, maxR] = unitAttackRange(ki);
                        for (const TilePoint anchor : alternateFrontAnchorsFor(ki))
                            d = std::min(d, attackRingPathCost(ki, effDest, anchor, minR, maxR));
                        if (d >= UNIFIED_UNREACHABLE_COST && !m_friendlyTransports.empty())
                            d = transportObjectivePathDistance(ki, effDest);
                        if (d >= UNIFIED_UNREACHABLE_COST)
                        {
                            for (const TilePoint fac : m_friendlyFactories)
                                d = std::min(d, tilePathDistance(ki, effDest, fac, false));
                        }
                    }
                    if (d >= UNIFIED_UNREACHABLE_COST)
                    {
                        d = !targets.empty()
                            ? enemyPathDistance(ki, effDest)
                            : combatObjectivePathDistance(ki, effDest);
                    }
                    if (!concededActor && anyKilled && !targets.empty() && d == 0)
                    {
                        const auto [minR, maxR] = unitAttackRange(ki);
                        int liveMin = UNIFIED_UNREACHABLE_COST;
                        for (const auto & [eKi, eTile] : m_enemyUnits)
                        {
                            if (eKi >= 0 && eKi < static_cast<int>(killed.size()) &&
                                killed[static_cast<std::size_t>(eKi)] != 0)
                                continue;
                            if ((m_local.weapon || m_local.weaponSlots) && maxWeaponBaseDamage(ki, eKi, minR) <= 0.0)
                                continue;
                            liveMin = std::min(liveMin, attackRingPathCost(ki, effDest, eTile, minR, maxR));
                        }
                        if (liveMin < UNIFIED_UNREACHABLE_COST)
                            d = liveMin;
                    }
                    if (d >= UNIFIED_UNREACHABLE_COST && !m_friendlyTransports.empty())
                        d = transportObjectivePathDistance(ki, effDest);
                }
                // Support-capable units advance toward non-conceded needy allies first, else follow the shifting combat force.
                if (d >= UNIFIED_UNREACHABLE_COST && ki >= 0 && ki < static_cast<int>(m_local.units.size()))
                {
                    const auto & sp = m_local.units[static_cast<std::size_t>(ki)];
                    if (sp.supportsUnits || sp.autoRation)
                    {
                        int bestSafeNeedyD = UNIFIED_UNREACHABLE_COST;
                        int bestAnyNeedyD = UNIFIED_UNREACHABLE_COST;
                        int bestSafeForceD = UNIFIED_UNREACHABLE_COST;
                        for (int aKi = 0; aKi < static_cast<int>(m_local.units.size()); ++aKi)
                        {
                            if (aKi == ki)
                                continue;
                            const auto & ap = m_local.units[static_cast<std::size_t>(aKi)];
                            if (!ap.present || ap.enemy || ap.tile == INVALID_TILE)
                                continue;
                            const TilePoint aTile = postChoiceAllyTile(aKi);
                            if (aTile == INVALID_TILE)
                                continue;
                            const bool allyConceded = isUnitConceded(aKi);
                            const bool lowFuel = ap.maxFuel > 0 && ap.dailyFuelCost > 0 && ap.fuel * 2 <= ap.maxFuel;
                            const bool damaged = ap.realHp > 0.0 && ap.realHp < UNIFIED_HP_STEPS_DOUBLE;
                            bool lowAmmo = false;
                            bool hasFiniteAmmo = false;
                            for (std::size_t w = 0; w < ap.ammoByWeapon.size(); ++w)
                            {
                                if (ap.maxAmmoByWeapon[w] > 0 && ap.ammoByWeapon[w] >= 0)
                                {
                                    hasFiniteAmmo = true;
                                    if (ap.ammoByWeapon[w] * 2 <= ap.maxAmmoByWeapon[w])
                                        lowAmmo = true;
                                }
                            }
                            const int aDist = tilePathDistance(ki, effDest, aTile, true);
                            if (aDist >= UNIFIED_UNREACHABLE_COST)
                                continue;
                            if (lowFuel || damaged || lowAmmo)
                            {
                                bestAnyNeedyD = std::min(bestAnyNeedyD, aDist);
                                if (!allyConceded)
                                    bestSafeNeedyD = std::min(bestSafeNeedyD, aDist);
                            }
                            else if (!allyConceded && ap.hasNativeWeapon &&
                                     ((ap.maxFuel > 0 && ap.dailyFuelCost > 0) || hasFiniteAmmo))
                            {
                                bestSafeForceD = std::min(bestSafeForceD, aDist);
                            }
                        }
                        if (bestSafeNeedyD < UNIFIED_UNREACHABLE_COST)
                            d = bestSafeNeedyD;
                        else if (bestSafeForceD < UNIFIED_UNREACHABLE_COST)
                            d = bestSafeForceD;
                        else if (bestAnyNeedyD < UNIFIED_UNREACHABLE_COST)
                            d = bestAnyNeedyD;
                    }
                }
                // Idle killers with no reachable visible target pull toward remembered stealth enemies' last-known tiles.
                if (d >= UNIFIED_UNREACHABLE_COST && !m_local.rememberedStealthEnemies.empty() && ki >= 0)
                {
                    int bestStealthD = UNIFIED_UNREACHABLE_COST;
                    for (const auto & rs : m_local.rememberedStealthEnemies)
                    {
                        if (rs.lastSeenTile == INVALID_TILE)
                            continue;
                        if (static_cast<std::size_t>(ki) < rs.friendlyBaseDamage.size() &&
                            rs.friendlyBaseDamage[static_cast<std::size_t>(ki)] > 0.0)
                        {
                            bestStealthD = std::min(bestStealthD, tilePathDistance(ki, effDest, rs.lastSeenTile, true));
                        }
                    }
                    if (bestStealthD < UNIFIED_UNREACHABLE_COST)
                        d = bestStealthD;
                }
                const int geoDist = d < UNIFIED_UNREACHABLE_COST ? d : static_cast<int>(UNIFIED_GEO_UNREACHABLE_CAP);
                progress -= static_cast<std::int64_t>(geoDist);
                if (sameTurnLoadUnload)
                    progress -= 1;
                if (!targets.empty() && !isPureTransport)
                    progress += static_cast<std::int64_t>(
                        indirectScreenContactCountWithKilled(ki, effDest, choices, killed, anyKilled));
            }
            else if (!m_unownedProperties.empty())
            {
                if (isTransportLoadBundle(cand.source.bundle) && !sameTurnLoadUnload)
                    continue;
                if (!m_friendlyTransports.empty() && !cand.capture.has_value() &&
                    (concededActor || unownedPropertyPathDistance(ki, effDest) >= UNIFIED_UNREACHABLE_COST))
                {
                    const int trD = transportObjectivePathDistance(ki, effDest);
                    const int geoDist = trD < UNIFIED_UNREACHABLE_COST ? trD : static_cast<int>(UNIFIED_GEO_UNREACHABLE_CAP);
                    progress -= static_cast<std::int64_t>(geoDist);
                    if (sameTurnLoadUnload)
                        progress -= 1;
                }
                else
                {
                    const int mv = (ki >= 0 && ki < static_cast<int>(m_local.units.size()))
                        ? std::max(1, m_local.units[static_cast<std::size_t>(ki)].movement) : 1;
                    cappers.push_back({ki, effDest, mv, obsId, true, cand.capture.has_value()});
                    if (sameTurnLoadUnload)
                        progress -= 1;
                }
            }
            else if (!targets.empty())
            {
                if (isTransportLoadBundle(cand.source.bundle) && !sameTurnLoadUnload)
                    continue;
                int d = enemyPathDistance(ki, effDest);
                if (d >= UNIFIED_UNREACHABLE_COST && !m_friendlyTransports.empty())
                    d = transportObjectivePathDistance(ki, effDest);
                const int geoDist = d < UNIFIED_UNREACHABLE_COST ? d : static_cast<int>(UNIFIED_GEO_UNREACHABLE_CAP);
                progress -= static_cast<std::int64_t>(geoDist);
                if (sameTurnLoadUnload)
                    progress -= 1;
            }
        }
        const std::size_t ownCapperCount = cappers.size();
        if (!m_unownedProperties.empty() && ownCapperCount > 0 && m_fast)
        {
            for (const auto & ac : m_fast->alliedCappers)
                cappers.push_back(ac);
        }
        if (!cappers.empty())
        {
            if (cappers.size() == 1)
            {
                const int d = unownedPropertyPathDistance(cappers[0].ki, cappers[0].dest);
                const int geoDist = d < UNIFIED_UNREACHABLE_COST ? d : static_cast<int>(UNIFIED_GEO_UNREACHABLE_CAP);
                progress -= static_cast<std::int64_t>(geoDist);
            }
            else if (m_fast && m_fast->hasLastGeoCappers && cappers == m_fast->lastGeoCappers)
            {
                progress += m_fast->lastGeoCapperProgress;
            }
            else
            {
                // Distribute own and allied cappers 1-to-1 using exact cyclic turn-order arrival so allies do not race the same site.
                std::vector<GeoCapPropPair> localPairs;
                auto & pairs = m_fast ? m_fast->geoPairsScratch : localPairs;
                pairs.clear();
                pairs.reserve(cappers.size() * m_unownedProperties.size());
                for (std::size_t ci = 0; ci < cappers.size(); ++ci)
                {
                    const auto & cap = cappers[ci];
                    for (std::size_t pi = 0; pi < m_unownedProperties.size(); ++pi)
                    {
                        const int d = tilePathDistance(cap.ki, cap.dest, m_unownedProperties[pi], false);
                        if (d >= UNIFIED_UNREACHABLE_COST)
                            continue;
                        int round = 0;
                        if (d == 0 && cap.capturingNow)
                        {
                            round = 0;
                        }
                        else if (cap.own)
                        {
                            round = (d + cap.move - 1) / cap.move;
                        }
                        else
                        {
                            const int rawRounds = (d + cap.move - 1) / cap.move;
                            round = (cap.ownerId > obsId) ? std::max(0, rawRounds - 1) : rawRounds;
                        }
                        pairs.push_back({round, cap.ownerId, d, ci, pi});
                    }
                }
                std::ranges::sort(pairs, [](const GeoCapPropPair & a, const GeoCapPropPair & b) {
                    return std::tuple{a.arriveRound, a.turnSlot, a.dist, a.ci, a.pi} <
                        std::tuple{b.arriveRound, b.turnSlot, b.dist, b.ci, b.pi};
                });
                std::vector<std::uint8_t> localCapAssigned;
                std::vector<std::uint8_t> localPropAssigned;
                auto & capAssigned = m_fast ? m_fast->geoCapAssigned : localCapAssigned;
                auto & propAssigned = m_fast ? m_fast->geoPropAssigned : localPropAssigned;
                capAssigned.assign(cappers.size(), 0);
                propAssigned.assign(m_unownedProperties.size(), 0);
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
                        const int geoDist = d < UNIFIED_UNREACHABLE_COST ? d : static_cast<int>(UNIFIED_GEO_UNREACHABLE_CAP);
                        capperDelta -= static_cast<std::int64_t>(geoDist);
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

    std::vector<CombatFireOrder> UnifiedTeamEvaluator::buildDefaultFireOrders(std::span<const int> choices) const
    {
        struct AttackerInfo
        {
            int targetId{NO_UNIT};
            int unitId{NO_UNIT};
            MilliFunds counterCapital{0};
            std::int32_t damageSteps{0};
            bool diesToCounter{false};
        };
        std::vector<AttackerInfo> firing;
        for (const auto & member : m_problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (slot < 0 || slot >= static_cast<int>(choices.size())) continue;
            const int opt = choices[static_cast<std::size_t>(slot)];
            if (opt < 0 || opt >= static_cast<int>(member.candidates.size())) continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
            if (cand.targetUnitId == NO_UNIT) continue;
            const auto * comp = singleComponentOf(cand.source.bundle);
            MilliFunds counterCap = 0;
            std::int32_t dmgSteps = 0;
            bool dies = false;
            if (comp && comp->kind == ComponentKind::Fire)
            {
                dmgSteps = comp->fire.damageSteps;
                const bool hasKnown = member.knowledgeUnitIndex >= 0 &&
                    member.knowledgeUnitIndex < static_cast<int>(m_knowledge.units().size());
                const bool indirect = hasKnown &&
                    m_knowledge.units()[static_cast<std::size_t>(member.knowledgeUnitIndex)].minRange > 1;
                bool targetCountersRanged = false;
                if (indirect && (comp->fire.counterSteps > 0 || comp->fire.isolated.counter > 0.0))
                {
                    const int unitBound = static_cast<int>(std::min(m_knowledge.units().size(), m_local.units.size()));
                    for (int tKi = 0; tKi < unitBound; ++tKi)
                    {
                        if (m_local.units[static_cast<std::size_t>(tKi)].engineUnitId == cand.targetUnitId)
                        {
                            targetCountersRanged = unitCanCounterOnRangeAttacks(tKi);
                            break;
                        }
                    }
                }
                if ((!indirect || targetCountersRanged) &&
                    (comp->fire.counterSteps > 0 || comp->fire.isolated.counter > 0.0))
                {
                    const MilliFunds cost = member.knowledgeUnitIndex >= 0 &&
                        member.knowledgeUnitIndex < static_cast<int>(m_local.units.size())
                        ? m_local.units[static_cast<std::size_t>(member.knowledgeUnitIndex)].replacementCost
                        : cand.source.actor.replacementCost;
                    const double realHp = (member.knowledgeUnitIndex >= 0 &&
                        member.knowledgeUnitIndex < static_cast<int>(m_local.units.size()) &&
                        m_local.units[static_cast<std::size_t>(member.knowledgeUnitIndex)].realHp >= 0.0)
                        ? m_local.units[static_cast<std::size_t>(member.knowledgeUnitIndex)].realHp
                        : static_cast<double>(hasKnown
                              ? m_knowledge.units()[static_cast<std::size_t>(member.knowledgeUnitIndex)].hpRounded
                              : UNIT_HP_STEPS);
                    if (comp->fire.isolated.counter >= 0.0)
                    {
                        const double afterHp = engineHpAfterReply(realHp, engineShotDamage(comp->fire.isolated.counter));
                        counterCap = combatCapitalLoss(cost, realHp, afterHp);
                        dies = afterHp <= 0.0;
                    }
                    else
                    {
                        counterCap = bookDamage(cost, comp->fire.counterSteps);
                        const int hp = hasKnown
                            ? m_knowledge.units()[static_cast<std::size_t>(member.knowledgeUnitIndex)].hpRounded
                            : UNIT_HP_STEPS;
                        dies = hp > 0 && comp->fire.counterSteps >= hp;
                    }
                }
            }
            firing.push_back({cand.targetUnitId, member.engineUnitId, counterCap, dmgSteps, dies});
        }
        std::vector<CombatFireOrder> orders;
        if (firing.size() < 2)
            return orders;
        std::stable_sort(firing.begin(), firing.end(), [](const AttackerInfo & a, const AttackerInfo & b) {
            return a.targetId < b.targetId;
        });
        std::size_t runBegin = 0;
        while (runBegin < firing.size())
        {
            std::size_t runEnd = runBegin + 1;
            while (runEnd < firing.size() && firing[runEnd].targetId == firing[runBegin].targetId)
                ++runEnd;
            if (runEnd - runBegin >= 2)
            {
                std::stable_sort(
                    firing.begin() + static_cast<std::ptrdiff_t>(runBegin),
                    firing.begin() + static_cast<std::ptrdiff_t>(runEnd),
                    [](const AttackerInfo & a, const AttackerInfo & b) {
                        const bool aDraws = a.counterCapital > 0;
                        const bool bDraws = b.counterCapital > 0;
                        if (aDraws != bDraws) return !aDraws;
                        if (a.diesToCounter != b.diesToCounter) return !a.diesToCounter;
                        if (aDraws && bDraws)
                        {
                            const std::int64_t aEff = static_cast<std::int64_t>(a.damageSteps) * b.counterCapital;
                            const std::int64_t bEff = static_cast<std::int64_t>(b.damageSteps) * a.counterCapital;
                            if (aEff != bEff) return aEff > bEff;
                        }
                        if (a.damageSteps != b.damageSteps) return a.damageSteps > b.damageSteps;
                        if (a.counterCapital != b.counterCapital) return a.counterCapital < b.counterCapital;
                        return a.unitId < b.unitId;
                    });
                for (std::size_t i = runBegin; i + 1 < runEnd; ++i)
                    orders.push_back(CombatFireOrder{firing[i].unitId, firing[i + 1].unitId});
            }
            runBegin = runEnd;
        }
        return orders;
    }

    UnifiedTeamScore UnifiedTeamEvaluator::evaluate(std::span<const int> choices, const UnifiedTeamScore * pruneFloor,
                              ReplyPassEvaluation * economicOut,
                              std::span<const CombatFireOrder> fireOrdersOverride,
                              bool useDefaultFireOrders)
    {
        UnifiedTeamScore summary;
        const std::vector<CombatFireOrder> defaultOrders = (fireOrdersOverride.empty() && useDefaultFireOrders)
            ? buildDefaultFireOrders(choices) : std::vector<CombatFireOrder>{};
        const std::span<const CombatFireOrder> activeFireOrders = !fireOrdersOverride.empty()
            ? fireOrdersOverride : std::span<const CombatFireOrder>(defaultOrders);
        bool geoComputed = false;
        std::int64_t cachedGeoProgress = 0;
        const auto getGeoProgress = [&]() -> std::int64_t {
            if (!geoComputed)
            {
                const auto gStart = m_profileEnabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                cachedGeoProgress = computeGeodesicProgress(choices);
                if (m_profileEnabled)
                    m_profGeoNs += std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - gStart).count();
                geoComputed = true;
            }
            return cachedGeoProgress;
        };
        std::int32_t abandonedCapPts = 0;
        for (const auto & member : m_problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (slot < 0 || slot >= static_cast<int>(choices.size())) continue;
            const int ki = member.knowledgeUnitIndex;
            if (ki < 0 || ki >= static_cast<int>(m_knowledge.units().size())) continue;
            const auto & known = m_knowledge.units()[static_cast<std::size_t>(ki)];
            if (known.capturePoints <= 0) continue;
            const int opt = choices[static_cast<std::size_t>(slot)];
            if (opt < 0 || opt >= static_cast<int>(member.candidates.size())) continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
            if (cand.destination != cand.origin || !cand.capture.has_value())
                abandonedCapPts += known.capturePoints;
        }
        const auto priorPolicy = m_local.policy;
        const int priorTarget = m_local.replyTarget;
        const int priorShooter = m_local.containShooter;
        const auto priorFrom = m_local.containFrom;
        auto * const priorWorkLeft = m_local.workLeft;
        const auto restore = qScopeGuard([&] {
            m_local.policy = priorPolicy;
            m_local.replyTarget = priorTarget;
            m_local.containShooter = priorShooter;
            m_local.containFrom = priorFrom;
            m_local.workLeft = priorWorkLeft;
            if (m_fast)
                m_fast->evalSnap.activeEval = nullptr;
        });
        m_local.containShooter = NO_UNIT;
        m_local.containFrom = INVALID_TILE;
        m_local.workLeft = &m_work;

        std::vector<std::pair<TacticalReply, int>> localPolicies;
        auto & policies = m_fast ? m_fast->policiesScratch : localPolicies;
        policies.clear();
        policies.emplace_back(TacticalReply::Economic, NO_UNIT);
        std::vector<std::pair<MilliFunds, int>> localRanked;
        auto & rankedExposed = m_fast ? m_fast->exposedRankedScratch : localRanked;
        rankedExposed.clear();
        bool anyExposedCapper = m_fast && m_fast->hasObservedExposedCapper;
        for (const auto & member : m_problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (slot < 0 || slot >= static_cast<int>(choices.size())) continue;
            const int opt = choices[static_cast<std::size_t>(slot)];
            if (opt < 0 || opt >= static_cast<int>(member.candidates.size())) continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
            if (!cand.source.replyFacts || !cand.source.replyFacts->tile ||
                cand.source.replyFacts->tile->shooters.empty())
                continue;
            const int ki = member.knowledgeUnitIndex;
            if (ki < 0 || ki >= static_cast<int>(m_local.units.size())) continue;
            if (member.stockRow != NO_STOCK_ROW)
                anyExposedCapper = true;
            rankedExposed.emplace_back(m_local.units[static_cast<std::size_t>(ki)].replacementCost, member.engineUnitId);
        }
        if (m_fast)
        {
            for (const auto & entry : m_fast->observedExposedUnits)
                rankedExposed.push_back(entry);
        }
        else
        {
            for (const auto & obs : m_local.observedDefenders)
            {
                if (obs.facts && obs.facts->tile && !obs.facts->tile->shooters.empty())
                {
                    if (obs.stockRow != NO_STOCK_ROW)
                        anyExposedCapper = true;
                    rankedExposed.emplace_back(obs.cost, obs.engineUnitId);
                }
            }
        }
        if (!rankedExposed.empty())
        {
            std::stable_sort(rankedExposed.begin(), rankedExposed.end(), [](const auto & a, const auto & b) {
                return a.first != b.first ? a.first > b.first : a.second < b.second;
            });
            if (hasAnyExposedActiveCapper(choices))
            {
                policies.emplace_back(TacticalReply::InterruptCapture, NO_UNIT);
                policies.emplace_back(TacticalReply::ArmorAndInfantry, NO_UNIT);
            }
            else if (anyExposedCapper)
            {
                policies.emplace_back(TacticalReply::ArmorAndInfantry, NO_UNIT);
            }
            for (const auto & [cost, uid] : rankedExposed)
            {
                (void)cost;
                policies.emplace_back(TacticalReply::TargetUnit, uid);
            }
        }
        if (pruneFloor && pruneFloor->valid && pruneFloor->bindingPolicy != TacticalReply::Economic)
        {
            for (std::size_t pi = 1; pi < policies.size(); ++pi)
            {
                if (policies[pi].first == pruneFloor->bindingPolicy &&
                    policies[pi].second == pruneFloor->bindingTargetUnit)
                {
                    if (pi > 1)
                        std::rotate(policies.begin() + 1, policies.begin() + static_cast<std::ptrdiff_t>(pi),
                                    policies.begin() + static_cast<std::ptrdiff_t>(pi + 1));
                    break;
                }
            }
        }

        const auto sameEvalOutcome = [](const ReplyPassEvaluation & a, const ReplyPassEvaluation & b) {
            return a.enemyWaiting == b.enemyWaiting &&
                a.shots == b.shots &&
                a.enemyReplyHp == b.enemyReplyHp &&
                a.enemyAfterOwn == b.enemyAfterOwn &&
                a.realAfterReply == b.realAfterReply &&
                a.combatLocations == b.combatLocations &&
                a.afterReply == b.afterReply &&
                a.actors == b.actors;
        };
        struct CachedPolicyOutcome
        {
            ReplyPassEvaluation eval;
            UnifiedTeamScore score;
        };
        std::vector<CachedPolicyOutcome> cachedOutcomes;
        cachedOutcomes.reserve(policies.size());

        PreparedReplyPassPlan prepared;
        bool hasPrepared = false;
        bool hasAny = false;
        for (const auto & [policy, targetId] : policies)
        {
            pumpUiEventsIfDue();
            if (m_work < m_replayTariff) return UnifiedTeamScore{};
            m_work -= m_replayTariff;
            ++m_evals;
            m_local.policy = policy;
            m_local.replyTarget = targetId;
            const auto t0 = m_profileEnabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            if (!hasPrepared)
            {
                prepared = prepareReplyPassPlan(
                    m_problem, choices, m_actingBoard, {}, activeFireOrders, economicOut != nullptr);
                hasPrepared = true;
                if (!prepared.ready() || !prepared.replay.valid() || !prepared.replay.complete())
                {
                    if (m_profileEnabled)
                        m_profReplyNs += std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - t0).count();
                    return UnifiedTeamScore{};
                }
            }
            auto eval = finishReplyPassPlan(
                prepared, m_problem, m_actingBoard, policy == TacticalReply::Economic && economicOut != nullptr);
            if (m_profileEnabled)
                m_profReplyNs += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
            if (!eval.valued())
                return UnifiedTeamScore{};
            if (policy == TacticalReply::Economic && economicOut)
                *economicOut = eval;

            std::optional<UnifiedTeamScore> reusedScore;
            for (const auto & cached : cachedOutcomes)
            {
                if (sameEvalOutcome(cached.eval, eval))
                {
                    reusedScore = cached.score;
                    reusedScore->bindingPolicy = policy;
                    reusedScore->bindingTargetUnit = targetId;
                    if (m_profileEnabled) ++m_profReused;
                    break;
                }
            }
            UnifiedTeamScore point;
            if (reusedScore.has_value())
            {
                point = *reusedScore;
            }
            else
            {
                populateEvalSnapshot(eval);
                auto tick = [&]() {
                    return m_profileEnabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                };
                auto addNs = [&](std::int64_t & acc, std::chrono::steady_clock::time_point start) {
                    if (m_profileEnabled)
                        acc += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
                };
                if (m_profileEnabled) ++m_profScored;
                auto ts = tick();
                auto hqRank = m_hqRankFn(eval);
                addNs(m_profHqNs, ts);
                if (!hqRank) return UnifiedTeamScore{};
                ts = tick();
                const auto baseRealized = computeUnifiedRealizedMaterial(eval);
                addNs(m_profRealizedNs, ts);
                if (!baseRealized) return UnifiedTeamScore{};
                ts = tick();
                const auto vacateRes = computeVacateRetaliationLoss(eval);
                addNs(m_profVacateNs, ts);
                ts = tick();
                const auto f1Result = computeF1RetaliationValue(eval, vacateRes.kills, vacateRes.strikes);
                addNs(m_profF1Ns, ts);
                // Recompute vacate loss under F1 deterrence so prevented screen kills do not charge phantom breakthroughs.
                MilliFunds detVacateLoss = vacateRes.totalLoss;
                std::vector<int> detVacateKills = vacateRes.kills;
                MilliFunds detF1Minimax = f1Result.minimaxTotal;
                if (!f1Result.deterredShooters.empty() && vacateRes.totalLoss > 0)
                {
                    ts = tick();
                    const auto detVacate = computeVacateRetaliationLoss(eval, f1Result.deterredShooters);
                    addNs(m_profVacateNs, ts);
                    if (detVacate.totalLoss != vacateRes.totalLoss || detVacate.kills != vacateRes.kills)
                    {
                        detVacateLoss = detVacate.totalLoss;
                        detVacateKills = detVacate.kills;
                        if (detVacate.strikes.empty())
                        {
                            detF1Minimax = f1Result.shotsMinimaxTotal;
                        }
                        else
                        {
                            ts = tick();
                            detF1Minimax = computeF1RetaliationValue(
                                eval, detVacate.kills, detVacate.strikes).minimaxTotal;
                            addNs(m_profF1Ns, ts);
                        }
                    }
                }
                MilliFunds realized = *baseRealized;
                if (!RelativeStockDetail::checkedSubtract(realized, detVacateLoss) ||
                    !RelativeStockDetail::checkedAdd(realized, detF1Minimax))
                    return UnifiedTeamScore{};

                ts = tick();
                MilliFunds forwardCov = computeForwardBoardCoverageValue(eval, &f1Result, detVacateKills);
                addNs(m_profFwdCovNs, ts);
                ts = tick();
                MilliFunds postStock = cachedPostReplyStock(eval, detVacateKills, f1Result.deterredShooters);
                addNs(m_profStockNs, ts);
                ts = tick();
                const MilliFunds baseDenial = computeEnemyDenial(eval);
                addNs(m_profDenialNs, ts);
                ts = tick();
                MilliFunds f1CapRescue = 0;
                auto [hqCaptureSafe, ownRisk] = computeOwnPropertyCaptureRisk(eval, detVacateKills, &f1CapRescue);
                addNs(m_profOwnRiskNs, ts);
                MilliFunds denial = baseDenial;
                if (!RelativeStockDetail::checkedAdd(denial, f1CapRescue))
                    return UnifiedTeamScore{};
                const MilliFunds detOwnRisk = ownRisk;
                const MilliFunds detDenial = denial;
                if (!hqCaptureSafe && std::get<0>(*hqRank) != TerminalClass::ForcedLoss)
                {
                    if (std::get<0>(*hqRank) != TerminalClass::ForcedWin)
                        std::get<0>(*hqRank) = TerminalClass::ForcedLoss;
                }
                ts = tick();
                const MilliFunds baseFollowupTrapLoss = computeFollowupTrapLoss(eval, detVacateKills);
                MilliFunds trapLoss = baseFollowupTrapLoss;
                if (!RelativeStockDetail::checkedAdd(
                        trapLoss, computeRememberedStealthRisk(eval, detVacateKills, f1Result.deterredShooters)))
                    return UnifiedTeamScore{};
                addNs(m_profTrapNs, ts);
                ts = tick();
                const int buildSlots = m_buildSlotsFn(eval);
                MilliFunds factoryVal = computeProductionOpenSiteValue(eval, f1Result.deterredShooters);
                addNs(m_profFactoryNs, ts);
                ts = tick();
                const MilliFunds repairVal = computeRepairValue(eval, detVacateKills, f1Result.deterredShooters);
                const MilliFunds breakableVal = computeBreakableTerrainValue(eval);
                addNs(m_profRepairBrkNs, ts);
                ts = tick();
                MilliFunds transportVal = computeTransportContinuationValue(
                    eval, detVacateKills, f1Result.deterredShooters);
                addNs(m_profTransportNs, ts);
                const MilliFunds stealthRevealVal = computeStealthRevealValue(
                    eval, detVacateKills, f1Result.deterredShooters);
                if (!RelativeStockDetail::checkedAdd(forwardCov, stealthRevealVal))
                    return UnifiedTeamScore{};

                MilliFunds econTotal = realized;
                if (!RelativeStockDetail::checkedAdd(econTotal, postStock) ||
                    !RelativeStockDetail::checkedAdd(econTotal, forwardCov) ||
                    !RelativeStockDetail::checkedAdd(econTotal, denial) ||
                    !RelativeStockDetail::checkedSubtract(econTotal, ownRisk) ||
                    !RelativeStockDetail::checkedSubtract(econTotal, trapLoss) ||
                    !RelativeStockDetail::checkedAdd(econTotal, factoryVal) ||
                    !RelativeStockDetail::checkedAdd(econTotal, repairVal) ||
                    !RelativeStockDetail::checkedAdd(econTotal, breakableVal) ||
                    !RelativeStockDetail::checkedAdd(econTotal, transportVal))
                    return UnifiedTeamScore{};

                if (!f1Result.deterredShooters.empty())
                {
                    F1RetaliationResult execF1;
                    execF1.total = f1Result.total;
                    execF1.minimaxTotal = f1Result.total;
                    execF1.enemyAfterF1 = f1Result.executedEnemyAfterF1;
                    execF1.usedFriendlies = f1Result.executedUsedFriendlies;
                    execF1.friendlyNextPos = f1Result.executedFriendlyNextPos;
                    MilliFunds realizedExec = *baseRealized;
                    if (!RelativeStockDetail::checkedSubtract(realizedExec, vacateRes.totalLoss) ||
                        !RelativeStockDetail::checkedAdd(realizedExec, f1Result.total))
                        return UnifiedTeamScore{};
                    MilliFunds forwardCovExec = computeForwardBoardCoverageValue(eval, &execF1, vacateRes.kills);
                    const MilliFunds postStockExec = cachedPostReplyStock(eval, vacateRes.kills);
                    if (!RelativeStockDetail::checkedAdd(
                            forwardCovExec, computeStealthRevealValue(eval, vacateRes.kills)))
                        return UnifiedTeamScore{};
                    const MilliFunds repairValExec = computeRepairValue(eval, vacateRes.kills);
                    ts = tick();
                    const MilliFunds transportValExec = computeTransportContinuationValue(eval, vacateRes.kills);
                    addNs(m_profTransportNs, ts);
                    const MilliFunds factoryValExec = computeProductionOpenSiteValue(eval);
                    MilliFunds ownRiskExec = ownRisk;
                    MilliFunds denialExec = denial;
                    MilliFunds trapLossExec = baseFollowupTrapLoss;
                    if (detVacateKills != vacateRes.kills)
                    {
                        MilliFunds execF1CapRescue = 0;
                        const auto [hqExecSafe, execRisk] = computeOwnPropertyCaptureRisk(
                            eval, vacateRes.kills, &execF1CapRescue);
                        (void)hqExecSafe;
                        ownRiskExec = execRisk;
                        denialExec = baseDenial;
                        if (!RelativeStockDetail::checkedAdd(denialExec, execF1CapRescue))
                            return UnifiedTeamScore{};
                        trapLossExec = computeFollowupTrapLoss(eval, vacateRes.kills);
                    }
                    if (!RelativeStockDetail::checkedAdd(
                            trapLossExec, computeRememberedStealthRisk(eval, vacateRes.kills)))
                        return UnifiedTeamScore{};
                    MilliFunds econExec = realizedExec;
                    if (!RelativeStockDetail::checkedAdd(econExec, postStockExec) ||
                        !RelativeStockDetail::checkedAdd(econExec, forwardCovExec) ||
                        !RelativeStockDetail::checkedAdd(econExec, denialExec) ||
                        !RelativeStockDetail::checkedSubtract(econExec, ownRiskExec) ||
                        !RelativeStockDetail::checkedSubtract(econExec, trapLossExec) ||
                        !RelativeStockDetail::checkedAdd(econExec, factoryValExec) ||
                        !RelativeStockDetail::checkedAdd(econExec, repairValExec) ||
                        !RelativeStockDetail::checkedAdd(econExec, breakableVal) ||
                        !RelativeStockDetail::checkedAdd(econExec, transportValExec))
                        return UnifiedTeamScore{};
                    if (econExec < econTotal)
                    {
                        econTotal = econExec;
                        realized = realizedExec;
                        postStock = postStockExec;
                        forwardCov = forwardCovExec;
                        denial = denialExec;
                        ownRisk = ownRiskExec;
                        factoryVal = factoryValExec;
                        transportVal = transportValExec;
                    }
                    if (!f1Result.deterredCapShooters.empty() &&
                        f1Result.deterredCapShooters.size() < f1Result.deterredShooters.size())
                    {
                        std::vector<int> nonCapDeterred;
                        nonCapDeterred.reserve(f1Result.deterredShooters.size());
                        for (const int ds : f1Result.deterredShooters)
                        {
                            if (std::ranges::find(f1Result.deterredCapShooters, ds) == f1Result.deterredCapShooters.end())
                                nonCapDeterred.push_back(ds);
                        }
                        F1RetaliationResult capF1;
                        capF1.deterredShooters = nonCapDeterred;
                        capF1.enemyAfterF1 = f1Result.enemyAfterF1;
                        capF1.usedFriendlies = f1Result.usedFriendlies;
                        capF1.friendlyNextPos = f1Result.friendlyNextPos;
                        MilliFunds capMinimax = detF1Minimax;
                        for (const int cs : f1Result.deterredCapShooters)
                        {
                            const MilliFunds e0R = f1Result.deterredE0RealizedByShooter.contains(cs)
                                ? f1Result.deterredE0RealizedByShooter.at(cs) : 0;
                            const MilliFunds f1N = f1Result.deterredF1NetByShooter.contains(cs)
                                ? f1Result.deterredF1NetByShooter.at(cs) : 0;
                            if (!RelativeStockDetail::checkedSubtract(capMinimax, e0R) ||
                                !RelativeStockDetail::checkedAdd(capMinimax, f1N))
                                return UnifiedTeamScore{};
                            if (const auto it = f1Result.executedEnemyAfterF1.find(cs);
                                it != f1Result.executedEnemyAfterF1.end())
                            {
                                capF1.enemyAfterF1[cs] = it->second;
                            }
                            if (const auto itR = f1Result.deterredRetaliatorByShooter.find(cs);
                                itR != f1Result.deterredRetaliatorByShooter.end())
                            {
                                capF1.usedFriendlies.push_back(itR->second);
                                if (const auto itD = f1Result.deterredRetDestByShooter.find(cs);
                                    itD != f1Result.deterredRetDestByShooter.end())
                                {
                                    capF1.friendlyNextPos[itR->second] = itD->second;
                                }
                            }
                        }
                        MilliFunds capVacateLoss = vacateRes.totalLoss;
                        std::vector<int> capVacateKills = vacateRes.kills;
                        if (!nonCapDeterred.empty() && vacateRes.totalLoss > 0)
                        {
                            const auto cVac = computeVacateRetaliationLoss(eval, nonCapDeterred);
                            capVacateLoss = cVac.totalLoss;
                            capVacateKills = cVac.kills;
                        }
                        MilliFunds realizedCap = *baseRealized;
                        if (!RelativeStockDetail::checkedSubtract(realizedCap, capVacateLoss) ||
                            !RelativeStockDetail::checkedAdd(realizedCap, capMinimax))
                            return UnifiedTeamScore{};
                        MilliFunds forwardCovCap = computeForwardBoardCoverageValue(eval, &capF1, capVacateKills);
                        const MilliFunds postStockCap = cachedPostReplyStock(eval, capVacateKills, nonCapDeterred);
                        if (!RelativeStockDetail::checkedAdd(
                                forwardCovCap, computeStealthRevealValue(eval, capVacateKills, nonCapDeterred)))
                            return UnifiedTeamScore{};
                        const MilliFunds repairValCap = computeRepairValue(eval, capVacateKills, nonCapDeterred);
                        const MilliFunds transportValCap = computeTransportContinuationValue(
                            eval, capVacateKills, nonCapDeterred);
                        const MilliFunds factoryValCap = computeProductionOpenSiteValue(eval, nonCapDeterred);
                        MilliFunds ownRiskCap = detOwnRisk;
                        MilliFunds denialCap = detDenial;
                        MilliFunds trapLossCap = baseFollowupTrapLoss;
                        if (capVacateKills != detVacateKills)
                        {
                            MilliFunds capF1CapRescue = 0;
                            const auto [hqCapSafe, cRisk] = computeOwnPropertyCaptureRisk(
                                eval, capVacateKills, &capF1CapRescue);
                            (void)hqCapSafe;
                            ownRiskCap = cRisk;
                            denialCap = baseDenial;
                            if (!RelativeStockDetail::checkedAdd(denialCap, capF1CapRescue))
                                return UnifiedTeamScore{};
                            trapLossCap = computeFollowupTrapLoss(eval, capVacateKills);
                        }
                        if (!RelativeStockDetail::checkedAdd(
                                trapLossCap, computeRememberedStealthRisk(eval, capVacateKills, nonCapDeterred)))
                            return UnifiedTeamScore{};
                        MilliFunds econCap = realizedCap;
                        if (!RelativeStockDetail::checkedAdd(econCap, postStockCap) ||
                            !RelativeStockDetail::checkedAdd(econCap, forwardCovCap) ||
                            !RelativeStockDetail::checkedAdd(econCap, denialCap) ||
                            !RelativeStockDetail::checkedSubtract(econCap, ownRiskCap) ||
                            !RelativeStockDetail::checkedSubtract(econCap, trapLossCap) ||
                            !RelativeStockDetail::checkedAdd(econCap, factoryValCap) ||
                            !RelativeStockDetail::checkedAdd(econCap, repairValCap) ||
                            !RelativeStockDetail::checkedAdd(econCap, breakableVal) ||
                            !RelativeStockDetail::checkedAdd(econCap, transportValCap))
                            return UnifiedTeamScore{};
                        if (econCap < econTotal)
                        {
                            econTotal = econCap;
                            realized = realizedCap;
                            postStock = postStockCap;
                            forwardCov = forwardCovCap;
                            denial = denialCap;
                            ownRisk = ownRiskCap;
                            factoryVal = factoryValCap;
                            transportVal = transportValCap;
                        }
                    }
                }

                point.valid = true;
                point.worstHqRank = *hqRank;
                point.worstEconomicValue = econTotal;
                point.abandonedCapturePoints = abandonedCapPts;
                point.geodesicProgress = 0;
                point.realizedMaterial = realized;
                point.postReplyStock = postStock;
                point.forwardCoverage = forwardCov;
                point.enemyDenial = denial;
                point.ownCaptureRisk = ownRisk;
                point.factoryValue = factoryVal;
                point.transportValue = transportVal;
                point.affordableBuildSlots = buildSlots;
                point.bindingPolicy = policy;
                point.bindingTargetUnit = targetId;
                if (m_fast)
                    m_fast->evalSnap.activeEval = nullptr;
                cachedOutcomes.push_back({std::move(eval), point});
            }

            // Worst-case over policies is <= every individual policy; exact pruning without forcing geodesic work.
            if (pruneFloor && pruneFloor->valid)
            {
                const auto pointPrefix = std::tuple{
                    std::get<0>(point.worstHqRank), point.worstEconomicValue, -point.abandonedCapturePoints};
                const auto floorPrefix = std::tuple{
                    std::get<0>(pruneFloor->worstHqRank), pruneFloor->worstEconomicValue, -pruneFloor->abandonedCapturePoints};
                if (pointPrefix < floorPrefix ||
                    (pointPrefix == floorPrefix && getGeoProgress() <= pruneFloor->geodesicProgress))
                {
                    ++m_pruned;
                    return UnifiedTeamScore{};
                }
            }
            if (!hasAny || summary.strictlyBetterThan(point))
            {
                summary = point;
                hasAny = true;
            }
        }
        if (hasAny)
            summary.geodesicProgress = getGeoProgress();
        return summary;
    }

    void UnifiedTeamEvaluator::refreshStockBaseline(const ReplyPassEvaluation & eval)
    {
        if (!m_stockContext.valid())
            return;
        const auto tuned = m_stockContext.tune(eval.afterReply, UNIFIED_STOCK_TUNE_ROUNDS);
        m_stockTuned = true;
        if (tuned.status == ReplyStockStatus::Valid && tuned.floor.status == ReplyStockStatus::Valid)
        {
            m_baselineFloor = tuned.floor;
            m_seqStockCache.clear();
            if (m_fast)
                m_fast->seqStockCache.clear();
        }
    }

    MilliFunds UnifiedTeamEvaluator::testVacateRetaliationLoss(const ReplyPassEvaluation & eval) const
    {
        return computeVacateRetaliationLoss(eval).totalLoss;
    }

    F1RetaliationResult UnifiedTeamEvaluator::testF1RetaliationResult(const ReplyPassEvaluation & eval) const
    {
        return computeF1RetaliationValue(eval);
    }

    MilliFunds UnifiedTeamEvaluator::testProductionOpenSiteValue(const ReplyPassEvaluation & eval) const
    {
        return computeProductionOpenSiteValue(eval);
    }

    int UnifiedTeamEvaluator::testEnemyPathDistance(int ki, TilePoint dest) const
    {
        return enemyPathDistance(ki, dest);
    }

    MilliFunds UnifiedTeamEvaluator::testBreakableTerrainValue(const ReplyPassEvaluation & eval) const
    {
        return computeBreakableTerrainValue(eval);
    }

    std::vector<std::uint8_t> UnifiedTeamEvaluator::testComputeBlockedStockNodes(const ReplyPassEvaluation & eval) const
    {
        return computeBlockedStockNodes(eval);
    }

    std::pair<bool, MilliFunds> UnifiedTeamEvaluator::testOwnPropertyCaptureRisk(const ReplyPassEvaluation & eval) const
    {
        return computeOwnPropertyCaptureRisk(eval);
    }

    std::int64_t UnifiedTeamEvaluator::testComputeGeodesicProgress(std::span<const int> choices) const
    {
        return computeGeodesicProgress(choices);
    }

    MilliFunds UnifiedTeamEvaluator::breakableTerrainStake(int targetId) const
    {
        const auto it = m_breakableProfiles.find(targetId);
        if (it == m_breakableProfiles.end() || it->second.surplusByBreachDelay.empty())
            return 0;
        return it->second.surplusByBreachDelay.front();
    }

    std::int32_t UnifiedTeamEvaluator::breakableTerrainHpSteps(int targetId) const
    {
        const auto it = m_breakableProfiles.find(targetId);
        return it == m_breakableProfiles.end() ? UNIT_HP_STEPS : it->second.initialHpSteps;
    }

    bool UnifiedTeamEvaluator::canMoverReachFiringSquare(int moverKi, TilePoint from, TilePoint sq, int moveBudget,
                                   std::uint32_t occGen, TilePoint ignoredTile,
                                   const std::vector<std::uint32_t> & genGrid,
                                   const std::vector<int> & kiGrid) const
    {
        if (m_local.width <= 0 || m_local.height <= 0 ||
            from.x < 0 || from.x >= m_local.width || from.y < 0 || from.y >= m_local.height ||
            sq.x < 0 || sq.x >= m_local.width || sq.y < 0 || sq.y >= m_local.height)
            return false;
        if (from == sq)
            return true;
        const std::size_t sqIdx = static_cast<std::size_t>(sq.y) * static_cast<std::size_t>(m_local.width) +
            static_cast<std::size_t>(sq.x);
        if (occGen != 0 && genGrid[sqIdx] == occGen && sq != ignoredTile)
            return false;
        if (moveBudget <= 0)
            return false;
        const int gridId = (moverKi >= 0 && moverKi < static_cast<int>(m_local.units.size()))
            ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(moverKi)]) : -1;
        const int effGrid = (gridId >= 0 && gridId < static_cast<int>(m_local.grids.size()))
            ? gridId : (!m_local.grids.empty() ? 0 : -1);
        if (effGrid < 0)
            return false;
        const int minStep = gridMinStepCost(effGrid);
        if (minStep >= 1 &&
            static_cast<std::int64_t>(manhattanDistance(from, sq)) * static_cast<std::int64_t>(minStep) > moveBudget)
            return false;
        if (occGen == 0)
            return gridTileDistance(effGrid, from, sq, false) <= moveBudget;
        if (m_fast)
        {
            const std::size_t flatSlot = static_cast<std::size_t>(effGrid) * m_cellCount + sqIdx;
            if (flatSlot < m_fast->flatTileDist.size() && m_fast->flatTileDist[flatSlot] != nullptr)
            {
                const std::size_t fromIdx = static_cast<std::size_t>(from.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(from.x);
                if (fromIdx < m_fast->flatTileDist[flatSlot]->size() &&
                    (*m_fast->flatTileDist[flatSlot])[fromIdx] > moveBudget)
                    return false;
            }
        }
        return boundedCanReachGoalOnOcc(moverKi, effGrid, from, sq, moveBudget, occGen, ignoredTile, genGrid, kiGrid);
    }

    bool UnifiedTeamEvaluator::canFriendlyReachFiringSquare(int ki, TilePoint from, TilePoint sq, int moveBudget,
                                      std::uint32_t occEnemyGen) const
    {
        return canMoverReachFiringSquare(ki, from, sq, moveBudget, occEnemyGen, INVALID_TILE,
                                         m_occEnemyGen, m_occEnemyKi);
    }

    bool UnifiedTeamEvaluator::canEnemyReachFiringSquare(int eKi, TilePoint from, TilePoint sq, int moveBudget,
                                   std::uint32_t occFriendlyGen, TilePoint ignoredFriendlyTile) const
    {
        return canMoverReachFiringSquare(eKi, from, sq, moveBudget, occFriendlyGen, ignoredFriendlyTile,
                                         m_occFriendlyGen, m_occFriendlyKi);
    }

    bool UnifiedTeamEvaluator::canMoverReachAttackOccupied(int moverKi, TilePoint from, TilePoint target, int moveBudget,
                                     int minRange, int maxRange, std::uint32_t occGen, TilePoint ignoredTile,
                                     const std::vector<std::uint32_t> & genGrid,
                                     const std::vector<int> & kiGrid) const
    {
        const int effMin = std::max(1, minRange);
        const int effMax = std::max(effMin, maxRange);
        const int manh = manhattanDistance(from, target);
        if (manh >= effMin && manh <= effMax)
            return true;
        if (moveBudget <= 0)
            return false;
        if (occGen == 0)
            return canUnitReachAttack(moverKi, from, target, moveBudget, effMin, effMax);
        const int gridId = (moverKi >= 0 && moverKi < static_cast<int>(m_local.units.size()))
            ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(moverKi)]) : -1;
        const int effGrid = (gridId >= 0 && gridId < static_cast<int>(m_local.grids.size()))
            ? gridId : (!m_local.grids.empty() ? 0 : -1);
        if (effGrid < 0)
            return false;
        const int minStep = gridMinStepCost(effGrid);
        if (minStep >= 1)
        {
            const int ringDelta = std::max(0, std::max(manh - effMax, effMin - manh));
            if (static_cast<std::int64_t>(ringDelta) * static_cast<std::int64_t>(minStep) > moveBudget)
                return false;
        }
        const int x0 = std::max(0, target.x - effMax);
        const int x1 = std::min(m_local.width - 1, target.x + effMax);
        const int y0 = std::max(0, target.y - effMax);
        const int y1 = std::min(m_local.height - 1, target.y + effMax);
        for (int y = y0; y <= y1; ++y)
        {
            for (int x = x0; x <= x1; ++x)
            {
                const TilePoint sq{x, y};
                const int d = manhattanDistance(sq, target);
                if (d < effMin || d > effMax)
                    continue;
                if (canMoverReachFiringSquare(moverKi, from, sq, moveBudget, occGen, ignoredTile, genGrid, kiGrid))
                    return true;
            }
        }
        return false;
    }

    bool UnifiedTeamEvaluator::canFriendlyReachAttackOccupied(int ki, TilePoint from, TilePoint target, int moveBudget,
                                        int minRange, int maxRange, std::uint32_t occEnemyGen) const
    {
        return canMoverReachAttackOccupied(ki, from, target, moveBudget, minRange, maxRange,
                                           occEnemyGen, INVALID_TILE, m_occEnemyGen, m_occEnemyKi);
    }

    bool UnifiedTeamEvaluator::canEnemyReachAttackOccupied(int eKi, TilePoint from, TilePoint target, int moveBudget,
                                     int minRange, int maxRange, std::uint32_t occFriendlyGen,
                                     TilePoint ignoredFriendlyTile) const
    {
        return canMoverReachAttackOccupied(eKi, from, target, moveBudget, minRange, maxRange,
                                           occFriendlyGen, ignoredFriendlyTile, m_occFriendlyGen, m_occFriendlyKi);
    }

    std::optional<double> UnifiedTeamEvaluator::defenderHpAfterCover(const CaptureCoverActor & fc, const CaptureCoverActor & d,
                                               TilePoint tile, std::uint32_t occEnemyGen,
                                               std::uint32_t occFriendlyGen) const
    {
        const double coverBase = maxWeaponBaseDamage(fc.ki, d.ki, fc.strikeRange);
        if (coverBase <= 0.0) return std::nullopt;
        const bool defenderHitsCover =
            canEnemyReachAttackOccupied(d.ki, d.pos, fc.pos, d.moveBudget, d.strikeRange, d.maxRange, occFriendlyGen);
        bool coverReaches = false;
        if (fc.strikeRange > 1)
        {
            // Exposed indirects have no counterattack and cover melee attacks via adjacent firing squares, not tile itself.
            if (defenderHitsCover)
                return std::nullopt;
            if (d.strikeRange == 1)
            {
                std::uint8_t adjMask = 0;
                for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                {
                    const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                    const TilePoint adj{tile.x + step.dx, tile.y + step.dy};
                    if (adj == fc.pos || adj.x < 0 || adj.x >= m_local.width || adj.y < 0 || adj.y >= m_local.height)
                        continue;
                    if (canEnemyReachFiringSquare(d.ki, d.pos, adj, d.moveBudget, occFriendlyGen))
                        adjMask |= static_cast<std::uint8_t>(1u << dirIdx);
                }
                if (adjMask != 0)
                    coverReaches = indirectCoversMeleeSquares(
                        fc.ki, fc.pos, fc.moveBudget, fc.strikeRange, fc.maxRange, tile, adjMask, occEnemyGen);
                else
                    coverReaches = d.pos != INVALID_TILE &&
                        canFriendlyReachAttackOccupied(fc.ki, fc.pos, d.pos, fc.moveBudget, fc.strikeRange, fc.maxRange, occEnemyGen);
            }
            else
            {
                coverReaches = d.pos != INVALID_TILE &&
                    canFriendlyReachAttackOccupied(fc.ki, fc.pos, d.pos, fc.moveBudget, fc.strikeRange, fc.maxRange, occEnemyGen);
            }
        }
        else
        {
            coverReaches =
                canFriendlyReachAttackOccupied(fc.ki, fc.pos, tile, fc.moveBudget, fc.strikeRange, fc.maxRange, occEnemyGen) ||
                (d.pos != INVALID_TILE &&
                 canFriendlyReachAttackOccupied(fc.ki, fc.pos, d.pos, fc.moveBudget, fc.strikeRange, fc.maxRange, occEnemyGen));
        }
        if (!coverReaches)
            return std::nullopt;
        const TerrainDefenseRule dDef = m_local.defense
            ? m_local.defense(d.ki, d.pos) : TerrainDefenseRule{};
        const double rawHit = terrainReducedDamage(dDef, coverBase, fc.hp, ceilHpSteps(d.hp));
        const double hit = engineShotDamage(rawHit);
        if (hit <= 0.0) return std::nullopt;
        const double afterD = engineHpAfterReply(d.hp, hit);
        if (afterD <= 0.0) return 0.0;
        const MilliFunds capLoss = combatCapitalLoss(d.cost, d.hp, afterD);
        MilliFunds counterLoss = 0;
        bool friendlySurvives = true;
        const int fcFireDist = (fc.strikeRange == 1 && fc.maxRange == 1)
            ? 1
            : std::clamp(manhattanDistance(fc.pos, d.pos), fc.strikeRange, fc.maxRange);
        if (unitCanCounterAtDistance(d.ki, fcFireDist))
        {
            const double cBase = maxWeaponBaseDamage(d.ki, fc.ki, fcFireDist);
            if (cBase > 0.0)
            {
                const TerrainDefenseRule fDef = m_local.defense
                    ? m_local.defense(fc.ki, fc.pos) : TerrainDefenseRule{};
                const double rawC = sameActionCounterDamage(
                    fDef, cBase, d.hp, rawHit, ceilHpSteps(fc.hp));
                const double afterF = engineHpAfterReply(fc.hp, engineShotDamage(rawC));
                friendlySurvives = afterF > 0.0;
                counterLoss = combatCapitalLoss(fc.cost, fc.hp, afterF);
            }
        }
        if (!friendlySurvives || ((d.cost != 0 || fc.cost != 0) && capLoss <= counterLoss))
            return std::nullopt;
        if (fc.strikeRange == 1 && defenderHitsCover)
        {
            const double dStrike = maxWeaponBaseDamage(d.ki, fc.ki, d.strikeRange);
            if (dStrike > 0.0)
            {
                const TerrainDefenseRule fDef = m_local.defense
                    ? m_local.defense(fc.ki, fc.pos) : TerrainDefenseRule{};
                const double rawStrike = terrainReducedDamage(fDef, dStrike, d.hp, ceilHpSteps(fc.hp));
                const double strikeHit = engineShotDamage(rawStrike);
                const double fcAfter = engineHpAfterReply(fc.hp, strikeHit);
                const MilliFunds fcLoss = combatCapitalLoss(fc.cost, fc.hp, fcAfter);
                MilliFunds dCounterLoss = 0;
                const int dFireDist = (d.strikeRange == 1 && d.maxRange == 1)
                    ? 1
                    : std::clamp(manhattanDistance(d.pos, fc.pos), d.strikeRange, d.maxRange);
                if (fcAfter > 0.0 && unitCanCounterAtDistance(fc.ki, dFireDist))
                {
                    const double fcRet = maxWeaponBaseDamage(fc.ki, d.ki, dFireDist);
                    if (fcRet > 0.0)
                    {
                        const double rawRet = sameActionCounterDamage(
                            dDef, fcRet, fc.hp, rawStrike, ceilHpSteps(d.hp));
                        dCounterLoss = combatCapitalLoss(
                            d.cost, d.hp, engineHpAfterReply(d.hp, engineShotDamage(rawRet)));
                    }
                }
                const MilliFunds dNetOnFc = fcLoss - dCounterLoss;
                if ((capLoss - counterLoss) < dNetOnFc)
                    return std::nullopt;
            }
        }
        return afterD;
    }

    bool UnifiedTeamEvaluator::isCaptureTileCovered(const CaptureCoverActor & fc, const CaptureCoverActor & d, TilePoint tile,
                              std::uint32_t occEnemyGen, std::uint32_t occFriendlyGen) const
    {
        return defenderHpAfterCover(fc, d, tile, occEnemyGen, occFriendlyGen).has_value();
    }

    bool UnifiedTeamEvaluator::testCaptureTileCovered(const CaptureCoverActor & fc, const CaptureCoverActor & d, TilePoint tile) const
    {
        return isCaptureTileCovered(fc, d, tile);
    }

    std::vector<std::uint8_t> UnifiedTeamEvaluator::testBlockedStockNodes(const ReplyPassEvaluation & eval) const
    {
        return computeBlockedStockNodes(eval);
    }

    MilliFunds UnifiedTeamEvaluator::testFollowupTrapLoss(const ReplyPassEvaluation & eval) const
    {
        return computeFollowupTrapLoss(eval);
    }

    std::optional<MilliFunds> UnifiedTeamEvaluator::testUnifiedRealizedMaterial(const ReplyPassEvaluation & eval) const
    {
        return computeUnifiedRealizedMaterial(eval);
    }

    MilliFunds UnifiedTeamEvaluator::testF1RetaliationValue(const ReplyPassEvaluation & eval) const
    {
        return computeF1RetaliationValue(eval).total;
    }

    MilliFunds UnifiedTeamEvaluator::testRepairValue(const ReplyPassEvaluation & eval) const
    {
        return computeRepairValue(eval);
    }

    MilliFunds UnifiedTeamEvaluator::testTransportContinuationValue(const ReplyPassEvaluation & eval) const
    {
        return computeTransportContinuationValue(eval);
    }

    MilliFunds UnifiedTeamEvaluator::testStealthRevealValue(const ReplyPassEvaluation & eval) const
    {
        return computeStealthRevealValue(eval);
    }

    MilliFunds UnifiedTeamEvaluator::testForwardBoardCoverageValue(const ReplyPassEvaluation & eval) const
    {
        return computeForwardBoardCoverageValue(eval);
    }

    bool UnifiedTeamEvaluator::testIsJammedInReachableBlindSpot(int ownKi, TilePoint ownPos, int minR) const
    {
        return isJammedInReachableBlindSpot(ownKi, ownPos, minR);
    }

    MilliFunds UnifiedTeamEvaluator::propertyOneTurnSwingAt(TilePoint tile) const
    {
        const int horizon = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        MilliFunds swing = 0;
        for (const auto & prop : m_properties)
        {
            if (prop.x == tile.x && prop.y == tile.y)
            {
                const Relation rel = m_knowledge.relation(prop.ownerId);
                const bool isEnemy = prop.ownerId != NO_OWNER &&
                    (m_knowledge.observerId() == NO_OWNER ? true : rel == Relation::Enemy);
                const OwnerSign beforeSign = prop.ownerId == NO_OWNER
                    ? OwnerSign::Neutral : (isEnemy ? OwnerSign::Enemy : OwnerSign::Ours);
                swing = std::max<MilliFunds>(0, incomeSwing(captureIncome(prop), 1, beforeSign, OwnerSign::Ours));
                break;
            }
        }
        if (swing <= 0)
        {
            if (const int colSlot = m_stockField.columnSlotAt(tile); colSlot != NO_STOCK_COLUMN)
            {
                const auto col = mirroredColumn(m_stockField.enemyColumn(colSlot));
                swing = std::max<MilliFunds>(0, incomeSwing(col.income, 1, col.ownerBefore, OwnerSign::Ours));
            }
        }
        if (m_productionModel != nullptr && m_productionModel->valid() && horizon > 1)
        {
            const MilliFunds bonus =
                m_productionModel->combatBonusCaptureValue(tile, 0, horizon) +
                m_productionModel->siteCaptureProductionSurplus(tile, 0, horizon);
            swing += bonus / horizon;
        }
        return swing;
    }

    void UnifiedTeamEvaluator::precomputeForwardEnemies()
    {
        m_forwardEnemies.clear();
        if ((!m_local.weapon && !m_local.weaponSlots) || m_enemyUnits.empty())
            return;
        m_forwardEnemies.reserve(m_enemyUnits.size());
        for (const auto & [eKi, eTile] : m_enemyUnits)
        {
            const auto & ep = m_local.units[static_cast<std::size_t>(eKi)];
            if (!ep.present || !ep.enemy || ep.replacementCost <= 0 || ep.tile == INVALID_TILE)
                continue;
            const auto [eMinR, eMaxR] = unitAttackRange(eKi);
            const bool canMoveFire = unitCanMoveAndFire(eKi);
            const bool canRangeCounter = unitCanCounterOnRangeAttacks(eKi);
            bool screenableByDirect = eMinR <= 1 && !ep.ignoresCollision;
            if (m_productionModel != nullptr && m_productionModel->valid())
            {
                for (const auto & pe : m_productionModel->input().enemies)
                {
                    if (pe.knowledgeUnitIndex == eKi)
                    {
                        screenableByDirect = eMinR <= 1 && !pe.bypassesGroundScreen;
                        break;
                    }
                }
            }
            std::int32_t adjOpen = UNIFIED_PROD_OPEN_ADJACENT_SLOTS;
            const int eGrid = pawnTravelGrid(ep);
            if (eGrid >= 0 && eGrid < static_cast<int>(m_local.grids.size()) && screenableByDirect)
            {
                const auto & grid = m_local.grids[static_cast<std::size_t>(eGrid)];
                std::int32_t openCount = 0;
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector step = entryStep(dir);
                    const int ax = eTile.x + step.dx;
                    const int ay = eTile.y + step.dy;
                    if (grid.onGrid(ax, ay) && tileEnterable(grid, {ax, ay}))
                        ++openCount;
                }
                adjOpen = std::max<std::int32_t>(1, openCount);
            }
            m_forwardEnemies.push_back(ForwardEnemySummary{
                .ki = eKi,
                .initialTile = eTile,
                .cost = ep.replacementCost,
                .move = std::max(0, ep.movement),
                .minRange = eMinR,
                .maxRange = eMaxR,
                .directAttackSlots = adjOpen,
                .canMoveAndFire = canMoveFire,
                .canCounterOnRangeAttacks = canRangeCounter,
                .screenableByDirect = screenableByDirect,
                .capper = ep.capper,
                .fullFirstStrikeThreat = 0,
                .fullCapThreatPerTurn = 0,
            });
        }
    }

    int UnifiedTeamEvaluator::attackRingPathCost(int ki, TilePoint from, TilePoint target, int minR, int maxR) const
    {
        const int effMin = std::max(1, minR);
        const int effMax = std::max(effMin, maxR);
        const int gridId = (ki >= 0 && ki < static_cast<int>(m_local.units.size()))
            ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(ki)]) : -1;
        const int effGrid = (gridId >= 0 && gridId < static_cast<int>(m_local.grids.size()))
            ? gridId : (!m_local.grids.empty() ? 0 : -1);
        if (effGrid < 0 || m_local.width <= 0 || m_local.height <= 0 ||
            from.x < 0 || from.x >= m_local.width || from.y < 0 || from.y >= m_local.height ||
            target.x < 0 || target.x >= m_local.width || target.y < 0 || target.y >= m_local.height)
            return UNIFIED_UNREACHABLE_COST;
        const int md = manhattanDistance(from, target);
        if (md >= effMin && md <= effMax &&
            tileEnterable(m_local.grids[static_cast<std::size_t>(effGrid)], from))
            return 0;
        const std::vector<std::int32_t> * distPtr = reverseRingDistField(effGrid, target, effMin, effMax);
        const std::size_t idx = static_cast<std::size_t>(from.y) * static_cast<std::size_t>(m_local.width) +
            static_cast<std::size_t>(from.x);
        if (idx < distPtr->size() && (*distPtr)[idx] < std::numeric_limits<std::int32_t>::max())
            return (*distPtr)[idx];
        return UNIFIED_UNREACHABLE_COST;
    }

    TerrainDefenseRule UnifiedTeamEvaluator::bestMeleeFiringDefense(int ki, TilePoint from, TilePoint target,
                                              int move, int maxCostBudget) const
    {
        if (!m_local.defense)
            return TerrainDefenseRule{};
        if (move <= 0)
            return m_local.defense(ki, from);
        const int gridId = (ki >= 0 && ki < static_cast<int>(m_local.units.size()))
            ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(ki)]) : -1;
        const int effGrid = (gridId >= 0 && gridId < static_cast<int>(m_local.grids.size()))
            ? gridId : (!m_local.grids.empty() ? 0 : -1);
        bool foundReachable = false;
        TerrainDefenseRule bestReach{};
        bool foundAny = false;
        TerrainDefenseRule bestAny{};
        for (const EntryDirection dir : ENTRY_DIRECTIONS)
        {
            const StepVector step = entryStep(dir);
            const TilePoint adj{target.x + step.dx, target.y + step.dy};
            if (adj.x < 0 || adj.x >= m_local.width || adj.y < 0 || adj.y >= m_local.height)
                continue;
            if (effGrid >= 0 && !tileEnterable(m_local.grids[static_cast<std::size_t>(effGrid)], adj))
                continue;
            const TerrainDefenseRule def = m_local.defense(ki, adj);
            if (!foundAny || def.stars > bestAny.stars)
            {
                foundAny = true;
                bestAny = def;
            }
            if ((!foundReachable || def.stars > bestReach.stars) &&
                (adj == from || gridTileDistance(effGrid, from, adj, false) <= maxCostBudget))
            {
                foundReachable = true;
                bestReach = def;
            }
        }
        if (foundReachable)
            return bestReach;
        if (foundAny)
            return bestAny;
        return m_local.defense(ki, from);
    }

    MilliFunds UnifiedTeamEvaluator::computeForwardBoardCoverageValue(
        const ReplyPassEvaluation & eval,
        const F1RetaliationResult * f1Res,
        std::span<const int> vacateKills) const
    {
        const std::int32_t horizon = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        const auto resetOvermatch = [&]() {
            if (!m_fast)
                return;
            if (++m_fast->curOvermatchGen == 0)
                m_fast->curOvermatchGen = 1;
            auto & ov = m_fast->overmatch;
            ov.evalGen = m_fast->curOvermatchGen;
            ov.friendlyOvermatchLoss.assign(m_unitCount, 0);
            ov.friendlyOvermatchTurn.assign(m_unitCount, horizon);
            ov.friendlyConcededMask.assign(m_unitCount, 0);
            ov.enemyOvermatchLoss.assign(m_unitCount, 0);
            ov.enemyOvermatchTurn.assign(m_unitCount, horizon);
            ov.enemyConcededMask.assign(m_unitCount, 0);
            ov.uncoveredEnemyKis.clear();
            ov.uncoveredEnemyRemHp.clear();
            ov.uncoveredEnemyPos.clear();
        };
        resetOvermatch();
        if (m_forwardEnemies.empty() || (!m_local.weapon && !m_local.weaponSlots))
            return 0;
        if (horizon <= 1)
            return 0;

        struct LiveEnemyState
        {
            const ForwardEnemySummary * info{nullptr};
            std::size_t feIdx{0};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            MilliFunds liveCap{0};
            bool firedInE0{false};
            bool usedInF1Ret{false};
            bool fleeingE0{false};
        };
        const auto isDeterredShooter = [&](int shooterKi) {
            return f1Res != nullptr &&
                std::ranges::find(f1Res->deterredShooters, shooterKi) != f1Res->deterredShooters.end();
        };
        const bool useSnap = m_fast && m_fast->evalSnap.activeEval == &eval;
        const auto * snapPtr = useSnap ? &m_fast->evalSnap : nullptr;
        const std::uint32_t snapGen = useSnap ? snapPtr->gen : 0;
        std::map<int, int> grantedByTarget;
        if (!m_local.ownFire)
        {
            for (const auto & actor : eval.actors)
            {
                if (actor.grantedDamage <= 0 || actor.ownShot.target != NO_UNIT)
                    continue;
                if (actor.actorSlot < 0 || actor.actorSlot >= static_cast<int>(m_problem.actors().size()))
                    continue;
                const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                if (actor.candidateIndex < 0 || actor.candidateIndex >= static_cast<int>(member.candidates.size()))
                    continue;
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                for (const auto & comp : cand.source.bundle.components)
                {
                    if (comp.kind == ComponentKind::Fire && !isTerrainTargetId(comp.fire.targetUnitId))
                    {
                        grantedByTarget[comp.fire.targetUnitId] += actor.grantedDamage;
                        break;
                    }
                }
            }
        }
        std::unordered_map<int, double> enemyRealAfterOwn;
        std::unordered_map<int, MilliFunds> enemyE0CounterCap;
        if (!useSnap)
        {
            for (const auto & actor : eval.actors)
            {
                if (actor.ownShot.target >= 0)
                {
                    auto [it, ins] = enemyRealAfterOwn.emplace(actor.ownShot.target, actor.ownShot.targetAfter);
                    if (!ins)
                        it->second = std::min(it->second, actor.ownShot.targetAfter);
                }
            }
            for (const ReplyPassShot & s : eval.shots)
            {
                if (s.shooterIndex >= 0 && s.counterCapital > 0)
                    enemyE0CounterCap[s.shooterIndex] += s.counterCapital;
            }
        }
        std::vector<LiveEnemyState> liveEnemies;
        liveEnemies.reserve(m_forwardEnemies.size());
        for (std::size_t feIdx = 0; feIdx < m_forwardEnemies.size(); ++feIdx)
        {
            const auto & fe = m_forwardEnemies[feIdx];
            const std::size_t uKi = static_cast<std::size_t>(fe.ki);
            const auto & ep = m_local.units[uKi];
            const bool deterredE0 = isDeterredShooter(fe.ki);
            double hpE = ep.realHp >= 0.0
                ? ep.realHp
                : (fe.ki < static_cast<int>(m_knowledge.units().size())
                       ? static_cast<double>(m_knowledge.units()[uKi].hpRounded)
                       : UNIFIED_HP_STEPS_DOUBLE);
            // Preserve exact post-F0 / post-E0 real HP so ceilHpSteps rounding never invents phantom capital.
            if (useSnap)
            {
                if (snapPtr->enemyRealAfterOwnGen[uKi] == snapGen)
                    hpE = std::min(hpE, std::max(0.0, snapPtr->enemyRealAfterOwnVal[uKi]));
                else if (snapPtr->enemyAfterOwnGen[uKi] == snapGen)
                    hpE = std::min(hpE, static_cast<double>(snapPtr->enemyAfterOwnVal[uKi]));
                else if (!grantedByTarget.empty())
                {
                    if (const auto itGranted = grantedByTarget.find(fe.ki); itGranted != grantedByTarget.end())
                        hpE = std::max(0.0, hpE - static_cast<double>(itGranted->second));
                }
                if (!deterredE0)
                {
                    if (snapPtr->enemyE0CounterCapGen[uKi] == snapGen && fe.cost > 0)
                    {
                        const double ctrHp =
                            static_cast<double>(snapPtr->enemyE0CounterCapVal[uKi]) * UNIFIED_HP_STEPS_DOUBLE /
                            static_cast<double>(fe.cost);
                        hpE = std::max(0.0, hpE - ctrHp);
                    }
                    if (snapPtr->enemyReplyHpGen[uKi] == snapGen)
                        hpE = snapPtr->enemyReplyHpVal[uKi] <= 0
                            ? 0.0 : std::min(hpE, static_cast<double>(snapPtr->enemyReplyHpVal[uKi]));
                }
            }
            else
            {
                if (const auto itReal = enemyRealAfterOwn.find(fe.ki); itReal != enemyRealAfterOwn.end())
                    hpE = std::min(hpE, std::max(0.0, itReal->second));
                else if (const auto itOwn = eval.enemyAfterOwn.find(fe.ki); itOwn != eval.enemyAfterOwn.end())
                    hpE = std::min(hpE, static_cast<double>(itOwn->second));
                else if (const auto itGranted = grantedByTarget.find(fe.ki); itGranted != grantedByTarget.end())
                    hpE = std::max(0.0, hpE - static_cast<double>(itGranted->second));
                if (!deterredE0)
                {
                    if (const auto itCtr = enemyE0CounterCap.find(fe.ki); itCtr != enemyE0CounterCap.end() && fe.cost > 0)
                    {
                        const double ctrHp =
                            static_cast<double>(itCtr->second) * UNIFIED_HP_STEPS_DOUBLE / static_cast<double>(fe.cost);
                        hpE = std::max(0.0, hpE - ctrHp);
                    }
                    if (const auto itRep = eval.enemyReplyHp.find(fe.ki); itRep != eval.enemyReplyHp.end())
                        hpE = itRep->second <= 0 ? 0.0 : std::min(hpE, static_cast<double>(itRep->second));
                }
            }
            bool usedF1 = false;
            if (f1Res != nullptr && !f1Res->enemyAfterF1.empty())
            {
                if (const auto itF1 = f1Res->enemyAfterF1.find(fe.ki); itF1 != f1Res->enemyAfterF1.end())
                {
                    hpE = itF1->second;
                    usedF1 = true;
                }
            }
            if (hpE <= 0.0)
                continue;
            TilePoint ePos = (!deterredE0 && fe.ki < static_cast<int>(eval.combatLocations.size()) &&
                              eval.combatLocations[uKi] != INVALID_TILE)
                ? eval.combatLocations[uKi]
                : fe.initialTile;
            bool firedE0 = false;
            if (!deterredE0)
            {
                if (useSnap)
                {
                    if (snapPtr->enemyFiredGen[uKi] == snapGen)
                    {
                        firedE0 = true;
                        if (snapPtr->enemyFirstFiringTile[uKi] != INVALID_TILE)
                            ePos = snapPtr->enemyFirstFiringTile[uKi];
                    }
                }
                else
                {
                    for (const ReplyPassShot & s : eval.shots)
                    {
                        if (s.shooterIndex == fe.ki)
                        {
                            firedE0 = true;
                            if (s.firingTile != INVALID_TILE)
                                ePos = s.firingTile;
                            break;
                        }
                    }
                }
            }
            const MilliFunds liveCap = combatCapitalLoss(fe.cost, hpE, 0.0);
            liveEnemies.push_back({&fe, feIdx, ePos, hpE, liveCap, firedE0, usedF1, false});
        }
        if (liveEnemies.empty())
            return 0;

        struct FriendlyForwardUnit
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            int move{0};
            int minR{1};
            int maxR{1};
            MilliFunds cost{0};
            bool canMoveAndFire{true};
            bool canCounterOnRangeAttacks{false};
            bool directCombat{false};
            int readyTurn{1};
        };
        std::vector<FriendlyForwardUnit> friendlies;
        friendlies.reserve(m_problem.actors().size());
        std::vector<std::uint8_t> seenKi(m_local.units.size(), 0);
        const std::span<const int> deterredSpan = f1Res != nullptr
            ? std::span<const int>(f1Res->deterredShooters)
            : std::span<const int>{};
        const auto addFriendly = [&](int ki, TilePoint pos, double hpF, int readyTurn) {
            if (hpF <= 0.0 || pos == INVALID_TILE)
                return;
            if (ki < 0 || ki >= static_cast<int>(m_local.units.size()))
                return;
            if (!vacateKills.empty() && std::ranges::find(vacateKills, ki) != vacateKills.end())
                return;
            int effReadyTurn = std::max(1, readyTurn);
            TilePoint effPos = pos;
            if (f1Res != nullptr && !f1Res->usedFriendlies.empty() &&
                std::ranges::find(f1Res->usedFriendlies, ki) != f1Res->usedFriendlies.end())
            {
                effReadyTurn = std::max(effReadyTurn, 2);
                if (const auto itNext = f1Res->friendlyNextPos.find(ki);
                    itNext != f1Res->friendlyNextPos.end() && itNext->second != INVALID_TILE)
                    effPos = itNext->second;
            }
            if (effReadyTurn >= horizon)
                return;
            const auto & fp = m_local.units[static_cast<std::size_t>(ki)];
            if (!fp.present || fp.enemy || fp.replacementCost <= 0)
                return;
            const auto [minR, maxR] = unitAttackRange(ki);
            if (ki < static_cast<int>(m_knowledge.units().size()) &&
                !m_knowledge.units()[static_cast<std::size_t>(ki)].hasWeapons)
                return;
            const bool canMoveFire = unitCanMoveAndFire(ki);
            const bool canRangeCtr = unitCanCounterOnRangeAttacks(ki);
            friendlies.push_back({ki, effPos, hpF, std::max(0, fp.movement), minR, maxR,
                                  fp.replacementCost, canMoveFire, canRangeCtr,
                                  canMoveFire && minR <= 1 && fp.movement > 0, effReadyTurn});
        };
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            if (ki >= 0 && ki < static_cast<int>(seenKi.size()))
                seenKi[static_cast<std::size_t>(ki)] = 1;
            double restoredHp = 0.0;
            const bool restored = isOnlyHitByDeterred(eval, ki, deterredSpan, restoredHp);
            if (!restored && actor.stepsAfterReply <= 0)
                continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            double hpF = restored ? restoredHp : static_cast<double>(actor.stepsAfterReply);
            if (!restored)
            {
                if (useSnap && ki >= 0 && static_cast<std::size_t>(ki) < m_unitCount)
                {
                    if (snapPtr->realAfterReplyGen[static_cast<std::size_t>(ki)] == snapGen)
                        hpF = snapPtr->realAfterReplyVal[static_cast<std::size_t>(ki)];
                }
                else if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                {
                    hpF = it->second;
                }
            }
            const int readyT = cand.capture.has_value()
                ? std::max(1, cand.capture->turnsUntilOwned + 1)
                : 1;
            addFriendly(ki, cand.destination, hpF, readyT);
        }
        for (int ki = 0; ki < static_cast<int>(m_local.units.size()); ++ki)
        {
            if (seenKi[static_cast<std::size_t>(ki)] != 0)
                continue;
            const auto & fp = m_local.units[static_cast<std::size_t>(ki)];
            if (!fp.present || fp.enemy || fp.tile == INVALID_TILE)
                continue;
            double restoredHp = 0.0;
            double hpF = fp.realHp >= 0.0
                ? fp.realHp
                : (ki < static_cast<int>(m_knowledge.units().size())
                       ? static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(ki)].hpRounded)
                       : UNIFIED_HP_STEPS_DOUBLE);
            if (isOnlyHitByDeterred(eval, ki, deterredSpan, restoredHp))
                hpF = restoredHp;
            else if (useSnap)
            {
                if (snapPtr->realAfterReplyGen[static_cast<std::size_t>(ki)] == snapGen)
                    hpF = snapPtr->realAfterReplyVal[static_cast<std::size_t>(ki)];
            }
            else if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
            {
                hpF = it->second;
            }
            addFriendly(ki, fp.tile, hpF, 1);
        }

        const std::size_t enemyCount = liveEnemies.size();
        const std::size_t friendlyCount = friendlies.size();

        const std::uint32_t occFriendlyGen = nextOccFriendlyGen();
        for (const auto & u : friendlies)
        {
            if (u.pos.x >= 0 && u.pos.x < m_local.width && u.pos.y >= 0 && u.pos.y < m_local.height)
            {
                const std::size_t cIdx = static_cast<std::size_t>(u.pos.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(u.pos.x);
                m_occFriendlyGen[cIdx] = occFriendlyGen;
                m_occFriendlyKi[cIdx] = u.ki;
            }
        }
        const std::uint32_t occEnemyGen = nextOccEnemyGen();
        for (const auto & le : liveEnemies)
        {
            if (le.pos.x >= 0 && le.pos.x < m_local.width && le.pos.y >= 0 && le.pos.y < m_local.height)
            {
                const std::size_t cIdx = static_cast<std::size_t>(le.pos.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(le.pos.x);
                m_occEnemyGen[cIdx] = occEnemyGen;
                m_occEnemyKi[cIdx] = le.info->ki;
            }
        }

        // Unpinned enemies with no favorable E0 shot retreat on E0 rather than waiting in F1 range.
        for (std::size_t ei = 0; ei < enemyCount; ++ei)
        {
            auto & le = liveEnemies[ei];
            if (le.firedInE0 || le.usedInF1Ret || le.info->move <= 0)
                continue;
            if (le.info->ki >= 0 && le.info->ki < static_cast<int>(m_knowledge.units().size()) &&
                m_knowledge.units()[static_cast<std::size_t>(le.info->ki)].capturePoints > 0)
                continue;
            const FriendlyForwardUnit * threateningU = nullptr;
            for (const auto & u : friendlies)
            {
                if (u.readyTurn > 1)
                    continue;
                const double bDmg = maxWeaponBaseDamage(u.ki, le.info->ki, u.minR);
                if (bDmg <= 0.0)
                    continue;
                const int mc = attackRingPathCost(u.ki, u.pos, le.pos, u.minR, u.maxR);
                const bool hitsF1 = u.minR <= 1
                    ? (mc == 0 || (u.move > 0 && mc <= u.move))
                    : (mc == 0 && manhattanDistance(u.pos, le.pos) >= u.minR && manhattanDistance(u.pos, le.pos) <= u.maxR);
                if (!hitsF1)
                    continue;
                const TerrainDefenseRule eDef = m_local.defense ? m_local.defense(le.info->ki, le.pos) : TerrainDefenseRule{};
                const double rawH = terrainReducedDamage(eDef, bDmg, u.hp, ceilHpSteps(le.hp));
                const double h = engineShotDamage(rawH);
                if (h <= 0.0)
                    continue;
                const double eAfter = engineHpAfterReply(le.hp, h);
                const MilliFunds eLoss = combatCapitalLoss(le.info->cost, le.hp, eAfter);
                MilliFunds uCtr = 0;
                if (u.minR == 1 && le.info->minRange == 1 && eAfter > 0.0)
                {
                    const double retD = maxWeaponBaseDamage(le.info->ki, u.ki, 1);
                    if (retD > 0.0)
                    {
                        const TerrainDefenseRule fDef = bestMeleeFiringDefense(u.ki, u.pos, le.pos, u.move, std::max(1, u.move));
                        const double rawC = sameActionCounterDamage(fDef, retD, u.hp, rawH, ceilHpSteps(le.hp));
                        uCtr = combatCapitalLoss(u.cost, u.hp, engineHpAfterReply(u.hp, engineShotDamage(rawC)));
                    }
                }
                if (eLoss > uCtr)
                {
                    threateningU = &u;
                    break;
                }
            }
            if (threateningU == nullptr)
                continue;
            const auto & ep = m_local.units[static_cast<std::size_t>(le.info->ki)];
            const int eGrid = pawnTravelGrid(ep);
            if (eGrid < 0 || eGrid >= static_cast<int>(m_local.grids.size()))
                continue;
            collectEnemyEscapeTiles(le.info->ki, eGrid, le.pos, le.info->move, ep.ignoresCollision,
                                    occFriendlyGen, occEnemyGen);
            if (m_escapeTilesScratch.size() <= 1)
                continue;
            std::vector<const FriendlyForwardUnit *> damagingFriendlies;
            damagingFriendlies.reserve(friendlies.size());
            // Put the F1 threatener first so monotonic pruning triggers immediately on tiles still in its range.
            damagingFriendlies.push_back(threateningU);
            for (const auto & u : friendlies)
            {
                if (&u != threateningU && maxWeaponBaseDamage(u.ki, le.info->ki, u.minR) > 0.0)
                    damagingFriendlies.push_back(&u);
            }
            const auto escapeScore = [&](TilePoint q, int floorTurn, int floorCost, bool & pruned) {
                pruned = false;
                int minTurn = horizon;
                int minCost = UNIFIED_UNREACHABLE_COST;
                for (const FriendlyForwardUnit * up : damagingFriendlies)
                {
                    const auto & u = *up;
                    const int mc = attackRingPathCost(u.ki, u.pos, q, u.minR, u.maxR);
                    if (mc >= UNIFIED_UNREACHABLE_COST)
                        continue;
                    minCost = std::min(minCost, mc);
                    int ft = horizon;
                    if (u.minR <= 1)
                    {
                        if (u.move <= 0 && mc > 0)
                            continue;
                        const int mt = u.move > 0 ? (mc + u.move - 1) / u.move : 0;
                        ft = std::max(u.readyTurn, u.readyTurn - 1 + mt);
                    }
                    else if (u.readyTurn == 1 && mc == 0 &&
                             manhattanDistance(u.pos, q) >= u.minR && manhattanDistance(u.pos, q) <= u.maxR)
                    {
                        ft = 1;
                    }
                    else if (u.move > 0)
                    {
                        ft = u.readyTurn + (std::max(1, mc) + u.move - 1) / u.move;
                    }
                    minTurn = std::min(minTurn, ft);
                    // Both minTurn and minCost are monotonically non-increasing across friendlies.
                    if (minTurn < floorTurn || (minTurn == floorTurn && minCost < floorCost))
                    {
                        pruned = true;
                        return std::tuple{minTurn, minCost, 0};
                    }
                }
                const int stars = m_local.defense ? m_local.defense(le.info->ki, q).stars : 0;
                return std::tuple{minTurn, minCost, stars};
            };
            TilePoint bestQ = le.pos;
            bool dummyPruned = false;
            auto bestSc = escapeScore(le.pos, std::numeric_limits<int>::min(), std::numeric_limits<int>::min(), dummyPruned);
            for (const TilePoint q : m_escapeTilesScratch)
            {
                bool pruned = false;
                const auto sc = escapeScore(q, std::get<0>(bestSc), std::get<1>(bestSc), pruned);
                if (!pruned && sc > bestSc)
                {
                    bestSc = sc;
                    bestQ = q;
                }
            }
            if (bestQ != le.pos)
            {
                if (le.pos.x >= 0 && le.pos.x < m_local.width && le.pos.y >= 0 && le.pos.y < m_local.height)
                {
                    const std::size_t oldIdx = static_cast<std::size_t>(le.pos.y) * static_cast<std::size_t>(m_local.width) +
                        static_cast<std::size_t>(le.pos.x);
                    if (m_occEnemyKi[oldIdx] == le.info->ki)
                        m_occEnemyGen[oldIdx] = 0;
                }
                le.pos = bestQ;
                le.fleeingE0 = std::get<0>(bestSc) > 1;
                if (bestQ.x >= 0 && bestQ.x < m_local.width && bestQ.y >= 0 && bestQ.y < m_local.height)
                {
                    const std::size_t newIdx = static_cast<std::size_t>(bestQ.y) * static_cast<std::size_t>(m_local.width) +
                        static_cast<std::size_t>(bestQ.x);
                    m_occEnemyGen[newIdx] = occEnemyGen;
                    m_occEnemyKi[newIdx] = le.info->ki;
                }
                if (m_fast)
                    m_fast->enemyReach.clear();
            }
        }

        std::vector<BipartiteFlowArc> localOurFlowArcs;
        auto & ourFlowArcs = m_fast ? m_fast->fwdOurFlowArcs : localOurFlowArcs;
        ourFlowArcs.clear();
        ourFlowArcs.reserve(friendlyCount * enemyCount);

        // Pre-index local enemy wingmen once per eval (O(E^2)) so outnumbered units do not claim phantom 1v1 chip.
        std::vector<std::vector<std::size_t>> enemyLocalWingmen;
        if (enemyCount >= 2)
        {
            enemyLocalWingmen.resize(enemyCount);
            for (std::size_t ei = 0; ei < enemyCount; ++ei)
            {
                const auto & le = liveEnemies[ei];
                for (std::size_t oei = 0; oei < enemyCount; ++oei)
                {
                    if (oei == ei)
                        continue;
                    const auto & otherLe = liveEnemies[oei];
                    if (otherLe.hp <= 0.0)
                        continue;
                    const int otherMove = otherLe.info->canMoveAndFire ? otherLe.info->move : 0;
                    const int maxReach = otherMove + otherLe.info->maxRange + 1;
                    if (manhattanDistance(otherLe.pos, le.pos) <= maxReach)
                        enemyLocalWingmen[ei].push_back(oei);
                }
            }
        }
        std::vector<double> ourPairHit(friendlyCount * enemyCount, 0.0);
        std::vector<std::int32_t> bestFriendlyTurnOnEnemy(enemyCount, horizon);
        std::vector<std::pair<MilliFunds, std::size_t>> wingmanThreats;
        std::vector<std::uint8_t> allyMatchedWingman(friendlyCount, 0);

        std::vector<std::uint8_t> e1Reachable;
        std::vector<std::uint8_t> e1BaseAdjMask;
        std::vector<double> e1RetBase;

        for (std::size_t fi = 0; fi < friendlyCount; ++fi)
        {
            const auto & u = friendlies[fi];
            int jammedState = -1;
            bool e1Prepared = false;
            TerrainDefenseRule uDefForInd{};
            MilliFunds bestOtherE1Loss1 = 0;
            std::size_t bestOtherE1Idx1 = enemyCount;
            MilliFunds bestOtherE1Loss2 = 0;

            const auto isOtherCoveredAtHp = [&](const LiveEnemyState & otherLe, double otherHp,
                                                MilliFunds eHitLoss, std::uint8_t baseAdjMask) -> bool {
                const int eMove = otherLe.info->canMoveAndFire ? std::max(0, otherLe.info->move) : 0;
                for (const auto & fc : friendlies)
                {
                    if (fc.ki == u.ki)
                        continue;
                    if (!fc.canMoveAndFire)
                    {
                        if (fc.readyTurn > 1)
                            continue;
                        const double cBase = maxWeaponBaseDamage(fc.ki, otherLe.info->ki, fc.minR);
                        if (cBase <= 0.0)
                            continue;
                        if (fc.minR > 1 && canEnemyReachAttackOccupied(
                                otherLe.info->ki, otherLe.pos, fc.pos, eMove,
                                otherLe.info->minRange, otherLe.info->maxRange,
                                occFriendlyGen))
                            continue;
                        bool reachesAttack = false;
                        if (otherLe.info->minRange == 1)
                        {
                            std::uint8_t adjMask = baseAdjMask;
                            if (adjMask != 0 && manhattanDistance(u.pos, fc.pos) == 1)
                            {
                                for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                                {
                                    const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                                    if (u.pos.x + step.dx == fc.pos.x && u.pos.y + step.dy == fc.pos.y)
                                    {
                                        adjMask &= static_cast<std::uint8_t>(~(1u << dirIdx));
                                        break;
                                    }
                                }
                            }
                            reachesAttack = indirectCoversMeleeSquares(
                                fc.ki, fc.pos, 0, fc.minR, fc.maxR, u.pos, adjMask, 0);
                        }
                        else
                        {
                            const int d = manhattanDistance(fc.pos, otherLe.pos);
                            reachesAttack = d >= fc.minR && d <= fc.maxR;
                        }
                        if (!reachesAttack)
                            continue;
                        const double fcHit = engineShotDamage(
                            terrainReducedDamage(TerrainDefenseRule{}, cBase, fc.hp, ceilHpSteps(otherHp)));
                        if (combatCapitalLoss(otherLe.info->cost, otherHp, engineHpAfterReply(otherHp, fcHit)) >= eHitLoss)
                            return true;
                        continue;
                    }
                    if (!fc.directCombat && fc.minR <= 1)
                        continue;
                    const double cBase = maxWeaponBaseDamage(fc.ki, otherLe.info->ki, fc.minR);
                    if (cBase <= 0.0 ||
                        !canFriendlyReachAttackOccupied(fc.ki, fc.pos, u.pos, fc.move, fc.minR, fc.maxR, 0))
                        continue;
                    const double fcHit = engineShotDamage(
                        terrainReducedDamage(TerrainDefenseRule{}, cBase, fc.hp, ceilHpSteps(otherHp)));
                    if (combatCapitalLoss(otherLe.info->cost, otherHp, engineHpAfterReply(otherHp, fcHit)) >= eHitLoss)
                        return true;
                }
                return false;
            };

            const auto ensureIndirectE1Prepared = [&]() {
                if (e1Prepared)
                    return;
                e1Prepared = true;
                uDefForInd = m_local.defense ? m_local.defense(u.ki, u.pos) : TerrainDefenseRule{};
                e1Reachable.assign(enemyCount, 0);
                e1BaseAdjMask.assign(enemyCount, 0);
                e1RetBase.assign(enemyCount, 0.0);
                for (std::size_t oei = 0; oei < enemyCount; ++oei)
                {
                    const auto & otherLe = liveEnemies[oei];
                    if (otherLe.hp <= 0.0 || !otherLe.info->canMoveAndFire)
                        continue;
                    const double retBase = maxWeaponBaseDamage(otherLe.info->ki, u.ki, otherLe.info->minRange);
                    if (retBase <= 0.0)
                        continue;
                    const int eMove = std::max(0, otherLe.info->move);
                    if (eMove <= 0 ||
                        !canEnemyReachAttackOccupied(otherLe.info->ki, otherLe.pos, u.pos, eMove,
                                                     otherLe.info->minRange, otherLe.info->maxRange,
                                                     occFriendlyGen))
                        continue;
                    e1Reachable[oei] = 1;
                    e1RetBase[oei] = retBase;
                    std::uint8_t bMask = 0;
                    if (otherLe.info->minRange == 1)
                    {
                        for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                        {
                            const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                            const TilePoint adj{u.pos.x + step.dx, u.pos.y + step.dy};
                            if (adj.x < 0 || adj.x >= m_local.width || adj.y < 0 || adj.y >= m_local.height)
                                continue;
                            if (canEnemyReachFiringSquare(otherLe.info->ki, otherLe.pos, adj, eMove, occFriendlyGen))
                                bMask |= static_cast<std::uint8_t>(1u << dirIdx);
                        }
                    }
                    e1BaseAdjMask[oei] = bMask;
                    const double rawE1 = terrainReducedDamage(uDefForInd, retBase, otherLe.hp, ceilHpSteps(u.hp));
                    const double uAfterE1 = engineHpAfterReply(u.hp, engineShotDamage(rawE1));
                    MilliFunds eHitLoss = combatCapitalLoss(u.cost, u.hp, uAfterE1);
                    if (uAfterE1 > 0.0 && unitCanCounterAtDistance(u.ki, otherLe.info->minRange))
                    {
                        const double uCtrB = maxWeaponBaseDamage(u.ki, otherLe.info->ki, otherLe.info->minRange);
                        if (uCtrB > 0.0)
                        {
                            const double rawUC = sameActionCounterDamage(
                                TerrainDefenseRule{}, uCtrB, u.hp, rawE1, ceilHpSteps(otherLe.hp));
                            const MilliFunds uCtrLoss = combatCapitalLoss(
                                otherLe.info->cost, otherLe.hp,
                                engineHpAfterReply(otherLe.hp, engineShotDamage(rawUC)));
                            eHitLoss = std::max<MilliFunds>(0, eHitLoss - uCtrLoss);
                        }
                    }
                    if (eHitLoss > 0 && !isOtherCoveredAtHp(otherLe, otherLe.hp, eHitLoss, bMask))
                    {
                        if (eHitLoss >= bestOtherE1Loss1)
                        {
                            bestOtherE1Loss2 = bestOtherE1Loss1;
                            bestOtherE1Loss1 = eHitLoss;
                            bestOtherE1Idx1 = oei;
                        }
                        else if (eHitLoss > bestOtherE1Loss2)
                        {
                            bestOtherE1Loss2 = eHitLoss;
                        }
                    }
                }
            };

            for (std::size_t ei = 0; ei < enemyCount; ++ei)
            {
                const auto & le = liveEnemies[ei];
                const double baseDmg = maxWeaponBaseDamage(u.ki, le.info->ki, u.minR);
                if (baseDmg <= 0.0)
                    continue;
                // Mobile non-capturing enemies regain movement on E1, so slower units cannot force fireTurn > 1 pursuit kills.
                const bool leCanEvade = le.info->move > 0 &&
                    !(le.info->ki >= 0 && le.info->ki < static_cast<int>(m_knowledge.units().size()) &&
                      m_knowledge.units()[static_cast<std::size_t>(le.info->ki)].capturePoints > 0);
                if (le.fleeingE0 && leCanEvade && u.move < le.info->move)
                    continue;
                const TilePoint targetPosForOurs = le.fleeingE0 ? le.info->initialTile : le.pos;
                int moveCost = attackRingPathCost(u.ki, u.pos, targetPosForOurs, u.minR, u.maxR);
                if (le.firedInE0 && !le.usedInF1Ret)
                    moveCost = std::max(moveCost, attackRingPathCost(u.ki, u.pos, le.info->initialTile, u.minR, u.maxR));
                if (moveCost >= UNIFIED_UNREACHABLE_COST)
                    continue;
                std::int32_t fireTurn = horizon;
                if (u.minR > 1 && jammedState < 0)
                {
                    const bool jammed = std::ranges::any_of(liveEnemies, [&](const LiveEnemyState & otherLe) {
                        if (manhattanDistance(u.pos, otherLe.pos) >= u.minR)
                            return false;
                        const int eMove = otherLe.info->canMoveAndFire ? otherLe.info->move : 0;
                        return canEnemyReachAttackOccupied(otherLe.info->ki, otherLe.pos, u.pos, eMove,
                                                           otherLe.info->minRange, otherLe.info->maxRange,
                                                           occFriendlyGen) &&
                            maxWeaponBaseDamage(otherLe.info->ki, u.ki, otherLe.info->minRange) > 0.0;
                    });
                    jammedState = jammed ? 1 : 0;
                }
                if (u.canMoveAndFire)
                {
                    if (u.move <= 0 && moveCost > 0)
                        continue;
                    if (u.minR > 1 && jammedState != 0 && moveCost == 0 && u.move <= 0)
                        continue;
                    const std::int32_t mt = u.move > 0 ? (moveCost + u.move - 1) / u.move : 0;
                    fireTurn = std::max<std::int32_t>(u.readyTurn, u.readyTurn - 1 + mt);
                    if (le.fleeingE0)
                        fireTurn = std::max<std::int32_t>(fireTurn, 2);
                }
                else
                {
                    if ((u.minR <= 1 || jammedState == 0) && !le.fleeingE0 && u.readyTurn == 1 && moveCost == 0 &&
                        manhattanDistance(u.pos, le.pos) >= u.minR &&
                        manhattanDistance(u.pos, le.pos) <= u.maxR)
                    {
                        fireTurn = 1;
                    }
                    else if (u.move > 0)
                    {
                        const std::int32_t mt = (std::max(1, moveCost) + u.move - 1) / u.move;
                        fireTurn = u.readyTurn + mt;
                        if (le.fleeingE0)
                            fireTurn = std::max<std::int32_t>(fireTurn, 2);
                    }
                }
                if (fireTurn >= horizon)
                    continue;
                if (leCanEvade && u.move < le.info->move && fireTurn > 1)
                    continue;

                TerrainDefenseRule eDef = m_local.defense ? m_local.defense(le.info->ki, targetPosForOurs) : TerrainDefenseRule{};
                if (fireTurn > 1 && le.firedInE0 && targetPosForOurs != le.info->initialTile && m_local.defense)
                {
                    const TerrainDefenseRule initDef = m_local.defense(le.info->ki, le.info->initialTile);
                    if (initDef.stars > eDef.stars)
                        eDef = initDef;
                }
                const double rawHit = terrainReducedDamage(eDef, baseDmg, u.hp, ceilHpSteps(le.hp));
                const double hit = engineShotDamage(rawHit);
                if (hit <= 0.0)
                    continue;
                const double eAfter = engineHpAfterReply(le.hp, hit);
                const MilliFunds eLoss = combatCapitalLoss(le.info->cost, le.hp, eAfter);
                const int fireDist = moveCost == 0
                    ? std::clamp(manhattanDistance(u.pos, targetPosForOurs), u.minR, u.maxR)
                    : u.maxR;
                MilliFunds uCounter = 0;
                double uAfterSameAction = u.hp;
                if (eAfter > 0.0 && unitCanCounterAtDistance(le.info->ki, fireDist))
                {
                    const double retDmg = maxWeaponBaseDamage(le.info->ki, u.ki, fireDist);
                    if (retDmg > 0.0)
                    {
                        TerrainDefenseRule fireDef{};
                        if (fireDist == 1)
                        {
                            const std::int32_t fireMt = u.move > 0 ? (moveCost + u.move - 1) / u.move : 0;
                            fireDef = bestMeleeFiringDefense(
                                u.ki, u.pos, targetPosForOurs, u.move,
                                std::max<std::int32_t>(1, fireMt) * std::max(1, u.move));
                        }
                        else if (moveCost == 0 && m_local.defense)
                        {
                            fireDef = m_local.defense(u.ki, u.pos);
                        }
                        const double rawC = sameActionCounterDamage(fireDef, retDmg, u.hp, rawHit, ceilHpSteps(le.hp));
                        uAfterSameAction = engineHpAfterReply(u.hp, engineShotDamage(rawC));
                        uCounter = combatCapitalLoss(u.cost, u.hp, uAfterSameAction);
                    }
                }
                if (!u.canMoveAndFire && fireTurn == 1)
                {
                    ensureIndirectE1Prepared();
                    MilliFunds indRisk = (ei == bestOtherE1Idx1) ? bestOtherE1Loss2 : bestOtherE1Loss1;
                    if (e1Reachable[ei] != 0 && eAfter > 0.0)
                    {
                        const MilliFunds selfLoss = combatCapitalLoss(
                            u.cost, u.hp,
                            engineHpAfterReply(u.hp, engineShotDamage(
                                terrainReducedDamage(uDefForInd, e1RetBase[ei], eAfter, ceilHpSteps(u.hp)))));
                        if (selfLoss > indRisk && !isOtherCoveredAtHp(le, eAfter, selfLoss, e1BaseAdjMask[ei]))
                            indRisk = selfLoss;
                    }
                    uCounter = std::max(uCounter, indRisk);
                }
                MilliFunds netTradeMilli = eLoss - uCounter;
                if (netTradeMilli <= 0)
                    continue;
                std::int32_t effFireTurn = fireTurn;
                // Wingman follow-up screening: prevent outnumbered attackers from booking phantom 1v1 chip against screened blobs.
                if (enemyCount >= 2 && !enemyLocalWingmen[ei].empty() && uAfterSameAction > 0.0 &&
                    (u.canMoveAndFire || fireTurn > 1))
                {
                    wingmanThreats.clear();
                    for (const std::size_t oei : enemyLocalWingmen[ei])
                    {
                        const auto & wLe = liveEnemies[oei];
                        const double wBase = maxWeaponBaseDamage(wLe.info->ki, u.ki, wLe.info->minRange);
                        if (wBase <= 0.0)
                            continue;
                        const double rawW = terrainReducedDamage(
                            TerrainDefenseRule{}, wBase, wLe.hp, ceilHpSteps(uAfterSameAction));
                        const double wHit = engineShotDamage(rawW);
                        if (wHit <= 0.0)
                            continue;
                        const double uAfterW = engineHpAfterReply(uAfterSameAction, wHit);
                        const MilliFunds uLossW = combatCapitalLoss(u.cost, uAfterSameAction, uAfterW);
                        MilliFunds wCtrLoss = 0;
                        if (uAfterW > 0.0 && unitCanCounterAtDistance(u.ki, wLe.info->minRange))
                        {
                            const double uCtrW = maxWeaponBaseDamage(u.ki, wLe.info->ki, wLe.info->minRange);
                            if (uCtrW > 0.0)
                            {
                                const double rawWC = sameActionCounterDamage(
                                    TerrainDefenseRule{}, uCtrW, uAfterSameAction, rawW, ceilHpSteps(wLe.hp));
                                wCtrLoss = combatCapitalLoss(
                                    wLe.info->cost, wLe.hp,
                                    engineHpAfterReply(wLe.hp, engineShotDamage(rawWC)));
                            }
                        }
                        const MilliFunds wNet = uLossW - wCtrLoss;
                        if (wNet > 0)
                            wingmanThreats.emplace_back(wNet, oei);
                    }
                    if (!wingmanThreats.empty())
                    {
                        std::ranges::sort(wingmanThreats, [](const auto & a, const auto & b) {
                            return a.first != b.first ? a.first > b.first : a.second < b.second;
                        });
                        std::fill(allyMatchedWingman.begin(), allyMatchedWingman.end(), 0);
                        MilliFunds uncoveredWingmanNet = 0;
                        for (const auto & [wNet, oei] : wingmanThreats)
                        {
                            const auto & wLe = liveEnemies[oei];
                            std::size_t bestAllyIdx = friendlyCount;
                            std::int32_t bestAllyFt = horizon;
                            for (std::size_t ai = 0; ai < friendlyCount; ++ai)
                            {
                                if (ai == fi || allyMatchedWingman[ai] != 0)
                                    continue;
                                const auto & ally = friendlies[ai];
                                const double aBase = maxWeaponBaseDamage(ally.ki, wLe.info->ki, ally.minR);
                                if (aBase <= 0.0)
                                    continue;
                                const int aMc = attackRingPathCost(ally.ki, ally.pos, wLe.pos, ally.minR, ally.maxR);
                                if (aMc >= UNIFIED_UNREACHABLE_COST)
                                    continue;
                                const std::int32_t aFt = ally.canMoveAndFire
                                    ? (aMc == 0 ? ally.readyTurn : (ally.move > 0 ? std::max(ally.readyTurn, ally.readyTurn - 1 + (aMc + ally.move - 1) / ally.move) : horizon))
                                    : (aMc == 0 ? ally.readyTurn : (ally.move > 0 ? ally.readyTurn + (aMc + ally.move - 1) / ally.move : horizon));
                                if (aFt >= horizon || aFt >= bestAllyFt)
                                    continue;
                                const double aRaw = terrainReducedDamage(TerrainDefenseRule{}, aBase, ally.hp, ceilHpSteps(wLe.hp));
                                const double aHit = engineShotDamage(aRaw);
                                if (aHit <= 0.0)
                                    continue;
                                const double wAfterA = engineHpAfterReply(wLe.hp, aHit);
                                const MilliFunds wLossA = combatCapitalLoss(wLe.info->cost, wLe.hp, wAfterA);
                                MilliFunds aCtr = 0;
                                const int aDist = aMc == 0
                                    ? std::clamp(manhattanDistance(ally.pos, wLe.pos), ally.minR, ally.maxR) : ally.maxR;
                                if (wAfterA > 0.0 && unitCanCounterAtDistance(wLe.info->ki, aDist))
                                {
                                    const double wRetA = maxWeaponBaseDamage(wLe.info->ki, ally.ki, aDist);
                                    if (wRetA > 0.0)
                                    {
                                        const double rawAC = sameActionCounterDamage(
                                            TerrainDefenseRule{}, wRetA, ally.hp, aRaw, ceilHpSteps(wLe.hp));
                                        aCtr = combatCapitalLoss(
                                            ally.cost, ally.hp, engineHpAfterReply(ally.hp, engineShotDamage(rawAC)));
                                    }
                                }
                                if (wLossA > aCtr)
                                {
                                    bestAllyIdx = ai;
                                    bestAllyFt = aFt;
                                    if (bestAllyFt <= fireTurn)
                                        break;
                                }
                            }
                            if (bestAllyIdx < friendlyCount)
                            {
                                allyMatchedWingman[bestAllyIdx] = 1;
                                effFireTurn = std::max(effFireTurn, bestAllyFt);
                            }
                            else
                            {
                                uncoveredWingmanNet = wNet;
                                break;
                            }
                        }
                        netTradeMilli -= uncoveredWingmanNet;
                        if (netTradeMilli <= 0 || effFireTurn >= horizon)
                            continue;
                    }
                }
                const MilliFunds enemyCap = le.liveCap;
                if (enemyCap <= 0)
                    continue;
                const double share = std::min(1.0, static_cast<double>(netTradeMilli) / static_cast<double>(enemyCap));
                if (share <= 0.0)
                    continue;
                const std::int64_t cap = std::clamp<std::int64_t>(
                    std::llround(share * static_cast<double>(BIPARTITE_FLOW_SCALE)), 1, BIPARTITE_FLOW_SCALE);
                const MilliFunds unitProfitFull = (enemyCap * (horizon - effFireTurn)) / horizon;
                if (unitProfitFull > 0)
                {
                    ourFlowArcs.push_back({fi, ei, cap, unitProfitFull});
                    ourPairHit[fi * enemyCount + ei] = hit;
                    bestFriendlyTurnOnEnemy[ei] = std::min(bestFriendlyTurnOnEnemy[ei], effFireTurn);
                }
            }
        }

        BipartiteFlowScratch localFlowScratch;
        auto & flowScratch = m_fast ? m_fast->flowScratch : localFlowScratch;
        const MilliFunds dOurs = solveMaxWeightBipartiteFlowWithScratch(
            friendlyCount, enemyCount, ourFlowArcs, flowScratch);
        const std::vector<MilliFunds> ourLeftProfit = flowScratch.leftProfit;
        const std::vector<MilliFunds> ourRightProfit = flowScratch.rightProfit;
        const std::vector<int> ourPrimaryEnemy = flowScratch.leftPrimaryRight;

        // Compute conserved post-strike enemy HP after primary friendly engagements so even fights zero out while surplus enemies fire at full HP.
        std::vector<MilliFunds> localRemCap;
        auto & remCap = m_fast ? m_fast->fwdRemCap : localRemCap;
        remCap.assign(enemyCount, 0);
        std::vector<double> ePostHp(enemyCount, 0.0);
        std::vector<std::uint8_t> enemyHasPrimaryMatch(enemyCount, 0);
        for (std::size_t ei = 0; ei < enemyCount; ++ei)
            ePostHp[ei] = liveEnemies[ei].hp;
        for (std::size_t fi = 0; fi < friendlyCount; ++fi)
        {
            const int matchedEi = ourPrimaryEnemy[fi];
            if (matchedEi >= 0 && static_cast<std::size_t>(matchedEi) < enemyCount)
            {
                const std::size_t eIdx = static_cast<std::size_t>(matchedEi);
                enemyHasPrimaryMatch[eIdx] = 1;
                const double h = ourPairHit[fi * enemyCount + eIdx];
                if (h > 0.0)
                    ePostHp[eIdx] = engineHpAfterReply(ePostHp[eIdx], h);
            }
        }
        for (std::size_t ei = 0; ei < enemyCount; ++ei)
        {
            const std::int64_t remFlow = std::max<std::int64_t>(0, BIPARTITE_FLOW_SCALE - flowScratch.rightUsedFlow[ei]);
            const MilliFunds flowRemCap = static_cast<MilliFunds>(std::llround(
                (static_cast<double>(remFlow) * static_cast<double>(liveEnemies[ei].liveCap)) /
                static_cast<double>(BIPARTITE_FLOW_SCALE)));
            const MilliFunds hpRemCap = combatCapitalLoss(liveEnemies[ei].info->cost, ePostHp[ei], 0.0);
            remCap[ei] = std::min(flowRemCap, hpRemCap);
            if (m_fast && enemyHasPrimaryMatch[ei] == 0 && ePostHp[ei] > 0.0 && remCap[ei] > 0)
            {
                m_fast->overmatch.uncoveredEnemyKis.push_back(liveEnemies[ei].info->ki);
                m_fast->overmatch.uncoveredEnemyRemHp.push_back(ePostHp[ei]);
                m_fast->overmatch.uncoveredEnemyPos.push_back(liveEnemies[ei].pos);
            }
        }

        // Symmetric conserved D_enemy over 1..H-1 for all surviving uncovered enemies (overmatch + asymmetric predators).
        std::vector<MilliFunds> localRemFriendlyCap;
        auto & remFriendlyCap = m_fast ? m_fast->fwdRemFriendlyCap : localRemFriendlyCap;
        remFriendlyCap.resize(friendlyCount);
        for (std::size_t fi = 0; fi < friendlyCount; ++fi)
            remFriendlyCap[fi] = combatCapitalLoss(friendlies[fi].cost, friendlies[fi].hp, 0.0);
        std::vector<BipartiteFlowArc> localEnemyFlowArcs;
        auto & enemyFlowArcs = m_fast ? m_fast->fwdEnemyFlowArcs : localEnemyFlowArcs;
        enemyFlowArcs.clear();
        std::vector<std::int32_t> bestEnemyTurnOnFriendly(friendlyCount, horizon);
        for (std::size_t ei = 0; ei < enemyCount; ++ei)
        {
            const auto & le = liveEnemies[ei];
            if (remCap[ei] <= 0 || le.info->cost <= 0)
                continue;
            const double eRemHp = ePostHp[ei];
            if (eRemHp <= 0.0)
                continue;
            // An enemy already crippled to <= 50% HP by a primary friendly engagement cannot re-charge full counter threats.
            if (enemyHasPrimaryMatch[ei] != 0 && eRemHp * 2.0 <= le.hp)
                continue;
            const bool enemyScreenedByBlob = enemyCount >= 2 && !enemyLocalWingmen[ei].empty();
            const int eGrid = le.info->minRange == 1
                ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(le.info->ki)]) : -1;
            const MobilityCostGrid * eGridPtr = (eGrid >= 0 && eGrid < static_cast<int>(m_local.grids.size()))
                ? &m_local.grids[static_cast<std::size_t>(eGrid)] : nullptr;
            for (std::size_t fi = 0; fi < friendlyCount; ++fi)
            {
                const auto & u = friendlies[fi];
                if (remFriendlyCap[fi] <= 0 || ourPrimaryEnemy[fi] == static_cast<int>(ei))
                    continue;
                const double eBase = maxWeaponBaseDamage(le.info->ki, u.ki, le.info->minRange);
                if (eBase <= 0.0)
                    continue;
                const double quickRaw = terrainReducedDamage(TerrainDefenseRule{}, eBase, eRemHp, ceilHpSteps(u.hp));
                const double quickHit = engineShotDamage(quickRaw);
                if (quickHit <= 0.0)
                    continue;
                const double quickUAfter = engineHpAfterReply(u.hp, quickHit);
                const MilliFunds quickULoss = combatCapitalLoss(u.cost, u.hp, quickUAfter);
                if (quickULoss <= 0)
                    continue;
                int eMc = attackRingPathCost(
                    le.info->ki, le.pos, u.pos, le.info->minRange, le.info->maxRange);
                if (le.fleeingE0 && le.pos != le.info->initialTile)
                {
                    eMc = std::max(eMc, attackRingPathCost(
                        le.info->ki, le.info->initialTile, u.pos, le.info->minRange, le.info->maxRange));
                }
                if (eMc >= UNIFIED_UNREACHABLE_COST)
                    continue;
                std::int32_t eFt = horizon;
                if (le.info->canMoveAndFire)
                {
                    if (le.info->move <= 0 && eMc > 0)
                        continue;
                    const std::int32_t mt = le.info->move > 0 ? (eMc + le.info->move - 1) / le.info->move : 0;
                    eFt = std::max<std::int32_t>(1, mt);
                }
                else if (eMc == 0 &&
                         manhattanDistance(le.pos, u.pos) >= le.info->minRange &&
                         manhattanDistance(le.pos, u.pos) <= le.info->maxRange)
                {
                    eFt = 1;
                }
                else if (le.info->move > 0)
                {
                    eFt = 1 + (std::max(1, eMc) + le.info->move - 1) / le.info->move;
                }
                if (eFt >= horizon)
                    continue;
                // Only E1 imminent strikes depend on u.pos terrain; distant threats use neutral terrain and exact eFt decay.
                const bool imminentStrike = (eFt <= 1);
                const TerrainDefenseRule uDef = (imminentStrike && m_local.defense)
                    ? m_local.defense(u.ki, u.pos) : TerrainDefenseRule{};
                const double rawHit = terrainReducedDamage(uDef, eBase, eRemHp, ceilHpSteps(u.hp));
                const double hit = engineShotDamage(rawHit);
                if (hit <= 0.0)
                    continue;
                const double uAfter = engineHpAfterReply(u.hp, hit);
                const MilliFunds uLoss = combatCapitalLoss(u.cost, u.hp, uAfter);
                if (uLoss <= 0)
                    continue;
                const int eFireDist = eMc == 0
                    ? std::clamp(manhattanDistance(le.pos, u.pos), le.info->minRange, le.info->maxRange)
                    : le.info->maxRange;
                MilliFunds eSameActionCtr = 0;
                if (uAfter > 0.0 && unitCanCounterAtDistance(u.ki, eFireDist))
                {
                    const double uRetB = maxWeaponBaseDamage(u.ki, le.info->ki, eFireDist);
                    if (uRetB > 0.0)
                    {
                        const double rawCtr = sameActionCounterDamage(
                            TerrainDefenseRule{}, uRetB, u.hp, rawHit, ceilHpSteps(eRemHp));
                        eSameActionCtr = combatCapitalLoss(
                            le.info->cost, eRemHp, engineHpAfterReply(eRemHp, engineShotDamage(rawCtr)));
                    }
                }
                const MilliFunds eBaseNet = uLoss - eSameActionCtr;
                if (eBaseNet <= 0)
                    continue;
                // A lone unscreened enemy >= 2 turns away cannot force an uncontested kill on a friendly that favorably strikes it first.
                if (!imminentStrike && !enemyScreenedByBlob)
                {
                    const double uFirstBase = maxWeaponBaseDamage(u.ki, le.info->ki, u.minR);
                    if (uFirstBase > 0.0)
                    {
                        const double uRaw = terrainReducedDamage(TerrainDefenseRule{}, uFirstBase, u.hp, ceilHpSteps(eRemHp));
                        const double uHit = engineShotDamage(uRaw);
                        const double eAfterU = engineHpAfterReply(eRemHp, uHit);
                        const MilliFunds eLossU = combatCapitalLoss(le.info->cost, eRemHp, eAfterU);
                        MilliFunds uCtrU = 0;
                        if (eAfterU > 0.0 && unitCanCounterAtDistance(le.info->ki, u.minR))
                        {
                            const double eRetU = maxWeaponBaseDamage(le.info->ki, u.ki, u.minR);
                            if (eRetU > 0.0)
                            {
                                const double rawCU = sameActionCounterDamage(
                                    TerrainDefenseRule{}, eRetU, eRemHp, uRaw, ceilHpSteps(u.hp));
                                uCtrU = combatCapitalLoss(
                                    u.cost, u.hp, engineHpAfterReply(u.hp, engineShotDamage(rawCU)));
                            }
                        }
                        if (eLossU > uCtrU)
                            continue;
                    }
                }
                MilliFunds maxCoverRetaliation = 0;
                bool baseAdjMaskReady = false;
                std::uint8_t baseAdjMask = 0;
                for (std::size_t fcIdx = 0; fcIdx < friendlyCount; ++fcIdx)
                {
                    const auto & fc = friendlies[fcIdx];
                    if (fc.ki == u.ki)
                        continue;
                    // Conserved cover: a friendly unit already spent matching a different enemy cannot freely deter le.
                    if (ourPrimaryEnemy[fcIdx] != NO_UNIT && ourPrimaryEnemy[fcIdx] != static_cast<int>(ei))
                        continue;
                    const double cBase = maxWeaponBaseDamage(fc.ki, le.info->ki, fc.minR);
                    if (cBase <= 0.0)
                        continue;
                    bool coversBeforeStrike = false;
                    if (fc.canMoveAndFire)
                    {
                        const int cMc = attackRingPathCost(fc.ki, fc.pos, u.pos, fc.minR, fc.maxR);
                        coversBeforeStrike = (cMc == 0 || (fc.move > 0 && cMc <= fc.move * eFt));
                    }
                    else if (le.info->minRange == 1)
                    {
                        if (!baseAdjMaskReady)
                        {
                            baseAdjMaskReady = true;
                            for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                            {
                                const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                                const TilePoint adj{u.pos.x + step.dx, u.pos.y + step.dy};
                                if (adj.x < 0 || adj.x >= m_local.width ||
                                    adj.y < 0 || adj.y >= m_local.height)
                                    continue;
                                if (eGridPtr != nullptr && !tileEnterable(*eGridPtr, adj))
                                    continue;
                                if (imminentStrike && le.info->move > 0 &&
                                    !canEnemyReachFiringSquare(le.info->ki, le.pos, adj, le.info->move, occFriendlyGen))
                                    continue;
                                baseAdjMask |= static_cast<std::uint8_t>(1u << dirIdx);
                            }
                        }
                        std::uint8_t adjMask = baseAdjMask;
                        if (adjMask != 0 && manhattanDistance(u.pos, fc.pos) == 1)
                        {
                            for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                            {
                                const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                                if (u.pos.x + step.dx == fc.pos.x && u.pos.y + step.dy == fc.pos.y)
                                {
                                    adjMask &= static_cast<std::uint8_t>(~(1u << dirIdx));
                                    break;
                                }
                            }
                        }
                        if (adjMask != 0)
                        {
                            if (eFt <= 1)
                            {
                                coversBeforeStrike = indirectCoversMeleeSquares(
                                    fc.ki, fc.pos, 0, fc.minR, fc.maxR, u.pos, adjMask, 0);
                            }
                            else
                            {
                                int maxCMc = 0;
                                for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                                {
                                    if ((adjMask & static_cast<std::uint8_t>(1u << dirIdx)) == 0)
                                        continue;
                                    const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                                    const TilePoint adj{u.pos.x + step.dx, u.pos.y + step.dy};
                                    maxCMc = std::max(maxCMc, attackRingPathCost(fc.ki, fc.pos, adj, fc.minR, fc.maxR));
                                }
                                coversBeforeStrike = maxCMc < UNIFIED_UNREACHABLE_COST &&
                                    (maxCMc == 0 || (fc.move > 0 && maxCMc <= fc.move * (eFt - 1)));
                            }
                        }
                    }
                    else
                    {
                        const int cMc = attackRingPathCost(fc.ki, fc.pos, le.pos, fc.minR, fc.maxR);
                        coversBeforeStrike = cMc == 0
                            ? (manhattanDistance(fc.pos, le.pos) >= fc.minR && manhattanDistance(fc.pos, le.pos) <= fc.maxR)
                            : (fc.move > 0 && eFt > 1 && cMc <= fc.move * (eFt - 1));
                    }
                    if (!coversBeforeStrike)
                        continue;
                    const double fcHit = engineShotDamage(
                        terrainReducedDamage(TerrainDefenseRule{}, cBase, fc.hp, ceilHpSteps(eRemHp)));
                    const MilliFunds retLoss = combatCapitalLoss(le.info->cost, eRemHp, engineHpAfterReply(eRemHp, fcHit));
                    maxCoverRetaliation = std::max(maxCoverRetaliation, retLoss);
                }
                const MilliFunds netEnemyTrade = eBaseNet - maxCoverRetaliation;
                if (netEnemyTrade <= 0)
                    continue;
                const double share = remFriendlyCap[fi] > 0
                    ? std::min(1.0, static_cast<double>(netEnemyTrade) / static_cast<double>(remFriendlyCap[fi]))
                    : 1.0;
                const std::int64_t cap = std::clamp<std::int64_t>(
                    std::llround(share * static_cast<double>(BIPARTITE_FLOW_SCALE)), 1, BIPARTITE_FLOW_SCALE);
                const MilliFunds unitProfitFull = (remFriendlyCap[fi] * (horizon - eFt)) / horizon;
                if (unitProfitFull > 0)
                {
                    enemyFlowArcs.push_back({ei, fi, cap, unitProfitFull});
                    bestEnemyTurnOnFriendly[fi] = std::min(bestEnemyTurnOnFriendly[fi], eFt);
                }
            }
        }
        const MilliFunds dEnemy = solveMaxWeightBipartiteFlowWithScratch(
            enemyCount, friendlyCount, enemyFlowArcs, flowScratch);
        if (m_fast)
        {
            auto & ov = m_fast->overmatch;
            for (std::size_t fi = 0; fi < friendlyCount; ++fi)
            {
                const int ki = friendlies[fi].ki;
                if (ki < 0 || static_cast<std::size_t>(ki) >= m_unitCount)
                    continue;
                const MilliFunds fLoss = flowScratch.rightProfit[fi];
                ov.friendlyOvermatchLoss[static_cast<std::size_t>(ki)] = fLoss;
                ov.friendlyOvermatchTurn[static_cast<std::size_t>(ki)] = bestEnemyTurnOnFriendly[fi];
                if (fLoss > 0 && fLoss > ourLeftProfit[fi])
                    ov.friendlyConcededMask[static_cast<std::size_t>(ki)] = 1;
            }
            for (std::size_t ei = 0; ei < enemyCount; ++ei)
            {
                const int ki = liveEnemies[ei].info->ki;
                if (ki < 0 || static_cast<std::size_t>(ki) >= m_unitCount)
                    continue;
                const MilliFunds eLoss = ourRightProfit[ei];
                ov.enemyOvermatchLoss[static_cast<std::size_t>(ki)] = eLoss;
                ov.enemyOvermatchTurn[static_cast<std::size_t>(ki)] = bestFriendlyTurnOnEnemy[ei];
                if (eLoss > 0 && eLoss > flowScratch.leftProfit[ei])
                    ov.enemyConcededMask[static_cast<std::size_t>(ki)] = 1;
            }
        }
        return dOurs - dEnemy;
    }

    bool UnifiedTeamEvaluator::isOnlyHitByDeterred(const ReplyPassEvaluation & eval, int targetKi,
                             std::span<const int> deterredShooters, double & preDeterredHpOut) const
    {
        if (deterredShooters.empty())
            return false;
        if (m_fast && m_fast->evalSnap.activeEval == &eval &&
            targetKi >= 0 && static_cast<std::size_t>(targetKi) < m_unitCount)
        {
            const auto & snap = m_fast->evalSnap;
            const std::size_t t = static_cast<std::size_t>(targetKi);
            if (snap.targetShotGen[t] != snap.gen)
                return false;
            if (snap.targetShotCount[t] == 1)
            {
                if (std::ranges::find(deterredShooters, snap.targetSingleShooter[t]) == deterredShooters.end())
                    return false;
                if (snap.targetFirstRealBefore[t] > 0.0)
                {
                    preDeterredHpOut = snap.targetFirstRealBefore[t];
                    return true;
                }
                return false;
            }
        }
        bool anyShot = false;
        double earliestBefore = -1.0;
        for (const ReplyPassShot & s : eval.shots)
        {
            if (s.targetKnowledge != targetKi)
                continue;
            if (std::ranges::find(deterredShooters, s.shooterIndex) == deterredShooters.end())
                return false;
            if (!anyShot)
                earliestBefore = s.realBefore;
            anyShot = true;
        }
        if (anyShot && earliestBefore > 0.0)
        {
            preDeterredHpOut = earliestBefore;
            return true;
        }
        return false;
    }

    std::vector<std::uint8_t> UnifiedTeamEvaluator::computeBlockedStockNodes(
        const ReplyPassEvaluation & eval,
        std::span<const int> vacateKills,
        std::span<const int> deterredShooters) const
    {
        const std::size_t nodeCount = m_stockContext.nodeCount();
        std::vector<std::uint8_t> blocked(nodeCount, 0);
        if (nodeCount == 0 || m_sampleCapperKi == NO_UNIT || (!m_local.weapon && !m_local.weaponSlots))
            return blocked;
        const std::int32_t capPts = m_stockField.capturePointsToCapture();
        struct ActiveNodeCapper
        {
            int capperKi{NO_UNIT};
            int carried{0};
            double realHp{static_cast<double>(UNIT_HP_STEPS)};
            int steps{UNIT_HP_STEPS};
            int capRate{UNIT_HP_STEPS};
            int origHp{UNIT_HP_STEPS};
        };
        struct SurvivingCapperRef
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            int move{1};
        };
        std::vector<bool> finishingNow(nodeCount, false);
        std::vector<std::optional<ActiveNodeCapper>> activeCapper(nodeCount);
        std::vector<CaptureCoverActor> coverUnits;
        std::vector<SurvivingCapperRef> survivingCappers;
        std::vector<std::uint8_t> seenCapperKi(m_local.units.size(), 0);
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            if (ki >= 0 && ki < static_cast<int>(seenCapperKi.size()))
                seenCapperKi[static_cast<std::size_t>(ki)] = 1;
            if (std::ranges::find(vacateKills, ki) != vacateKills.end()) continue;
            double deterredHp = 0.0;
            const bool restored = isOnlyHitByDeterred(eval, ki, deterredShooters, deterredHp);
            const int effSteps = restored ? actor.stepsAfterOwnActions : actor.stepsAfterReply;
            if (effSteps <= 0) continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            if (isTransportLoadBundle(cand.source.bundle))
                continue;
            if (member.stockRow == NO_STOCK_ROW)
            {
                if (ki >= 0 && ki < static_cast<int>(m_local.units.size()))
                {
                    const auto & knownF = m_knowledge.units()[static_cast<std::size_t>(ki)];
                    const auto & fp = m_local.units[static_cast<std::size_t>(ki)];
                    const int minR = std::max(1, knownF.minRange);
                    const int maxR = std::max(1, knownF.maxRange);
                    const int rawM = std::max(0, fp.movement);
                    const int moveB = unitCanMoveAndFire(ki) ? rawM : 0;
                    double hpF = restored ? deterredHp : static_cast<double>(effSteps);
                    if (!restored)
                    {
                        if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                            hpF = it->second;
                    }
                    if (hpF > 0.0)
                        coverUnits.push_back({ki, cand.destination, hpF, moveB, minR, maxR, fp.replacementCost, rawM});
                }
                continue;
            }
            if (ki >= 0 && ki < static_cast<int>(m_local.units.size()))
            {
                survivingCappers.push_back({ki, cand.destination,
                                            std::max(1, m_local.units[static_cast<std::size_t>(ki)].movement)});
            }
            if (!cand.capture.has_value()) continue;
            const bool hasKnown = ki >= 0 && ki < static_cast<int>(m_knowledge.units().size());
            const int capRate = hasKnown ? m_knowledge.units()[static_cast<std::size_t>(ki)].captureRate : UNIT_HP_STEPS;
            const int origPts = hasKnown ? m_knowledge.units()[static_cast<std::size_t>(ki)].capturePoints : 0;
            const int origHp = hasKnown ? m_knowledge.units()[static_cast<std::size_t>(ki)].hpRounded : UNIT_HP_STEPS;
            const int carried = (cand.destination == cand.origin ? origPts : 0) + capRate;
            double realHp = restored ? deterredHp : static_cast<double>(effSteps);
            if (!restored)
            {
                if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                    realHp = it->second;
            }
            if (m_fast && cand.destination.x >= 0 && cand.destination.x < m_local.width &&
                cand.destination.y >= 0 && cand.destination.y < m_local.height)
            {
                const std::size_t nCell = static_cast<std::size_t>(cand.destination.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(cand.destination.x);
                const std::int32_t nIdx = nCell < m_fast->nodeIndexByCell.size() ? m_fast->nodeIndexByCell[nCell] : -1;
                if (nIdx >= 0 && static_cast<std::size_t>(nIdx) < nodeCount)
                {
                    if (carried >= capPts)
                        finishingNow[static_cast<std::size_t>(nIdx)] = true;
                    else
                        activeCapper[static_cast<std::size_t>(nIdx)] = ActiveNodeCapper{ki, carried, realHp, effSteps, capRate, origHp};
                }
            }
            else
            {
                for (std::size_t n = 0; n < nodeCount; ++n)
                {
                    if (m_stockContext.nodeTile(n) == cand.destination)
                    {
                        if (carried >= capPts)
                            finishingNow[n] = true;
                        else
                            activeCapper[n] = ActiveNodeCapper{ki, carried, realHp, effSteps, capRate, origHp};
                        break;
                    }
                }
            }
        }
        for (const auto & obs : m_local.observedDefenders)
        {
            const int ki = obs.knowledgeIndex;
            if (ki < 0 || ki >= static_cast<int>(m_local.units.size()) ||
                seenCapperKi[static_cast<std::size_t>(ki)] != 0 ||
                std::ranges::find(vacateKills, ki) != vacateKills.end())
                continue;
            double deterredHp = 0.0;
            double hpObs = obs.facts ? obs.facts->actorRealHp : UNIFIED_HP_STEPS_DOUBLE;
            if (isOnlyHitByDeterred(eval, ki, deterredShooters, deterredHp))
                hpObs = deterredHp;
            else if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                hpObs = it->second;
            if (hpObs <= 0.0)
                continue;
            if (obs.stockRow == NO_STOCK_ROW)
            {
                if (ki < static_cast<int>(m_knowledge.units().size()) &&
                    m_knowledge.units()[static_cast<std::size_t>(ki)].hasWeapons)
                {
                    const auto & knownObs = m_knowledge.units()[static_cast<std::size_t>(ki)];
                    const auto & fp = m_local.units[static_cast<std::size_t>(ki)];
                    const int minR = std::max(1, knownObs.minRange);
                    const int maxR = std::max(1, knownObs.maxRange);
                    const int rawM = std::max(0, fp.movement);
                    const int moveB = unitCanMoveAndFire(ki) ? rawM : 0;
                    coverUnits.push_back({ki, obs.tile, hpObs, moveB, minR, maxR, fp.replacementCost, rawM});
                }
                continue;
            }
            survivingCappers.push_back({ki, obs.tile, std::max(1, m_local.units[static_cast<std::size_t>(ki)].movement)});
        }
        std::vector<CaptureCoverActor> defenders;
        std::vector<std::int32_t> killedInF0;
        for (int e = 0; e < static_cast<int>(m_local.units.size()); ++e)
        {
            const auto & ep = m_local.units[static_cast<std::size_t>(e)];
            if (!ep.present || !ep.enemy) continue;
            const bool hasKnownE = e >= 0 && e < static_cast<int>(m_knowledge.units().size());
            const double initialHp = ep.realHp >= 0.0
                ? ep.realHp
                : static_cast<double>(hasKnownE ? m_knowledge.units()[static_cast<std::size_t>(e)].hpRounded : UNIT_HP_STEPS);
            double hpOwn = initialHp;
            if (const auto itOwn = eval.enemyAfterOwn.find(e); itOwn != eval.enemyAfterOwn.end())
                hpOwn = static_cast<double>(itOwn->second);
            if (hpOwn <= 0.0)
            {
                killedInF0.push_back(e);
                continue;
            }
            double hpAfterE0 = hpOwn;
            if (std::ranges::find(deterredShooters, e) == deterredShooters.end())
            {
                if (const auto itReply = eval.enemyReplyHp.find(e); itReply != eval.enemyReplyHp.end())
                    hpAfterE0 = std::min(hpAfterE0, static_cast<double>(itReply->second));
            }
            if (hpAfterE0 <= 0.0)
                continue;
            const TilePoint ePos = (e < static_cast<int>(eval.combatLocations.size()) &&
                                    eval.combatLocations[static_cast<std::size_t>(e)] != INVALID_TILE)
                ? eval.combatLocations[static_cast<std::size_t>(e)]
                : ep.tile;
            const int minR = hasKnownE ? std::max(1, m_knowledge.units()[static_cast<std::size_t>(e)].minRange) : 1;
            const int maxR = hasKnownE ? std::max(1, m_knowledge.units()[static_cast<std::size_t>(e)].maxRange) : 1;
            const int moveB = unitCanMoveAndFire(e) ? std::max(0, ep.movement) : 0;
            defenders.push_back({e, ePos, hpAfterE0, moveB, minR, maxR, ep.replacementCost});
        }
        const std::uint32_t occEnemyGen = nextOccEnemyGen();
        for (const auto & d : defenders)
        {
            if (d.pos.x >= 0 && d.pos.x < m_local.width && d.pos.y >= 0 && d.pos.y < m_local.height)
            {
                const std::size_t idx = static_cast<std::size_t>(d.pos.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(d.pos.x);
                m_occEnemyGen[idx] = occEnemyGen;
                m_occEnemyKi[idx] = d.ki;
            }
        }
        const std::uint32_t occFriendlyGen = nextOccFriendlyGen();
        std::vector<std::uint8_t> friendlyActorKi(m_local.units.size(), 0);
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            if (ki >= 0 && ki < static_cast<int>(friendlyActorKi.size()))
                friendlyActorKi[static_cast<std::size_t>(ki)] = 1;
            if (actor.stepsAfterReply <= 0 || std::ranges::find(vacateKills, ki) != vacateKills.end())
                continue;
            const TilePoint fPos = member.candidates[static_cast<std::size_t>(actor.candidateIndex)].destination;
            const bool exposedIndirectBlocker =
                ki >= 0 && ki < static_cast<int>(m_knowledge.units().size()) &&
                m_knowledge.units()[static_cast<std::size_t>(ki)].minRange > 1 &&
                std::ranges::any_of(defenders, [&](const CaptureCoverActor & d) {
                    return canEnemyReachAttackOccupied(d.ki, d.pos, fPos, d.moveBudget, d.strikeRange, d.maxRange, 0) &&
                        maxWeaponBaseDamage(d.ki, ki, d.strikeRange) > 0.0;
                });
            if (!exposedIndirectBlocker &&
                fPos.x >= 0 && fPos.x < m_local.width && fPos.y >= 0 && fPos.y < m_local.height)
            {
                const std::size_t idx = static_cast<std::size_t>(fPos.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(fPos.x);
                m_occFriendlyGen[idx] = occFriendlyGen;
                m_occFriendlyKi[idx] = ki;
            }
        }
        for (int ki = 0; ki < static_cast<int>(m_local.units.size()); ++ki)
        {
            if (friendlyActorKi[static_cast<std::size_t>(ki)] != 0) continue;
            const auto & fp = m_local.units[static_cast<std::size_t>(ki)];
            if (!fp.present || fp.enemy || fp.tile == INVALID_TILE ||
                std::ranges::find(vacateKills, ki) != vacateKills.end())
                continue;
            if (fp.tile.x >= 0 && fp.tile.x < m_local.width && fp.tile.y >= 0 && fp.tile.y < m_local.height)
            {
                const std::size_t idx = static_cast<std::size_t>(fp.tile.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(fp.tile.x);
                m_occFriendlyGen[idx] = occFriendlyGen;
                m_occFriendlyKi[idx] = ki;
            }
        }
        std::erase_if(coverUnits, [&](const CaptureCoverActor & fc) {
            if (fc.strikeRange <= 1)
                return false;
            return std::ranges::any_of(defenders, [&](const CaptureCoverActor & d) {
                return manhattanDistance(fc.pos, d.pos) < fc.strikeRange &&
                    canEnemyReachAttackOccupied(d.ki, d.pos, fc.pos, d.moveBudget, d.strikeRange, d.maxRange,
                                                occFriendlyGen) &&
                    maxWeaponBaseDamage(d.ki, fc.ki, d.strikeRange) > 0.0;
            });
        });
        struct UncoveredDefender
        {
            const CaptureCoverActor * d{nullptr};
            double effHp{0.0};
            double baseDmg{0.0};
            std::uint8_t adjMask{0};
        };
        std::vector<UncoveredDefender> uncovered;
        std::vector<std::uint8_t> usedCover(coverUnits.size(), 0);
        const std::int32_t horizon = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        const bool hasOvermatchSurplus = m_fast && m_fast->overmatch.evalGen != 0 &&
            !m_fast->overmatch.uncoveredEnemyKis.empty();
        if (m_fast)
            m_fast->overmatch.nodeEnemyOverrunTurn.assign(nodeCount, horizon);
        // Check if uncovered enemy combat surplus overruns tile before capFinishTurn without non-conceded friendly cover.
        const auto checkOverrunBySurplus = [&](std::size_t n, TilePoint tile, int capKi,
                                               int capFinishTurn, int baseCarried, double baseHp,
                                               int capOrigRate, int capOrigHp) -> bool {
            if (!hasOvermatchSurplus || capFinishTurn >= horizon)
                return false;
            const auto & ov = m_fast->overmatch;
            const TerrainDefenseRule defRule = m_local.defense ? m_local.defense(capKi, tile) : TerrainDefenseRule{};
            double simHp = baseHp;
            int earliestHitTurn = horizon;
            for (std::size_t ui = 0; ui < ov.uncoveredEnemyKis.size(); ++ui)
            {
                const int eKi = ov.uncoveredEnemyKis[ui];
                const double eRemHp = ov.uncoveredEnemyRemHp[ui];
                const TilePoint ePos = ov.uncoveredEnemyPos[ui];
                if (eKi < 0 || eKi >= static_cast<int>(m_local.units.size()) || eRemHp <= 0.0 || ePos == INVALID_TILE)
                    continue;
                const auto [eMinR, eMaxR] = unitAttackRange(eKi);
                const double bDmg = maxWeaponBaseDamage(eKi, capKi, eMinR);
                if (bDmg <= 0.0)
                    continue;
                const int eMove = std::max(0, m_local.units[static_cast<std::size_t>(eKi)].movement);
                const int eMc = attackRingPathCost(eKi, ePos, tile, eMinR, eMaxR);
                if (eMc >= UNIFIED_UNREACHABLE_COST)
                    continue;
                const bool eCanMoveFire = unitCanMoveAndFire(eKi);
                const int eArrive = eCanMoveFire
                    ? (eMc == 0 ? 1 : (eMove > 0 ? std::max(1, (eMc + eMove - 1) / eMove) : horizon))
                    : (eMc == 0 ? 1 : (eMove > 0 ? 1 + (std::max(1, eMc) + eMove - 1) / eMove : horizon));
                if (eArrive > capFinishTurn || eArrive >= horizon)
                    continue;
                const bool hasUnconcededCover = std::ranges::any_of(coverUnits, [&](const CaptureCoverActor & fc) {
                    if (fc.ki == capKi)
                        return false;
                    if (fc.ki >= 0 && static_cast<std::size_t>(fc.ki) < ov.friendlyConcededMask.size() &&
                        ov.friendlyConcededMask[static_cast<std::size_t>(fc.ki)] != 0)
                        return false;
                    const double cBase = maxWeaponBaseDamage(fc.ki, eKi, fc.strikeRange);
                    if (cBase <= 0.0)
                        return false;
                    const int cMc = attackRingPathCost(fc.ki, fc.pos, tile, fc.strikeRange, fc.maxRange);
                    if (cMc >= UNIFIED_UNREACHABLE_COST)
                        return false;
                    const int cMove = std::max(0, fc.rawMove);
                    const int cArrive = unitCanMoveAndFire(fc.ki)
                        ? (cMc == 0 ? 1 : (cMove > 0 ? std::max(1, (cMc + cMove - 1) / cMove) : horizon))
                        : (cMc == 0 ? 1 : (cMove > 0 ? 1 + (std::max(1, cMc) + cMove - 1) / cMove : horizon));
                    return cArrive <= eArrive;
                });
                if (hasUnconcededCover)
                    continue;
                const double hit = engineShotDamage(terrainReducedDamage(defRule, bDmg, eRemHp, ceilHpSteps(simHp)));
                if (hit <= 0.0)
                    continue;
                simHp = engineHpAfterReply(simHp, hit);
                earliestHitTurn = std::min(earliestHitTurn, eArrive);
                if (simHp <= 0.0)
                    break;
            }
            if (earliestHitTurn >= horizon)
                return false;
            const int remSteps = ceilHpSteps(simHp);
            const int remRate = replyCaptureRate(capOrigRate, std::max(0, capOrigHp - remSteps), remSteps <= 0);
            const int remCapTurns = std::max(0, capFinishTurn - earliestHitTurn + 1);
            if (remSteps <= 0 || remRate <= 0 || baseCarried + remRate * remCapTurns < capPts)
            {
                if (n < m_fast->overmatch.nodeEnemyOverrunTurn.size())
                    m_fast->overmatch.nodeEnemyOverrunTurn[n] = earliestHitTurn;
                return true;
            }
            return false;
        };
        for (std::size_t n = 0; n < nodeCount; ++n)
        {
            if (finishingNow[n]) continue;
            const TilePoint tile = m_stockContext.nodeTile(n);
            if (tile == INVALID_TILE) continue;
            const bool maybeNearEnemyFactory = (m_fast && n < m_fast->nodeNearEnemyFactory.size())
                ? (m_fast->nodeNearEnemyFactory[n] != 0)
                : !m_enemyCapperFactories.empty();
            const bool nearUnblockedEnemyFactory = maybeNearEnemyFactory &&
                std::ranges::any_of(m_enemyCapperFactories, [&](TilePoint f) {
                    if (f.x >= 0 && f.x < m_local.width && f.y >= 0 && f.y < m_local.height)
                    {
                        const std::size_t fIdx = static_cast<std::size_t>(f.y) * static_cast<std::size_t>(m_local.width) +
                            static_cast<std::size_t>(f.x);
                        if (m_occFriendlyGen[fIdx] == occFriendlyGen)
                            return false;
                    }
                    return enemyFactoryThreatensTile(f, tile);
                });
            const OwnerSign owner = m_stockContext.nodeOwner(n);
            int capperArriveTurns = 1;
            if (!activeCapper[n])
            {
                if (owner == OwnerSign::Neutral)
                {
                    if (nearUnblockedEnemyFactory || m_stockContext.enemyClaimsNeutralBeforeUs(n, killedInF0))
                    {
                        blocked[n] = 1;
                        continue;
                    }
                    if (hasOvermatchSurplus && !survivingCappers.empty())
                    {
                        int minArrive = UNIFIED_UNREACHABLE_COST;
                        for (const auto & sc : survivingCappers)
                        {
                            const int pathCost = gridMoveCostForUnit(sc.ki, sc.pos, tile);
                            if (pathCost < UNIFIED_UNREACHABLE_COST)
                                minArrive = std::min(minArrive, std::max(1, (pathCost + sc.move - 1) / sc.move));
                        }
                        if (minArrive < UNIFIED_UNREACHABLE_COST)
                        {
                            const int capTurns = (capPts + UNIT_HP_STEPS - 1) / UNIT_HP_STEPS;
                            if (checkOverrunBySurplus(n, tile, m_sampleCapperKi, minArrive + capTurns - 1, 0,
                                                      static_cast<double>(UNIT_HP_STEPS), UNIT_HP_STEPS, UNIT_HP_STEPS))
                                blocked[n] = 1;
                        }
                    }
                    continue;
                }
                if (owner != OwnerSign::Enemy) continue;
                int minArrive = UNIFIED_UNREACHABLE_COST;
                for (const auto & sc : survivingCappers)
                {
                    const int pathCost = gridMoveCostForUnit(sc.ki, sc.pos, tile);
                    if (pathCost < UNIFIED_UNREACHABLE_COST)
                        minArrive = std::min(minArrive, std::max(1, (pathCost + sc.move - 1) / sc.move));
                }
                if (minArrive >= UNIFIED_UNREACHABLE_COST)
                {
                    blocked[n] = 1;
                    continue;
                }
                capperArriveTurns = minArrive;
                if (nearUnblockedEnemyFactory)
                {
                    // Only on-station combat cover (within 1 turn of movement) can escort a capture inside an enemy factory ring.
                    const bool escortedAtArrival = std::ranges::any_of(coverUnits, [&](const CaptureCoverActor & fc) {
                        const int mb = unitCanMoveAndFire(fc.ki) ? fc.rawMove : 0;
                        if (fc.strikeRange > 1)
                        {
                            const int capGrid = (m_sampleCapperKi >= 0 && m_sampleCapperKi < static_cast<int>(m_local.units.size()))
                                ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(m_sampleCapperKi)]) : -1;
                            const MobilityCostGrid * gridPtr = (capGrid >= 0 && capGrid < static_cast<int>(m_local.grids.size()))
                                ? &m_local.grids[static_cast<std::size_t>(capGrid)] : nullptr;
                            std::uint8_t adjMask = 0;
                            for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                            {
                                const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                                const TilePoint adj{tile.x + step.dx, tile.y + step.dy};
                                if (adj == fc.pos || adj.x < 0 || adj.x >= m_local.width ||
                                    adj.y < 0 || adj.y >= m_local.height)
                                    continue;
                                if (gridPtr != nullptr && !tileEnterable(*gridPtr, adj))
                                    continue;
                                adjMask |= static_cast<std::uint8_t>(1u << dirIdx);
                            }
                            if (adjMask != 0)
                                return indirectCoversMeleeSquares(
                                    fc.ki, fc.pos, mb, fc.strikeRange, fc.maxRange, tile, adjMask, occEnemyGen);
                        }
                        return canFriendlyReachAttackOccupied(fc.ki, fc.pos, tile, mb, fc.strikeRange, fc.maxRange, occEnemyGen);
                    });
                    if (!escortedAtArrival)
                    {
                        blocked[n] = 1;
                        continue;
                    }
                }
            }
            const int capKi = activeCapper[n] && activeCapper[n]->capperKi >= 0
                ? activeCapper[n]->capperKi : m_sampleCapperKi;
            const int baseCarried = activeCapper[n] ? activeCapper[n]->carried : 0;
            const double baseHp = activeCapper[n] ? activeCapper[n]->realHp : static_cast<double>(UNIT_HP_STEPS);
            const int baseSteps = activeCapper[n] ? activeCapper[n]->steps : UNIT_HP_STEPS;
            const int capOrigRate = activeCapper[n] ? activeCapper[n]->capRate : UNIT_HP_STEPS;
            const int capOrigHp = activeCapper[n] ? activeCapper[n]->origHp : UNIT_HP_STEPS;
            const TerrainDefenseRule defRule = m_local.defense
                ? m_local.defense(capKi, tile) : TerrainDefenseRule{};

            // Evaluate conserved E1/E2 responder pressure on unscreened captures with distinct melee slots.
            uncovered.clear();
            std::fill(usedCover.begin(), usedCover.end(), 0);
            for (const auto & d : defenders)
            {
                const double baseDmg = maxWeaponBaseDamage(d.ki, capKi, d.strikeRange);
                if (baseDmg <= 0.0) continue;
                std::uint8_t adjMask = 0;
                if (d.maxRange == 1)
                {
                    for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                    {
                        const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                        const TilePoint adj{tile.x + step.dx, tile.y + step.dy};
                        if (canEnemyReachFiringSquare(d.ki, d.pos, adj, d.moveBudget, occFriendlyGen))
                            adjMask |= static_cast<std::uint8_t>(1u << dirIdx);
                    }
                    if (adjMask == 0)
                        continue;
                }
                else if (!canEnemyReachAttackOccupied(d.ki, d.pos, tile, d.moveBudget, d.strikeRange, d.maxRange,
                                                      occFriendlyGen))
                {
                    continue;
                }
                double effHp = d.hp;
                bool eliminatedByCover = false;
                for (std::size_t ci = 0; ci < coverUnits.size(); ++ci)
                {
                    if (usedCover[ci] != 0)
                        continue;
                    CaptureCoverActor effFc = coverUnits[ci];
                    if (effFc.ki == capKi)
                        continue;
                    if (!activeCapper[n])
                    {
                        effFc.moveBudget = unitCanMoveAndFire(effFc.ki) ? effFc.rawMove : 0;
                    }
                    const auto afterD = defenderHpAfterCover(effFc, d, tile, occEnemyGen, occFriendlyGen);
                    if (!afterD.has_value())
                        continue;
                    usedCover[ci] = 1;
                    if (*afterD <= 0.0)
                    {
                        eliminatedByCover = true;
                    }
                    else
                    {
                        effHp = *afterD;
                    }
                    break;
                }
                if (eliminatedByCover) continue;
                uncovered.push_back({&d, effHp, baseDmg, adjMask});
            }
            std::stable_sort(uncovered.begin(), uncovered.end(), [](const UncoveredDefender & a, const UncoveredDefender & b) {
                const double sa = a.baseDmg * a.effHp;
                const double sb = b.baseDmg * b.effHp;
                if (sa != sb) return sa > sb;
                return std::popcount(a.adjMask) < std::popcount(b.adjMask);
            });
            // An active F0 capper surviving E0 takes its F1 capture step before E1 happens.
            int carriedBeforeE1 = baseCarried;
            if (activeCapper[n])
            {
                const int rateAtF1 = replyCaptureRate(
                    capOrigRate, std::max(0, capOrigHp - baseSteps), false);
                carriedBeforeE1 += rateAtF1;
                if (carriedBeforeE1 >= capPts) continue;
            }
            double remHpAfterE1 = baseHp;
            int remStepsAfterE1 = baseSteps;
            bool anyUncoveredHit = false;
            double strongestFollowupBase = 0.0;
            double strongestFollowupHp = 0.0;
            std::uint8_t usedAdjMask = 0;
            for (const auto & item : uncovered)
            {
                const auto & d = *item.d;
                if (d.strikeRange == 1)
                {
                    const std::uint8_t freeMask = static_cast<std::uint8_t>(item.adjMask & ~usedAdjMask);
                    if (freeMask == 0)
                        continue;
                    for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                    {
                        if ((freeMask & static_cast<std::uint8_t>(1u << dirIdx)) != 0)
                        {
                            usedAdjMask |= static_cast<std::uint8_t>(1u << dirIdx);
                            break;
                        }
                    }
                }
                anyUncoveredHit = true;
                const double e1Hit = engineShotDamage(terrainReducedDamage(defRule, item.baseDmg, item.effHp, remStepsAfterE1));
                remHpAfterE1 = engineHpAfterReply(remHpAfterE1, e1Hit);
                remStepsAfterE1 = ceilHpSteps(remHpAfterE1);
                if (item.baseDmg * item.effHp > strongestFollowupBase * strongestFollowupHp)
                {
                    strongestFollowupBase = item.baseDmg;
                    strongestFollowupHp = item.effHp;
                }
                if (remStepsAfterE1 <= 0) break;
            }
            if (!anyUncoveredHit)
            {
                if (hasOvermatchSurplus)
                {
                    const int capTurnsRem = activeCapper[n]
                        ? std::max(1, (std::max(0, capPts - carriedBeforeE1) + std::max(1, capOrigRate) - 1) / std::max(1, capOrigRate))
                        : (capPts + UNIT_HP_STEPS - 1) / UNIT_HP_STEPS;
                    const int capFinTurn = activeCapper[n] ? (1 + capTurnsRem) : (capperArriveTurns + capTurnsRem - 1);
                    if (checkOverrunBySurplus(n, tile, capKi, capFinTurn, carriedBeforeE1, baseHp, capOrigRate, capOrigHp))
                        blocked[n] = 1;
                }
                continue;
            }
            if (remStepsAfterE1 <= 0)
            {
                blocked[n] = 1;
                continue;
            }
            const int rateAfterE1 = replyCaptureRate(
                capOrigRate, std::max(0, capOrigHp - remStepsAfterE1), false);
            if (carriedBeforeE1 + rateAfterE1 >= capPts) continue;
            const double e2Hit = engineShotDamage(
                terrainReducedDamage(defRule, strongestFollowupBase, strongestFollowupHp, remStepsAfterE1));
            const double hp2 = engineHpAfterReply(remHpAfterE1, e2Hit);
            const int s2 = ceilHpSteps(hp2);
            const int rateAfterE2 = replyCaptureRate(
                capOrigRate, std::max(0, capOrigHp - s2), s2 <= 0);
            if (s2 <= 0 || carriedBeforeE1 + rateAfterE1 + rateAfterE2 < capPts)
                blocked[n] = 1;
        }
        return blocked;
    }

    MilliFunds UnifiedTeamEvaluator::cachedPostReplyStock(const ReplyPassEvaluation & eval,
                                    std::span<const int> vacateKills,
                                    std::span<const int> deterredShooters)
    {
        if (m_zeroFactoryRepairMode)
            return computeZeroFactoryRepairPropertyValue(eval, vacateKills, deterredShooters);
        ContinuationKey key = eval.afterReply;
        std::vector<int> loadedStockRows;
        for (const auto & actor : eval.actors)
        {
            if (actor.stockRow == NO_STOCK_ROW)
                continue;
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            if (!isTransportLoadBundle(cand.source.bundle))
                continue;
            loadedStockRows.push_back(actor.stockRow);
            for (CanonicalPlanActionKey & act : key)
            {
                if (act.row() == actor.stockRow)
                {
                    if (const auto updated = CanonicalPlanActionKey::checkedFromAction(
                            actor.stockRow, act.x(), act.y(), false, act.stepsLost(), true);
                        updated.has_value())
                    {
                        act = *updated;
                    }
                }
            }
        }
        if (!deterredShooters.empty())
        {
            for (const auto & actor : eval.actors)
            {
                if (actor.stockRow == NO_STOCK_ROW)
                    continue;
                const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const int ki = member.knowledgeUnitIndex;
                if (std::ranges::find(vacateKills, ki) != vacateKills.end())
                    continue;
                double deterredHp = 0.0;
                if (!isOnlyHitByDeterred(eval, ki, deterredShooters, deterredHp))
                    continue;
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                if (isTransportLoadBundle(cand.source.bundle))
                    continue;
                const int lostOwn = std::max(0, actor.dayStartSteps - actor.stepsAfterOwnActions);
                const bool deadOwn = actor.stepsAfterOwnActions <= 0;
                for (CanonicalPlanActionKey & act : key)
                {
                    if (act.row() == actor.stockRow)
                    {
                        if (const auto updated = CanonicalPlanActionKey::checkedFromAction(
                                actor.stockRow, cand.destination.x, cand.destination.y,
                                cand.capture.has_value() && !deadOwn, lostOwn, deadOwn);
                            updated.has_value())
                        {
                            act = *updated;
                        }
                    }
                }
            }
        }
        for (const int killedKi : vacateKills)
        {
            int row = NO_STOCK_ROW;
            if (m_fast && killedKi >= 0 && static_cast<std::size_t>(killedKi) < m_fast->actorStockRowByKi.size())
            {
                row = m_fast->actorStockRowByKi[static_cast<std::size_t>(killedKi)];
            }
            else
            {
                for (const auto & member : m_problem.actors())
                {
                    if (member.knowledgeUnitIndex == killedKi)
                    {
                        row = member.stockRow;
                        break;
                    }
                }
            }
            if (row == NO_STOCK_ROW)
                continue;
            for (CanonicalPlanActionKey & act : key)
            {
                if (act.row() == row)
                {
                    if (const auto updated = CanonicalPlanActionKey::checkedFromAction(
                            row, act.x(), act.y(), false, act.stepsLost(), true);
                        updated.has_value())
                    {
                        act = *updated;
                    }
                }
            }
        }
        const std::vector<std::uint8_t> blocked = computeBlockedStockNodes(eval, vacateKills, deterredShooters);
        struct KilledCapperRow
        {
            int stockRow{NO_STOCK_ROW};
            int ki{NO_UNIT};
            int move{1};
            MilliFunds cost{0};
        };
        std::vector<KilledCapperRow> killedCappers;
        if (m_stockContext.valid() && !m_friendlyCapperFactories.empty())
        {
            for (const CanonicalPlanActionKey & act : key)
            {
                if (!act.destroyed() && act.stepsLost() <= 0)
                    continue;
                if (std::ranges::find(loadedStockRows, act.row()) != loadedStockRows.end())
                    continue;
                for (const auto & actor : eval.actors)
                {
                    if (actor.stockRow != act.row())
                        continue;
                    const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                    const int ki = member.knowledgeUnitIndex;
                    if (ki >= 0 && ki < static_cast<int>(m_local.units.size()))
                    {
                        const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
                        killedCappers.push_back({act.row(), ki, std::max(1, pawn.movement), pawn.replacementCost});
                    }
                    break;
                }
            }
        }
        bool enemyStartsOnOwnFactory = false;
        if (!killedCappers.empty())
        {
            for (const TilePoint f : m_friendlyCapperFactories)
            {
                for (const auto & up : m_local.units)
                {
                    if (up.present && up.enemy && up.tile == f)
                    {
                        enemyStartsOnOwnFactory = true;
                        break;
                    }
                }
                if (enemyStartsOnOwnFactory)
                    break;
            }
        }
        const bool canUseSeqCache = killedCappers.empty() || !enemyStartsOnOwnFactory;
        SeqStockCacheKey fastKey{key, blocked};
        if (canUseSeqCache)
        {
            if (m_fast)
            {
                if (const auto it = m_fast->seqStockCache.find(fastKey); it != m_fast->seqStockCache.end())
                    return it->second;
            }
            else if (const auto it = m_seqStockCache.find(std::pair{key, blocked}); it != m_seqStockCache.end())
            {
                return it->second;
            }
        }
        if (m_stockContext.valid())
        {
            if (!m_stockTuned)
            {
                const auto tuned = m_stockContext.tune(key, UNIFIED_STOCK_TUNE_ROUNDS);
                m_stockTuned = true;
                if (tuned.status == ReplyStockStatus::Valid && tuned.floor.status == ReplyStockStatus::Valid)
                    m_baselineFloor = tuned.floor;
                if (m_stockContext.priceVersion() == 0)
                {
                    const std::vector<MilliFunds> zeroPrices(m_stockContext.nodeCount(), 0);
                    m_stockContext.installPrices(zeroPrices);
                }
            }
            const auto owned = m_stockContext.owned(key);
            const auto floor = m_stockContext.floor(
                key, m_baselineFloor.status == ReplyStockStatus::Valid ? &m_baselineFloor : nullptr, blocked, true);
            if (owned.status == ReplyStockStatus::Valid && floor.status == ReplyStockStatus::Valid)
            {
                const std::int32_t h = m_stockField.horizonTurns() > 0
                    ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
                const MilliFunds spawnGain = scalePaybackToRelevanceHorizon(
                    m_stockContext.futureFactorySpawnGain(key, floor, m_properties, m_knowledge.observerId(), blocked),
                    h);
                const MilliFunds strategicBonus =
                    computeStrategicCaptureBonus(eval, blocked, &floor, vacateKills, deterredShooters);
                const MilliFunds expansionGain = spawnGain > 0 ? std::max(spawnGain, strategicBonus) : strategicBonus;
                // Symmetrically bound genuinely killed friendly cappers' stock loss by replacement delay from unblocked own capper factories.
                MilliFunds replacementRecovery = 0;
                if (!killedCappers.empty() && h > 2)
                {
                    ContinuationKey aliveKey;
                    aliveKey.reserve(key.size());
                    for (const CanonicalPlanActionKey & act : key)
                    {
                        const bool isKilledCap = std::ranges::any_of(killedCappers, [&](const KilledCapperRow & kc) {
                            return kc.stockRow == act.row();
                        });
                        if (!isKilledCap)
                            aliveKey.push_back(act);
                    }
                    const auto aliveFloor = m_stockContext.floor(aliveKey, &floor, blocked, true);
                    if (aliveFloor.status == ReplyStockStatus::Valid && aliveFloor.floor > floor.floor)
                    {
                        const std::size_t nodeCount = m_stockContext.nodeCount();
                        const int capPts = std::max(1, m_stockField.capturePointsToCapture());
                        const int capTurns = (capPts + UNIT_HP_STEPS - 1) / UNIT_HP_STEPS;
                        std::vector<std::int32_t> deadClaimTurn(nodeCount, h);
                        for (const auto & w : floor.witness)
                        {
                            for (const auto & st : w.steps)
                            {
                                if (st.node >= 0 && static_cast<std::size_t>(st.node) < nodeCount)
                                    deadClaimTurn[static_cast<std::size_t>(st.node)] =
                                        std::min(deadClaimTurn[static_cast<std::size_t>(st.node)], st.turn);
                            }
                        }
                        MilliFunds ownIncome = 0;
                        for (const auto & op : m_ownCapturableProperties)
                            RelativeStockDetail::checkedAdd(ownIncome, op.income.oursPerTurn);
                        std::vector<TilePoint> openFactories;
                        openFactories.reserve(m_friendlyCapperFactories.size());
                        for (const TilePoint f : m_friendlyCapperFactories)
                        {
                            bool enemyBlocks = false;
                            for (int e = 0; e < static_cast<int>(m_local.units.size()); ++e)
                            {
                                const auto & ep = m_local.units[static_cast<std::size_t>(e)];
                                if (!ep.present || !ep.enemy || ep.tile != f)
                                    continue;
                                double hpE = ep.realHp >= 0.0
                                    ? ep.realHp
                                    : (e < static_cast<int>(m_knowledge.units().size())
                                           ? static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(e)].hpRounded)
                                           : UNIFIED_HP_STEPS_DOUBLE);
                                if (const auto itR = eval.enemyReplyHp.find(e); itR != eval.enemyReplyHp.end())
                                    hpE = static_cast<double>(itR->second);
                                else if (const auto itO = eval.enemyAfterOwn.find(e); itO != eval.enemyAfterOwn.end())
                                    hpE = static_cast<double>(itO->second);
                                if (hpE > 0.0)
                                {
                                    enemyBlocks = true;
                                    break;
                                }
                            }
                            if (!enemyBlocks)
                                openFactories.push_back(f);
                        }
                        std::vector<std::uint8_t> creditedNode(nodeCount, 0);
                        for (const auto & kc : killedCappers)
                        {
                            if (openFactories.empty())
                                break;
                            if (m_local.observerFunds >= 0 && m_local.observerFunds + ownIncome < kc.cost)
                                continue;
                            const SequentialRowWitness * rowWit = nullptr;
                            for (const auto & w : aliveFloor.witness)
                            {
                                if (w.row == kc.stockRow)
                                {
                                    rowWit = &w;
                                    break;
                                }
                            }
                            if (rowWit == nullptr || rowWit->steps.empty())
                                continue;
                            MilliFunds bestRec = 0;
                            std::vector<std::size_t> bestNodes;
                            for (const TilePoint f : openFactories)
                            {
                                TilePoint curTile = f;
                                int curTurn = 1;
                                MilliFunds candRec = 0;
                                std::vector<std::size_t> candNodes;
                                for (const auto & st : rowWit->steps)
                                {
                                    if (st.node < 0 || static_cast<std::size_t>(st.node) >= nodeCount)
                                        continue;
                                    const std::size_t n = static_cast<std::size_t>(st.node);
                                    if (creditedNode[n] != 0 || deadClaimTurn[n] <= st.turn)
                                        continue;
                                    const TilePoint nTile = m_stockContext.nodeTile(n);
                                    if (nTile == INVALID_TILE)
                                        continue;
                                    const int dist = gridMoveCostForUnit(kc.ki, curTile, nTile);
                                    if (dist >= UNIFIED_UNREACHABLE_COST)
                                        continue;
                                    const int moveTurns = std::max(1, (dist + kc.move - 1) / kc.move);
                                    const int finishTurn = curTurn + moveTurns + capTurns - 1;
                                    if (finishTurn >= deadClaimTurn[n] || finishTurn >= h)
                                        continue;
                                    const auto propIt = std::ranges::find_if(m_properties, [&](const PropertyFacts & pf) {
                                        return pf.x == nTile.x && pf.y == nTile.y;
                                    });
                                    if (propIt == m_properties.end())
                                        continue;
                                    const MilliFunds swing = incomeSwing(
                                        captureIncome(*propIt),
                                        deadClaimTurn[n] - finishTurn,
                                        m_stockContext.nodeOwner(n), OwnerSign::Ours);
                                    if (swing > 0)
                                    {
                                        RelativeStockDetail::checkedAdd(candRec, swing);
                                        candNodes.push_back(n);
                                        curTile = nTile;
                                        curTurn = finishTurn;
                                    }
                                }
                                if (candRec > bestRec)
                                {
                                    bestRec = candRec;
                                    bestNodes.swap(candNodes);
                                }
                            }
                            if (bestRec > 0)
                            {
                                RelativeStockDetail::checkedAdd(replacementRecovery, bestRec);
                                for (const std::size_t n : bestNodes)
                                    creditedNode[n] = 1;
                            }
                        }
                        const MilliFunds maxStockLoss = std::max<MilliFunds>(0, aliveFloor.floor - floor.floor);
                        replacementRecovery = std::min(replacementRecovery, maxStockLoss);
                    }
                }
                MilliFunds stockNet = owned.owned;
                if (RelativeStockDetail::checkedAdd(stockNet, floor.floor) &&
                    RelativeStockDetail::checkedAdd(stockNet, replacementRecovery) &&
                    RelativeStockDetail::checkedSubtract(stockNet, m_stockContext.enemyOptimum()))
                {
                    MilliFunds value = scalePaybackToRelevanceHorizon(stockNet, h);
                    if (RelativeStockDetail::checkedAdd(value, expansionGain))
                    {
                        if (canUseSeqCache)
                        {
                            if (m_fast)
                                m_fast->seqStockCache.emplace(std::move(fastKey), value);
                            else
                                m_seqStockCache.emplace(std::pair{key, blocked}, value);
                        }
                        return value;
                    }
                }
            }
        }
        const std::int32_t h = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        const auto actions = buildPostReplyStockActions(m_problem, m_knowledge, eval);
        MilliFunds fallback = m_stockField.jointStock(actions);
        if (!m_stockContext.valid())
        {
            for (const auto & actor : eval.actors)
            {
                const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const int ki = member.knowledgeUnitIndex;
                double deterredHp = 0.0;
                const int effSteps = isOnlyHitByDeterred(eval, ki, deterredShooters, deterredHp)
                    ? actor.stepsAfterOwnActions : actor.stepsAfterReply;
                if (effSteps <= 0 || std::ranges::find(vacateKills, ki) != vacateKills.end())
                    continue;
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                if (cand.capture.has_value())
                    RelativeStockDetail::checkedAdd(fallback, openRefinementCaptureContinuation(*cand.capture, h));
            }
        }
        fallback = scalePaybackToRelevanceHorizon(fallback, h);
        RelativeStockDetail::checkedAdd(
            fallback, computeStrategicCaptureBonus(eval, blocked, nullptr, vacateKills, deterredShooters));
        if (m_fast)
            m_fast->seqStockCache.emplace(std::move(fastKey), fallback);
        else
            m_seqStockCache.emplace(std::pair{key, blocked}, fallback);
        return fallback;
    }

    MilliFunds UnifiedTeamEvaluator::computeStrategicCaptureBonus(const ReplyPassEvaluation & eval,
                                            std::span<const std::uint8_t> blocked,
                                            const ReplyStockFloor * floor,
                                            std::span<const int> vacateKills,
                                            std::span<const int> deterredShooters) const
    {
        if (m_productionModel == nullptr || !m_productionModel->valid() || m_strategicBonusTiles.empty())
            return 0;
        const std::int32_t stockHorizon = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : UNIFIED_PROD_DEFAULT_HORIZON;
        const std::int32_t horizon = std::max(stockHorizon, m_productionModel->input().horizonTurns);
        const std::int32_t capPts = m_stockField.capturePointsToCapture() > 0
            ? m_stockField.capturePointsToCapture() : UNIFIED_PROD_DEFAULT_CAP_POINTS;
        const bool useSnap = m_fast && m_fast->evalSnap.activeEval == &eval;
        const auto * snapPtr = useSnap ? &m_fast->evalSnap : nullptr;
        const std::uint32_t snapGen = useSnap ? snapPtr->gen : 0;
        std::uint32_t stratGen = 0;
        if (m_fast && m_cellCount > 0)
        {
            if (++m_fast->curStratGen == 0)
            {
                std::fill(m_fast->stratWitnessGen.begin(), m_fast->stratWitnessGen.end(), 0);
                std::fill(m_fast->stratEnemyOccGen.begin(), m_fast->stratEnemyOccGen.end(), 0);
                m_fast->curStratGen = 1;
            }
            stratGen = m_fast->curStratGen;
            if (floor != nullptr && floor->status == ReplyStockStatus::Valid && m_stockContext.valid())
            {
                for (const SequentialRowWitness & rw : floor->witness)
                {
                    for (const SequentialWitnessStep & st : rw.steps)
                    {
                        if (st.node >= 0 && static_cast<std::size_t>(st.node) < m_stockContext.nodeCount())
                        {
                            const TilePoint nt = m_stockContext.nodeTile(static_cast<std::size_t>(st.node));
                            if (nt.x >= 0 && nt.x < m_local.width && nt.y >= 0 && nt.y < m_local.height)
                            {
                                const std::size_t cIdx = static_cast<std::size_t>(nt.y) * static_cast<std::size_t>(m_local.width) +
                                    static_cast<std::size_t>(nt.x);
                                if (m_fast->stratWitnessGen[cIdx] != stratGen || st.turn < m_fast->stratWitnessTurn[cIdx])
                                {
                                    m_fast->stratWitnessGen[cIdx] = stratGen;
                                    m_fast->stratWitnessTurn[cIdx] = st.turn;
                                }
                            }
                        }
                    }
                }
            }
            for (const auto & [ki, initTile] : m_enemyUnits)
            {
                (void)initTile;
                const std::size_t uKi = static_cast<std::size_t>(ki);
                if (useSnap)
                {
                    if (snapPtr->enemyAfterOwnGen[uKi] == snapGen && snapPtr->enemyAfterOwnVal[uKi] <= 0)
                        continue;
                    if (snapPtr->enemyReplyHpGen[uKi] == snapGen && snapPtr->enemyReplyHpVal[uKi] <= 0)
                        continue;
                }
                else
                {
                    if (const auto itOwn = eval.enemyAfterOwn.find(ki);
                        itOwn != eval.enemyAfterOwn.end() && itOwn->second <= 0.0)
                        continue;
                    if (const auto itRep = eval.enemyReplyHp.find(ki);
                        itRep != eval.enemyReplyHp.end() && itRep->second <= 0)
                        continue;
                }
                const TilePoint pos = (ki < static_cast<int>(eval.combatLocations.size()) &&
                                       eval.combatLocations[uKi] != INVALID_TILE)
                    ? eval.combatLocations[uKi]
                    : m_local.units[uKi].tile;
                if (pos.x >= 0 && pos.x < m_local.width && pos.y >= 0 && pos.y < m_local.height)
                {
                    m_fast->stratEnemyOccGen[static_cast<std::size_t>(pos.y) * static_cast<std::size_t>(m_local.width) +
                                             static_cast<std::size_t>(pos.x)] = stratGen;
                }
            }
        }
        std::map<std::pair<std::int32_t, std::int32_t>, std::int32_t> witnessTurnByTile;
        if (stratGen == 0 && floor != nullptr && floor->status == ReplyStockStatus::Valid && m_stockContext.valid())
        {
            for (const SequentialRowWitness & rw : floor->witness)
            {
                for (const SequentialWitnessStep & st : rw.steps)
                {
                    if (st.node >= 0 && static_cast<std::size_t>(st.node) < m_stockContext.nodeCount())
                    {
                        const TilePoint nt = m_stockContext.nodeTile(static_cast<std::size_t>(st.node));
                        auto [it, ins] = witnessTurnByTile.emplace(std::pair{nt.x, nt.y}, st.turn);
                        if (!ins && st.turn < it->second)
                            it->second = st.turn;
                    }
                }
            }
        }
        const auto isTileBlocked = [&](TilePoint tile) {
            if (!m_stockContext.valid())
                return false;
            if (m_fast && tile.x >= 0 && tile.x < m_local.width && tile.y >= 0 && tile.y < m_local.height)
            {
                const std::size_t cIdx = static_cast<std::size_t>(tile.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(tile.x);
                const std::int32_t nIdx = cIdx < m_fast->nodeIndexByCell.size() ? m_fast->nodeIndexByCell[cIdx] : -1;
                return nIdx >= 0 && static_cast<std::size_t>(nIdx) < blocked.size() &&
                    blocked[static_cast<std::size_t>(nIdx)] != 0;
            }
            for (std::size_t n = 0; n < m_stockContext.nodeCount(); ++n)
            {
                if (m_stockContext.nodeTile(n) == tile)
                    return n < blocked.size() && blocked[n] != 0;
            }
            return false;
        };

        const auto isTileOccupiedByEnemy = [&](TilePoint tile) {
            if (stratGen != 0 && tile.x >= 0 && tile.x < m_local.width && tile.y >= 0 && tile.y < m_local.height)
            {
                return m_fast->stratEnemyOccGen[static_cast<std::size_t>(tile.y) * static_cast<std::size_t>(m_local.width) +
                                                static_cast<std::size_t>(tile.x)] == stratGen;
            }
            for (int ki = 0; ki < static_cast<int>(m_local.units.size()); ++ki)
            {
                const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
                if (!pawn.present || !pawn.enemy || pawn.tile == INVALID_TILE)
                    continue;
                if (const auto itOwn = eval.enemyAfterOwn.find(ki);
                    itOwn != eval.enemyAfterOwn.end() && itOwn->second <= 0.0)
                    continue;
                if (const auto itRep = eval.enemyReplyHp.find(ki);
                    itRep != eval.enemyReplyHp.end() && itRep->second <= 0)
                    continue;
                const TilePoint pos = (ki < static_cast<int>(eval.combatLocations.size()) &&
                                       eval.combatLocations[static_cast<std::size_t>(ki)] != INVALID_TILE)
                    ? eval.combatLocations[static_cast<std::size_t>(ki)]
                    : pawn.tile;
                if (pos == tile)
                    return true;
            }
            return false;
        };
        const bool hasValidFloor = floor != nullptr && floor->status == ReplyStockStatus::Valid && m_stockContext.valid();

        MilliFunds total = 0;
        std::vector<int> usedFallbackCappers;
        for (const auto & [tile, owner] : m_strategicBonusTiles)
        {
            (void)owner;
            if (isTileBlocked(tile) || isTileOccupiedByEnemy(tile))
                continue;
            std::int32_t bestOwnTurn = horizon;
            bool hasWitness = false;
            if (stratGen != 0 && tile.x >= 0 && tile.x < m_local.width && tile.y >= 0 && tile.y < m_local.height)
            {
                const std::size_t cIdx = static_cast<std::size_t>(tile.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(tile.x);
                if (m_fast->stratWitnessGen[cIdx] == stratGen)
                {
                    bestOwnTurn = m_fast->stratWitnessTurn[cIdx];
                    hasWitness = true;
                }
            }
            else if (const auto wIt = witnessTurnByTile.find(std::pair{tile.x, tile.y});
                     wIt != witnessTurnByTile.end())
            {
                bestOwnTurn = wIt->second;
                hasWitness = true;
            }
            // Always tighten bestOwnTurn from surviving active cappers on this tile, even when floor already has a witness.
            int activeCapperKi = NO_UNIT;
            for (const auto & actor : eval.actors)
            {
                const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const int ki = member.knowledgeUnitIndex;
                double deterredHp = 0.0;
                const int effSteps = isOnlyHitByDeterred(eval, ki, deterredShooters, deterredHp)
                    ? actor.stepsAfterOwnActions : actor.stepsAfterReply;
                if (effSteps <= 0 || std::ranges::find(vacateKills, ki) != vacateKills.end())
                    continue;
                if (member.stockRow == NO_STOCK_ROW)
                    continue;
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                if (isTransportLoadBundle(cand.source.bundle))
                    continue;
                if (!cand.capture.has_value() || cand.destination != tile)
                    continue;
                if (ki < 0 || ki >= static_cast<int>(m_knowledge.units().size()))
                    continue;
                const auto & known = m_knowledge.units()[static_cast<std::size_t>(ki)];
                const int carried = (cand.destination == cand.origin ? known.capturePoints : 0) + known.captureRate;
                if (carried >= capPts)
                {
                    bestOwnTurn = 0;
                    activeCapperKi = ki;
                    break;
                }
                const int nextRate = replyCaptureRate(
                    known.captureRate, std::max(0, known.hpRounded - effSteps), false);
                if (nextRate > 0)
                {
                    const int remTurns = (capPts - carried + nextRate - 1) / nextRate;
                    if (remTurns < bestOwnTurn)
                    {
                        bestOwnTurn = remTurns;
                        activeCapperKi = ki;
                    }
                }
            }
            if (activeCapperKi != NO_UNIT)
                usedFallbackCappers.push_back(activeCapperKi);
            if (!hasWitness && activeCapperKi == NO_UNIT && !hasValidFloor)
            {
                int bestCapperKi = NO_UNIT;
                for (const auto & actor : eval.actors)
                {
                    const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                    const int ki = member.knowledgeUnitIndex;
                    double deterredHp = 0.0;
                    const int effSteps = isOnlyHitByDeterred(eval, ki, deterredShooters, deterredHp)
                        ? actor.stepsAfterOwnActions : actor.stepsAfterReply;
                    if (effSteps <= 0 || std::ranges::find(vacateKills, ki) != vacateKills.end())
                        continue;
                    if (member.stockRow == NO_STOCK_ROW)
                        continue;
                    if (isTransportLoadBundle(member.candidates[static_cast<std::size_t>(actor.candidateIndex)].source.bundle))
                        continue;
                    if (std::ranges::find(usedFallbackCappers, ki) != usedFallbackCappers.end())
                        continue;
                    if (ki < 0 || ki >= static_cast<int>(m_knowledge.units().size()) ||
                        ki >= static_cast<int>(m_local.units.size()))
                        continue;
                    const auto & known = m_knowledge.units()[static_cast<std::size_t>(ki)];
                    const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                    const int nextRate = replyCaptureRate(
                        known.captureRate, std::max(0, known.hpRounded - effSteps), false);
                    if (nextRate <= 0)
                        continue;
                    const int move = std::max(1, m_local.units[static_cast<std::size_t>(ki)].movement);
                    const int pathCost = tilePathDistance(ki, cand.destination, tile, false);
                    if (pathCost >= UNIFIED_UNREACHABLE_COST)
                        continue;
                    const int moveTurns = (pathCost + move - 1) / move;
                    const int capTurns = (capPts + nextRate - 1) / nextRate;
                    const int ownTurn = std::max(1, moveTurns) + capTurns - 1;
                    if (ownTurn < bestOwnTurn)
                    {
                        bestOwnTurn = ownTurn;
                        bestCapperKi = ki;
                    }
                }
                if (bestCapperKi != NO_UNIT)
                    usedFallbackCappers.push_back(bestCapperKi);
            }
            if (bestOwnTurn < horizon)
            {
                RelativeStockDetail::checkedAdd(
                    total, m_productionModel->combatBonusCaptureValue(tile, bestOwnTurn, horizon));
                RelativeStockDetail::checkedAdd(
                    total, m_productionModel->siteCaptureProductionSurplus(tile, bestOwnTurn, horizon));
            }
        }
        return total;
    }

    MilliFunds UnifiedTeamEvaluator::computeProductionOpenSiteValue(
        const ReplyPassEvaluation & eval, std::span<const int> deterredShooters) const
    {
        if (m_productionModel == nullptr || !m_productionModel->valid() ||
            (m_friendlyFactories.empty() && m_enemyFactories.empty()))
            return 0;

        // Credit sacrifice block on an enemy factory cleared exclusively by active enemy capturers (minimax conservation).
        const auto sacrificeBlockCredit = [&](int blockerKi, TilePoint site) -> MilliFunds {
            const MilliFunds siteDenial = m_productionModel->enemySiteBlockDenial(site);
            if (siteDenial <= 0)
                return 0;
            bool anyShot = false;
            MilliFunds totalForcedCapInterrupt = 0;
            const int horizon = std::max<int>(1, m_stockField.horizonTurns());
            for (const ReplyPassShot & s : eval.shots)
            {
                if (s.targetKnowledge != blockerKi)
                    continue;
                anyShot = true;
                const int e = s.shooterIndex;
                if (e < 0 || e >= static_cast<int>(m_knowledge.units().size()))
                    return 0;
                const auto & knownE = m_knowledge.units()[static_cast<std::size_t>(e)];
                if (!knownE.canCapture || knownE.capturePoints <= 0 || knownE.captureRate <= 0)
                    return 0;
                const auto abandoned = openRefinementCaptureInterruptCredit(
                    m_knowledge, m_stockField, m_properties, e, 0.0);
                MilliFunds capLoss = scalePaybackToRelevanceHorizon(abandoned.delayCredit, horizon);
                if (capLoss <= 0)
                {
                    const auto propIt = std::ranges::find_if(m_properties, [&](const PropertyFacts & p) {
                        return p.capturable && p.capturerIndex == e && p.capturePoints > 0;
                    });
                    if (propIt != m_properties.end())
                    {
                        const int capPts = std::max<int>(1, m_stockField.capturePointsToCapture());
                        const int delayT = std::max<int>(1, (capPts + knownE.captureRate - 1) / knownE.captureRate);
                        capLoss = m_productionModel->enemyCaptureInterruptStrategicValue(
                            {propIt->x, propIt->y}, delayT, horizon);
                    }
                }
                if (capLoss <= 0)
                    return 0;
                RelativeStockDetail::checkedAdd(totalForcedCapInterrupt, capLoss);
            }
            return anyShot ? std::min(siteDenial, totalForcedCapInterrupt) : 0;
        };

        if (m_fast && m_cellCount > 0 && m_friendlyFactories.size() <= UNIFIED_OPEN_SITE_MASK_BITS &&
            m_enemyFactories.size() < static_cast<std::size_t>(std::numeric_limits<std::int16_t>::max()))
        {
            const bool useSnap = m_fast->evalSnap.activeEval == &eval;
            const auto * snapPtr = useSnap ? &m_fast->evalSnap : nullptr;
            const std::uint32_t snapGen = useSnap ? snapPtr->gen : 0;
            std::uint64_t occFriendlyFacMask = 0;
            std::vector<std::uint8_t> blockedEnemyFac(m_enemyFactories.size(), 0);
            std::vector<MilliFunds> sacrificeEnemyFacCredit(m_enemyFactories.size(), 0);
            auto & actorKiSeen = m_fast->indSeenActor;
            actorKiSeen.assign(m_local.units.size(), 0);
            const auto markTile = [&](TilePoint pos, bool isFriendly) {
                if (pos.x < 0 || pos.x >= m_local.width || pos.y < 0 || pos.y >= m_local.height)
                    return;
                const std::size_t cIdx = static_cast<std::size_t>(pos.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(pos.x);
                const std::int8_t ffIdx = m_fast->friendlyFactoryIdxByCell[cIdx];
                if (ffIdx >= 0)
                    occFriendlyFacMask |= (std::uint64_t{1} << static_cast<std::size_t>(ffIdx));
                if (isFriendly)
                {
                    const std::int16_t efIdx = m_fast->enemyFactoryIdxByCell[cIdx];
                    if (efIdx >= 0)
                        blockedEnemyFac[static_cast<std::size_t>(efIdx)] = 1;
                }
            };
            for (const auto & actor : eval.actors)
            {
                const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const int ki = member.knowledgeUnitIndex;
                if (ki >= 0 && ki < static_cast<int>(actorKiSeen.size()))
                    actorKiSeen[static_cast<std::size_t>(ki)] = 1;
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                const TilePoint dest = cand.destination;
                // A passenger executing ACTION_LOAD boards its transport and no longer occupies the embark tile.
                const auto * svcComp = singleComponentOf(cand.source.bundle);
                const bool isLoadAction = svcComp != nullptr && svcComp->kind == ComponentKind::Service &&
                    svcComp->service.serviceKind == ServiceActionKind::Load;
                if (isLoadAction)
                    continue;
                double detHp = 0.0;
                const bool restored = isOnlyHitByDeterred(eval, ki, deterredShooters, detHp);
                const int effSteps = restored ? actor.stepsAfterOwnActions : actor.stepsAfterReply;
                if (effSteps <= 0)
                {
                    if (actor.stepsAfterOwnActions > 0 && dest.x >= 0 && dest.x < m_local.width &&
                        dest.y >= 0 && dest.y < m_local.height)
                    {
                        const std::size_t cIdx =
                            static_cast<std::size_t>(dest.y) * static_cast<std::size_t>(m_local.width) +
                            static_cast<std::size_t>(dest.x);
                        const std::int16_t efIdx = m_fast->enemyFactoryIdxByCell[cIdx];
                        if (efIdx >= 0)
                        {
                            sacrificeEnemyFacCredit[static_cast<std::size_t>(efIdx)] = std::max(
                                sacrificeEnemyFacCredit[static_cast<std::size_t>(efIdx)],
                                sacrificeBlockCredit(ki, dest));
                        }
                    }
                    continue;
                }
                markTile(dest, true);
                if (svcComp != nullptr && svcComp->kind == ComponentKind::Service &&
                    svcComp->service.serviceKind == ServiceActionKind::Unload &&
                    svcComp->service.unloadTile != INVALID_TILE)
                {
                    markTile(svcComp->service.unloadTile, true);
                }
            }
            for (int ki = 0; ki < static_cast<int>(m_local.units.size()); ++ki)
            {
                if (actorKiSeen[static_cast<std::size_t>(ki)] != 0)
                    continue;
                const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
                if (!pawn.present || pawn.tile == INVALID_TILE)
                    continue;
                const std::size_t uKi = static_cast<std::size_t>(ki);
                if (pawn.enemy)
                {
                    if (useSnap)
                    {
                        if (snapPtr->enemyReplyHpGen[uKi] == snapGen && snapPtr->enemyReplyHpVal[uKi] <= 0)
                            continue;
                        if (snapPtr->enemyAfterOwnGen[uKi] == snapGen && snapPtr->enemyAfterOwnVal[uKi] <= 0)
                            continue;
                    }
                    else
                    {
                        if (const auto it = eval.enemyReplyHp.find(ki); it != eval.enemyReplyHp.end() && it->second <= 0)
                            continue;
                        if (const auto itOwn = eval.enemyAfterOwn.find(ki);
                            itOwn != eval.enemyAfterOwn.end() && itOwn->second <= 0.0)
                            continue;
                    }
                }
                else
                {
                    double hpF = pawn.realHp >= 0.0 ? pawn.realHp : static_cast<double>(UNIT_HP_STEPS);
                    if (useSnap)
                    {
                        if (snapPtr->realAfterReplyGen[uKi] == snapGen)
                            hpF = snapPtr->realAfterReplyVal[uKi];
                    }
                    else if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                    {
                        hpF = it->second;
                    }
                    if (hpF <= 0.0)
                        continue;
                }
                const TilePoint pos = (ki < static_cast<int>(eval.combatLocations.size()) &&
                                       eval.combatLocations[uKi] != INVALID_TILE)
                    ? eval.combatLocations[uKi]
                    : pawn.tile;
                markTile(pos, !pawn.enemy);
            }
            MilliFunds totalVal = 0;
            const MilliFunds spendable = m_productionModel->currentFunds();
            if (spendable > 0 && !m_friendlyFactories.empty())
            {
                const std::uint64_t allMask = m_friendlyFactories.size() == UNIFIED_OPEN_SITE_MASK_BITS
                    ? ~std::uint64_t{0}
                    : ((std::uint64_t{1} << m_friendlyFactories.size()) - 1ULL);
                const std::uint64_t openMask = allMask & ~occFriendlyFacMask;
                if (openMask != 0ULL)
                {
                    MilliFunds ownVal = 0;
                    if (const auto it = m_fast->openSiteValueCache.find(openMask);
                        it != m_fast->openSiteValueCache.end())
                    {
                        ownVal = it->second;
                    }
                    else
                    {
                        std::vector<TilePoint> openSites;
                        openSites.reserve(m_friendlyFactories.size());
                        for (std::size_t i = 0; i < m_friendlyFactories.size(); ++i)
                        {
                            if ((openMask & (std::uint64_t{1} << i)) != 0ULL)
                                openSites.push_back(m_friendlyFactories[i]);
                        }
                        ownVal = m_productionModel->marginalOpenSitesValue(openSites, spendable);
                        m_fast->openSiteValueCache.emplace(openMask, ownVal);
                    }
                    RelativeStockDetail::checkedAdd(totalVal, ownVal);
                }
            }
            for (std::size_t ei = 0; ei < m_enemyFactories.size(); ++ei)
            {
                if (blockedEnemyFac[ei] != 0)
                    RelativeStockDetail::checkedAdd(totalVal, m_productionModel->enemySiteBlockDenial(m_enemyFactories[ei]));
                else if (sacrificeEnemyFacCredit[ei] > 0)
                    RelativeStockDetail::checkedAdd(totalVal, sacrificeEnemyFacCredit[ei]);
            }
            return totalVal;
        }

        std::vector<TilePoint> occupied;
        std::vector<TilePoint> friendlySurviving;
        std::vector<std::pair<TilePoint, MilliFunds>> sacrificeCredits;
        occupied.reserve(m_local.units.size());
        friendlySurviving.reserve(m_local.units.size());
        std::vector<std::uint8_t> actorKiSeen(m_local.units.size(), 0);
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            if (ki >= 0 && ki < static_cast<int>(actorKiSeen.size()))
                actorKiSeen[static_cast<std::size_t>(ki)] = 1;
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            const TilePoint dest = cand.destination;
            const auto * svcComp = singleComponentOf(cand.source.bundle);
            const bool isLoadAction = svcComp != nullptr && svcComp->kind == ComponentKind::Service &&
                svcComp->service.serviceKind == ServiceActionKind::Load;
            if (isLoadAction)
                continue;
            double detHp = 0.0;
            const bool restored = isOnlyHitByDeterred(eval, ki, deterredShooters, detHp);
            const int effSteps = restored ? actor.stepsAfterOwnActions : actor.stepsAfterReply;
            if (effSteps <= 0)
            {
                if (actor.stepsAfterOwnActions > 0 &&
                    std::ranges::find(m_enemyFactories, dest) != m_enemyFactories.end())
                {
                    const MilliFunds sc = sacrificeBlockCredit(ki, dest);
                    if (sc > 0)
                        sacrificeCredits.emplace_back(dest, sc);
                }
                continue;
            }
            occupied.push_back(dest);
            friendlySurviving.push_back(dest);
            if (svcComp != nullptr && svcComp->kind == ComponentKind::Service &&
                svcComp->service.serviceKind == ServiceActionKind::Unload &&
                svcComp->service.unloadTile != INVALID_TILE)
            {
                occupied.push_back(svcComp->service.unloadTile);
                friendlySurviving.push_back(svcComp->service.unloadTile);
            }
        }
        for (int ki = 0; ki < static_cast<int>(m_local.units.size()); ++ki)
        {
            if (actorKiSeen[static_cast<std::size_t>(ki)] != 0)
                continue;
            const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
            if (!pawn.present || pawn.tile == INVALID_TILE)
                continue;
            if (pawn.enemy)
            {
                if (const auto it = eval.enemyReplyHp.find(ki); it != eval.enemyReplyHp.end() && it->second <= 0)
                    continue;
                if (const auto itOwn = eval.enemyAfterOwn.find(ki);
                    itOwn != eval.enemyAfterOwn.end() && itOwn->second <= 0.0)
                    continue;
            }
            else
            {
                double hpF = pawn.realHp >= 0.0 ? pawn.realHp : static_cast<double>(UNIT_HP_STEPS);
                if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                    hpF = it->second;
                if (hpF <= 0.0)
                    continue;
            }
            const TilePoint pos = (ki < static_cast<int>(eval.combatLocations.size()) &&
                                   eval.combatLocations[static_cast<std::size_t>(ki)] != INVALID_TILE)
                ? eval.combatLocations[static_cast<std::size_t>(ki)]
                : pawn.tile;
            occupied.push_back(pos);
            if (!pawn.enemy)
                friendlySurviving.push_back(pos);
        }

        MilliFunds totalVal = 0;
        const MilliFunds spendable = m_productionModel->currentFunds();
        if (spendable > 0 && !m_friendlyFactories.empty())
        {
            std::vector<TilePoint> openSites;
            std::uint64_t mask = 0;
            for (std::size_t i = 0; i < m_friendlyFactories.size(); ++i)
            {
                const TilePoint site = m_friendlyFactories[i];
                if (std::ranges::find(occupied, site) == occupied.end())
                {
                    openSites.push_back(site);
                    if (i < UNIFIED_OPEN_SITE_MASK_BITS)
                        mask |= (std::uint64_t{1} << i);
                }
            }
            if (!openSites.empty())
            {
                MilliFunds ownVal = 0;
                if (m_friendlyFactories.size() <= UNIFIED_OPEN_SITE_MASK_BITS)
                {
                    if (m_fast)
                    {
                        if (const auto it = m_fast->openSiteValueCache.find(mask); it != m_fast->openSiteValueCache.end())
                            ownVal = it->second;
                        else
                        {
                            ownVal = m_productionModel->marginalOpenSitesValue(openSites, spendable);
                            m_fast->openSiteValueCache.emplace(mask, ownVal);
                        }
                    }
                    else if (const auto it = m_openSiteValueCache.find(mask); it != m_openSiteValueCache.end())
                    {
                        ownVal = it->second;
                    }
                    else
                    {
                        ownVal = m_productionModel->marginalOpenSitesValue(openSites, spendable);
                        m_openSiteValueCache.emplace(mask, ownVal);
                    }
                }
                else
                {
                    ownVal = m_productionModel->marginalOpenSitesValue(openSites, spendable);
                }
                RelativeStockDetail::checkedAdd(totalVal, ownVal);
            }
        }
        for (const TilePoint enemySite : m_enemyFactories)
        {
            if (std::ranges::find(friendlySurviving, enemySite) != friendlySurviving.end())
            {
                RelativeStockDetail::checkedAdd(totalVal, m_productionModel->enemySiteBlockDenial(enemySite));
            }
            else
            {
                MilliFunds bestSc = 0;
                for (const auto & [st, sc] : sacrificeCredits)
                {
                    if (st == enemySite)
                        bestSc = std::max(bestSc, sc);
                }
                if (bestSc > 0)
                    RelativeStockDetail::checkedAdd(totalVal, bestSc);
            }
        }
        return totalVal;
    }

    double UnifiedTeamEvaluator::maxWeaponBaseDamageUncached(int attackerKi, int defenderKi, int range) const
    {
        if (attackerKi < 0 || attackerKi >= static_cast<int>(m_local.units.size()) ||
            defenderKi < 0 || defenderKi >= static_cast<int>(m_local.units.size()))
            return 0.0;
        const auto & pawn = m_local.units[static_cast<std::size_t>(attackerKi)];
        if (m_local.weaponSlots)
        {
            const auto weaponDamages = m_local.weaponSlots(attackerKi, defenderKi, range);
            double best = 0.0;
            for (int n = 0; n < 2; ++n)
            {
                if (pawn.ammoByWeapon[static_cast<std::size_t>(n)] != 0 &&
                    weaponDamages[static_cast<std::size_t>(n)] > best)
                    best = weaponDamages[static_cast<std::size_t>(n)];
            }
            return best;
        }
        return m_local.weapon ? std::max(0.0, m_local.weapon(attackerKi, defenderKi, range)) : 0.0;
    }

    double UnifiedTeamEvaluator::maxWeaponBaseDamage(int attackerKi, int defenderKi, int range) const
    {
        if (attackerKi >= 0 && attackerKi < static_cast<int>(m_unitCount) &&
            defenderKi >= 0 && defenderKi < static_cast<int>(m_unitCount))
        {
            const std::size_t flat = static_cast<std::size_t>(attackerKi) * m_unitCount +
                static_cast<std::size_t>(defenderKi);
            if (range == 1 && flat < m_baseDmgRange1.size() && m_baseDmgRange1[flat] >= 0.0)
                return m_baseDmgRange1[flat];
            if (flat < m_baseDmgMinRange.size() &&
                range == m_unitRanges[static_cast<std::size_t>(attackerKi)].first &&
                m_baseDmgMinRange[flat] >= 0.0)
                return m_baseDmgMinRange[flat];
        }
        return maxWeaponBaseDamageUncached(attackerKi, defenderKi, range);
    }

    void UnifiedTeamEvaluator::precomputeWeaponTables()
    {
        if ((!m_local.weapon && !m_local.weaponSlots) || m_unitCount == 0)
            return;
        m_baseDmgRange1.assign(m_unitCount * m_unitCount, -1.0);
        m_baseDmgMinRange.assign(m_unitCount * m_unitCount, -1.0);
        for (std::size_t a = 0; a < m_unitCount; ++a)
        {
            if (!m_local.units[a].present)
                continue;
            const int minR = m_unitRanges[a].first;
            for (std::size_t b = 0; b < m_unitCount; ++b)
            {
                if (!m_local.units[b].present || m_local.units[a].enemy == m_local.units[b].enemy)
                    continue;
                const std::size_t flat = a * m_unitCount + b;
                const double d1 = maxWeaponBaseDamageUncached(static_cast<int>(a), static_cast<int>(b), 1);
                m_baseDmgRange1[flat] = d1;
                m_baseDmgMinRange[flat] = minR == 1
                    ? d1
                    : maxWeaponBaseDamageUncached(static_cast<int>(a), static_cast<int>(b), minR);
            }
        }
    }

    VacateRetaliationResult UnifiedTeamEvaluator::computeVacateRetaliationLoss(
        const ReplyPassEvaluation & eval, std::span<const int> deterredShooters) const
    {
        VacateRetaliationResult out;
        if (m_local.width <= 0 || m_local.height <= 0 || (!m_local.weapon && !m_local.weaponSlots))
            return out;

        struct FriendlyVictim
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            MilliFunds cost{0};
            bool directCounter{false};
        };
        struct EnemyUnitState
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            int move{0};
            int grid{-1};
            int minRange{1};
            MilliFunds cost{0};
            bool canMoveAndFire{true};
            bool firedInE0{false};
            bool deterred{false};
            bool canVacate{false};
            MilliFunds e0ShotNet{0};
        };

        std::vector<FriendlyVictim> friendlies;
        std::vector<TilePoint> friendlyTiles;
        std::vector<TilePoint> deadFriendlyTiles;
        std::vector<std::uint8_t> actorKiSeen(m_local.units.size(), 0);
        const auto addFriendly = [&](int ki, TilePoint pos, double hpF) {
            if (pos == INVALID_TILE)
                return;
            if (hpF <= 0.0)
            {
                deadFriendlyTiles.push_back(pos);
                return;
            }
            friendlyTiles.push_back(pos);
            if (ki < 0 || ki >= static_cast<int>(m_local.units.size()))
                return;
            const auto & fp = m_local.units[static_cast<std::size_t>(ki)];
            bool directCounter = fp.movement > 0;
            if (ki < static_cast<int>(m_knowledge.units().size()))
            {
                const auto & knownF = m_knowledge.units()[static_cast<std::size_t>(ki)];
                directCounter = knownF.hasWeapons && knownF.minRange <= 1;
            }
            friendlies.push_back({ki, pos, hpF, fp.replacementCost, directCounter});
        };
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            if (ki >= 0 && ki < static_cast<int>(actorKiSeen.size()))
                actorKiSeen[static_cast<std::size_t>(ki)] = 1;
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            double restoredHp = 0.0;
            const bool restored = !deterredShooters.empty() &&
                isOnlyHitByDeterred(eval, ki, deterredShooters, restoredHp);
            if (!restored && actor.stepsAfterReply <= 0)
            {
                deadFriendlyTiles.push_back(cand.destination);
                continue;
            }
            double hpF = restored ? restoredHp : static_cast<double>(actor.stepsAfterReply);
            if (!restored)
            {
                if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                    hpF = it->second;
            }
            addFriendly(ki, cand.destination, hpF);
        }
        for (int ki = 0; ki < static_cast<int>(m_local.units.size()); ++ki)
        {
            if (actorKiSeen[static_cast<std::size_t>(ki)] != 0)
                continue;
            const auto & fp = m_local.units[static_cast<std::size_t>(ki)];
            if (!fp.present || fp.enemy || fp.tile == INVALID_TILE)
                continue;
            double restoredHp = 0.0;
            const bool restored = !deterredShooters.empty() &&
                isOnlyHitByDeterred(eval, ki, deterredShooters, restoredHp);
            double hpF = restored
                ? restoredHp
                : (fp.realHp >= 0.0
                       ? fp.realHp
                       : static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(ki)].hpRounded));
            if (!restored)
            {
                if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                    hpF = it->second;
            }
            addFriendly(ki, fp.tile, hpF);
        }
        if (friendlies.empty())
            return out;

        const bool useSnap = m_fast && m_fast->evalSnap.activeEval == &eval;
        const auto * snapPtr = useSnap ? &m_fast->evalSnap : nullptr;
        const std::uint32_t snapGen = useSnap ? snapPtr->gen : 0;
        std::vector<EnemyUnitState> enemies;
        enemies.reserve(m_enemyUnits.size());
        for (int e = 0; e < static_cast<int>(m_local.units.size()); ++e)
        {
            const auto & ep = m_local.units[static_cast<std::size_t>(e)];
            if (!ep.present || !ep.enemy)
                continue;
            const std::size_t uE = static_cast<std::size_t>(e);
            const bool deterred = !deterredShooters.empty() &&
                std::ranges::find(deterredShooters, e) != deterredShooters.end();
            double hpE = ep.realHp >= 0.0
                ? ep.realHp
                : static_cast<double>(m_knowledge.units()[uE].hpRounded);
            if (useSnap)
            {
                if (!deterred)
                {
                    if (snapPtr->enemyReplyHpGen[uE] == snapGen)
                        hpE = static_cast<double>(snapPtr->enemyReplyHpVal[uE]);
                    else if (snapPtr->enemyAfterOwnGen[uE] == snapGen)
                        hpE = static_cast<double>(snapPtr->enemyAfterOwnVal[uE]);
                }
                else if (snapPtr->enemyAfterOwnGen[uE] == snapGen)
                {
                    hpE = static_cast<double>(snapPtr->enemyAfterOwnVal[uE]);
                }
            }
            else
            {
                if (!deterred)
                {
                    if (const auto it = eval.enemyReplyHp.find(e); it != eval.enemyReplyHp.end())
                        hpE = static_cast<double>(it->second);
                    else if (const auto itOwn = eval.enemyAfterOwn.find(e); itOwn != eval.enemyAfterOwn.end())
                        hpE = static_cast<double>(itOwn->second);
                }
                else if (const auto itOwn = eval.enemyAfterOwn.find(e); itOwn != eval.enemyAfterOwn.end())
                {
                    hpE = static_cast<double>(itOwn->second);
                }
            }
            if (hpE <= 0.0)
                continue;
            const TilePoint pos = (!deterred && e < static_cast<int>(eval.combatLocations.size()) &&
                                   eval.combatLocations[uE] != INVALID_TILE)
                ? eval.combatLocations[uE]
                : ep.tile;
            if (pos == INVALID_TILE)
                continue;
            bool fired = false;
            MilliFunds shotNet = 0;
            if (!deterred)
            {
                if (useSnap)
                {
                    fired = snapPtr->enemyFiredGen[uE] == snapGen;
                    if (snapPtr->enemyE0ShotNetGen[uE] == snapGen)
                        shotNet = snapPtr->enemyE0ShotNetVal[uE];
                }
                else
                {
                    for (const ReplyPassShot & s : eval.shots)
                    {
                        if (s.shooterIndex == e)
                        {
                            fired = true;
                            shotNet += std::max<MilliFunds>(0, s.targetCapital - s.counterCapital);
                        }
                    }
                }
            }
            const int minR = (e < static_cast<int>(m_knowledge.units().size()))
                ? std::max(1, m_knowledge.units()[uE].minRange)
                : 1;
            enemies.push_back({e, pos, hpE, std::max(0, ep.movement), pawnTravelGrid(ep), minR,
                               ep.replacementCost, unitCanMoveAndFire(e), fired, deterred, false, shotNet});
        }
        if (enemies.empty())
            return out;

        const std::uint32_t occFriendlyGen = nextOccFriendlyGen();
        const std::uint32_t occEnemyGen = nextOccEnemyGen();
        std::uint32_t vacIdxGen = 0;
        bool dupFriendlyCell = false;
        bool dupEnemyCell = false;
        if (m_fast && m_cellCount > 0)
        {
            if (++m_fast->curVacIdxGen == 0)
            {
                std::fill(m_fast->vacFriendlyIdxGen.begin(), m_fast->vacFriendlyIdxGen.end(), 0);
                std::fill(m_fast->vacEnemyIdxGen.begin(), m_fast->vacEnemyIdxGen.end(), 0);
                m_fast->curVacIdxGen = 1;
            }
            vacIdxGen = m_fast->curVacIdxGen;
        }
        for (std::size_t fi = 0; fi < friendlies.size(); ++fi)
        {
            const auto & f = friendlies[fi];
            if (f.pos.x >= 0 && f.pos.x < m_local.width && f.pos.y >= 0 && f.pos.y < m_local.height)
            {
                const std::size_t cIdx = static_cast<std::size_t>(f.pos.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(f.pos.x);
                m_occFriendlyGen[cIdx] = occFriendlyGen;
                m_occFriendlyKi[cIdx] = f.ki;
                if (vacIdxGen != 0)
                {
                    if (m_fast->vacFriendlyIdxGen[cIdx] == vacIdxGen)
                        dupFriendlyCell = true;
                    m_fast->vacFriendlyIdxGen[cIdx] = vacIdxGen;
                    m_fast->vacFriendlyIdx[cIdx] = fi;
                }
            }
        }
        for (const TilePoint t : friendlyTiles)
        {
            if (t.x >= 0 && t.x < m_local.width && t.y >= 0 && t.y < m_local.height)
            {
                const std::size_t cIdx = static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(t.x);
                m_occFriendlyGen[cIdx] = occFriendlyGen;
            }
        }
        for (std::size_t ei = 0; ei < enemies.size(); ++ei)
        {
            const auto & en = enemies[ei];
            if (en.pos.x >= 0 && en.pos.x < m_local.width && en.pos.y >= 0 && en.pos.y < m_local.height)
            {
                const std::size_t cIdx = static_cast<std::size_t>(en.pos.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(en.pos.x);
                m_occEnemyGen[cIdx] = occEnemyGen;
                m_occEnemyKi[cIdx] = en.ki;
                if (vacIdxGen != 0)
                {
                    if (m_fast->vacEnemyIdxGen[cIdx] == vacIdxGen)
                        dupEnemyCell = true;
                    m_fast->vacEnemyIdxGen[cIdx] = vacIdxGen;
                    m_fast->vacEnemyIdx[cIdx] = ei;
                }
            }
        }
        const bool fastFriendlyGrid = (vacIdxGen != 0 && !dupFriendlyCell);
        const bool fastEnemyGrid = (vacIdxGen != 0 && !dupEnemyCell);

        const auto isOccupiedByFriendly = [&](TilePoint t, TilePoint ignoredFriendly) {
            if (t.x < 0 || t.x >= m_local.width || t.y < 0 || t.y >= m_local.height)
                return false;
            const std::size_t cIdx = static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(t.x);
            return m_occFriendlyGen[cIdx] == occFriendlyGen && t != ignoredFriendly;
        };
        const auto isOccupiedByAny = [&](TilePoint t) {
            if (t.x < 0 || t.x >= m_local.width || t.y < 0 || t.y >= m_local.height)
                return false;
            const std::size_t cIdx = static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(t.x);
            return m_occFriendlyGen[cIdx] == occFriendlyGen || m_occEnemyGen[cIdx] == occEnemyGen;
        };
        const auto enemyCanStepAside = [&](const EnemyUnitState & occ) {
            if (occ.move <= 0)
                return false;
            const MobilityCostGrid * gridPtr = (occ.grid >= 0 && occ.grid < static_cast<int>(m_local.grids.size()))
                ? &m_local.grids[static_cast<std::size_t>(occ.grid)]
                : nullptr;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const TilePoint stepTile{occ.pos.x + step.dx, occ.pos.y + step.dy};
                if (stepTile.x < 0 || stepTile.x >= m_local.width ||
                    stepTile.y < 0 || stepTile.y >= m_local.height)
                    continue;
                if (isOccupiedByAny(stepTile))
                    continue;
                if (gridPtr != nullptr)
                {
                    const std::int32_t c = gridPtr->cost(stepTile.x, stepTile.y, dir);
                    if (c == IMPASSABLE_COST || c > occ.move)
                        continue;
                }
                return true;
            }
            return false;
        };
        std::vector<std::uint8_t> enemyStepAside(enemies.size(), 0);
        for (std::size_t ei = 0; ei < enemies.size(); ++ei)
        {
            if (enemyCanStepAside(enemies[ei]))
                enemyStepAside[ei] = 1;
        }
        const auto collectAdjFriendliesSorted = [&](TilePoint center,
                                                    std::array<std::size_t, ENTRY_DIRECTIONS.size()> & outFis) -> std::size_t {
            std::size_t cnt = 0;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const int nx = center.x + step.dx;
                const int ny = center.y + step.dy;
                if (nx < 0 || nx >= m_local.width || ny < 0 || ny >= m_local.height)
                    continue;
                const std::size_t nIdx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(nx);
                if (m_fast->vacFriendlyIdxGen[nIdx] == vacIdxGen)
                    outFis[cnt++] = m_fast->vacFriendlyIdx[nIdx];
            }
            std::sort(outFis.begin(), outFis.begin() + static_cast<std::ptrdiff_t>(cnt));
            return cnt;
        };

        // Any mobile enemy adjacent to a friendly can move aside rather than shield behind its greedy E0 shot.
        for (std::size_t bi = 0; bi < enemies.size(); ++bi)
        {
            auto & blocker = enemies[bi];
            if (blocker.move <= 0 || enemyStepAside[bi] == 0)
                continue;
            bool adjacentToFriendly = false;
            if (fastFriendlyGrid)
            {
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector step = entryStep(dir);
                    const int nx = blocker.pos.x + step.dx;
                    const int ny = blocker.pos.y + step.dy;
                    if (nx < 0 || nx >= m_local.width || ny < 0 || ny >= m_local.height)
                        continue;
                    const std::size_t nIdx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(m_local.width) +
                        static_cast<std::size_t>(nx);
                    if (m_fast->vacFriendlyIdxGen[nIdx] == vacIdxGen)
                    {
                        adjacentToFriendly = true;
                        break;
                    }
                }
            }
            else
            {
                adjacentToFriendly = std::ranges::any_of(friendlies, [&](const FriendlyVictim & f) {
                    return manhattanDistance(blocker.pos, f.pos) == 1;
                });
            }
            if (adjacentToFriendly)
                blocker.canVacate = true;
        }

        const auto attackerCanReachTile = [&](const EnemyUnitState & att, TilePoint goal,
                                              TilePoint ignoredFriendly) {
            if (att.pos == goal)
                return true;
            if (att.move <= 0)
                return false;
            const int effGrid = (att.grid >= 0 && att.grid < static_cast<int>(m_local.grids.size()))
                ? att.grid : (!m_local.grids.empty() ? 0 : -1);
            if (effGrid < 0)
                return false;
            const int minStep = gridMinStepCost(effGrid);
            if (minStep >= 1 &&
                static_cast<std::int64_t>(manhattanDistance(att.pos, goal)) * static_cast<std::int64_t>(minStep) > att.move)
                return false;
            return boundedCanReachGoal(att.ki, att.grid, att.pos, goal, att.move,
                                       occFriendlyGen, ignoredFriendly, true);
        };
        const auto directTradeFrom = [&](const EnemyUnitState & att, TilePoint fromTile,
                                         const FriendlyVictim & victim, double victimHp) -> std::pair<MilliFunds, double> {
            const double baseDmg = maxWeaponBaseDamage(att.ki, victim.ki, 1);
            if (baseDmg <= 0.0)
                return {0, victimHp};
            const TerrainDefenseRule vDef = m_local.defense
                ? m_local.defense(victim.ki, victim.pos)
                : TerrainDefenseRule{};
            const double rawHit = terrainReducedDamage(vDef, baseDmg, att.hp, ceilHpSteps(victimHp));
            const double hit = engineShotDamage(rawHit);
            if (hit <= 0.0)
                return {0, victimHp};
            const double afterV = engineHpAfterReply(victimHp, hit);
            MilliFunds vLoss = combatCapitalLoss(victim.cost, victimHp, afterV);
            if (afterV <= 0.0 && victim.ki >= 0 && victim.ki < static_cast<int>(m_local.units.size()))
                vLoss += m_local.units[static_cast<std::size_t>(victim.ki)].loadedCargoCost;
            MilliFunds eCounterLoss = 0;
            if (victim.directCounter && afterV > 0.0)
            {
                const double cBase = maxWeaponBaseDamage(victim.ki, att.ki, 1);
                if (cBase > 0.0)
                {
                    const TerrainDefenseRule aDef = m_local.defense
                        ? m_local.defense(att.ki, fromTile)
                        : TerrainDefenseRule{};
                    const double rawC = sameActionCounterDamage(
                        aDef, cBase, victimHp, rawHit, ceilHpSteps(att.hp));
                    const double afterA = engineHpAfterReply(att.hp, engineShotDamage(rawC));
                    eCounterLoss = combatCapitalLoss(att.cost, att.hp, afterA);
                }
            }
            return {vLoss - eCounterLoss, afterV};
        };

        static constexpr std::size_t MAX_WALLBREAK_ENEMY_KILLERS = 3;
        struct VacateStrike
        {
            std::size_t attackerIdx{0};
            std::array<std::size_t, MAX_WALLBREAK_ENEMY_KILLERS> killerEnemyIndices{
                std::numeric_limits<std::size_t>::max(),
                std::numeric_limits<std::size_t>::max(),
                std::numeric_limits<std::size_t>::max()};
            std::size_t killerCount{0};
            std::size_t occEnemyIdx{std::numeric_limits<std::size_t>::max()};
            TilePoint openedTile{INVALID_TILE};
            std::size_t screenFriendlyIdx{std::numeric_limits<std::size_t>::max()};
            std::size_t victimIdx{0};
            MilliFunds netGain{0};
            MilliFunds killerCostOffset{0};
            double victimAfterHp{0.0};
        };
        std::vector<VacateStrike> strikes;

        if (enemies.size() >= 2)
        {
            for (std::size_t bi = 0; bi < enemies.size(); ++bi)
            {
                const auto & blocker = enemies[bi];
                if (!blocker.canVacate)
                    continue;
                const auto processCase1Victim = [&](std::size_t fi) {
                    const auto & victim = friendlies[fi];
                    for (std::size_t ei = 0; ei < enemies.size(); ++ei)
                    {
                        if (ei == bi)
                            continue;
                        const auto & att = enemies[ei];
                        if (att.firedInE0 || att.deterred || !att.canMoveAndFire || att.minRange > 1 ||
                            att.move <= 0 || att.pos == blocker.pos)
                            continue;
                        if (!attackerCanReachTile(att, blocker.pos, INVALID_TILE))
                            continue;
                        const auto [net, afterV] = directTradeFrom(att, blocker.pos, victim, victim.hp);
                        const MilliFunds netGain = net - blocker.e0ShotNet;
                        if (netGain > 0)
                        {
                            VacateStrike st;
                            st.attackerIdx = ei;
                            st.killerEnemyIndices[0] = bi;
                            st.killerCount = 1;
                            st.openedTile = blocker.pos;
                            st.victimIdx = fi;
                            st.netGain = netGain;
                            st.killerCostOffset = blocker.e0ShotNet;
                            st.victimAfterHp = afterV;
                            strikes.push_back(st);
                        }
                    }
                };
                if (fastFriendlyGrid)
                {
                    std::array<std::size_t, ENTRY_DIRECTIONS.size()> adjFis{};
                    const std::size_t cnt = collectAdjFriendliesSorted(blocker.pos, adjFis);
                    for (std::size_t ai = 0; ai < cnt; ++ai)
                        processCase1Victim(adjFis[ai]);
                }
                else
                {
                    for (std::size_t fi = 0; fi < friendlies.size(); ++fi)
                    {
                        if (manhattanDistance(blocker.pos, friendlies[fi].pos) == 1)
                            processCase1Victim(fi);
                    }
                }
            }
        }

        // Case 2a: Friendly unit already died in E0, opening its tile for an unspent direct enemy attacker.
        for (const TilePoint deadTile : deadFriendlyTiles)
        {
            const auto processCase2aVictim = [&](std::size_t fi) {
                const auto & victim = friendlies[fi];
                for (std::size_t ei = 0; ei < enemies.size(); ++ei)
                {
                    const auto & att = enemies[ei];
                    if (att.firedInE0 || att.deterred || !att.canMoveAndFire || att.minRange > 1 || att.move <= 0)
                        continue;
                    if (!attackerCanReachTile(att, deadTile, INVALID_TILE))
                        continue;
                    const auto [net, afterV] = directTradeFrom(att, deadTile, victim, victim.hp);
                    if (net > 0)
                    {
                        VacateStrike st;
                        st.attackerIdx = ei;
                        st.openedTile = deadTile;
                        st.victimIdx = fi;
                        st.netGain = net;
                        st.victimAfterHp = afterV;
                        strikes.push_back(st);
                    }
                }
            };
            if (fastFriendlyGrid)
            {
                std::array<std::size_t, ENTRY_DIRECTIONS.size()> adjFis{};
                const std::size_t cnt = collectAdjFriendliesSorted(deadTile, adjFis);
                for (std::size_t ai = 0; ai < cnt; ++ai)
                    processCase2aVictim(adjFis[ai]);
            }
            else
            {
                for (std::size_t fi = 0; fi < friendlies.size(); ++fi)
                {
                    if (manhattanDistance(deadTile, friendlies[fi].pos) == 1)
                        processCase2aVictim(fi);
                }
            }
        }

        // Case 2b: Mirrored 1-to-3 unit enemy wallbreak across up to 3 clear adjacent spaces, opening screen.pos.
        if (enemies.size() >= 2)
        {
            for (std::size_t si = 0; si < friendlies.size(); ++si)
            {
                const auto & screen = friendlies[si];
                std::array<std::size_t, ENTRY_DIRECTIONS.size()> screenAdjFis{};
                std::size_t screenAdjCount = 0;
                bool shieldsAnother = false;
                if (fastFriendlyGrid)
                {
                    screenAdjCount = collectAdjFriendliesSorted(screen.pos, screenAdjFis);
                    shieldsAnother = screenAdjCount > 0;
                }
                else
                {
                    shieldsAnother = std::ranges::any_of(friendlies, [&](const FriendlyVictim & v) {
                        return v.pos != screen.pos && manhattanDistance(screen.pos, v.pos) == 1;
                    });
                }
                if (!shieldsAnother)
                    continue;
                const TerrainDefenseRule sDef = m_local.defense
                    ? m_local.defense(screen.ki, screen.pos)
                    : TerrainDefenseRule{};

                struct ScreenKillerOpt
                {
                    std::size_t enemyIdx{0};
                    TilePoint strikeTile{INVALID_TILE};
                    bool consumesAdjTile{false};
                    std::size_t occIdx{std::numeric_limits<std::size_t>::max()};
                    MilliFunds forgoCost{0};
                    double baseDmg{0.0};
                    double maxHitHp{0.0};
                };
                std::vector<ScreenKillerOpt> killerOpts;
                for (std::size_t ki = 0; ki < enemies.size(); ++ki)
                {
                    const auto & killer = enemies[ki];
                    const int maxR = (killer.ki < static_cast<int>(m_knowledge.units().size()))
                        ? std::max(1, m_knowledge.units()[static_cast<std::size_t>(killer.ki)].maxRange)
                        : 1;
                    const double kBase = maxWeaponBaseDamage(killer.ki, screen.ki, killer.minRange);
                    if (kBase <= 0.0)
                        continue;
                    const double rawK = terrainReducedDamage(sDef, kBase, killer.hp, ceilHpSteps(screen.hp));
                    const double hitHp = engineShotDamage(rawK);
                    if (hitHp <= 0.0)
                        continue;
                    if (!killer.canMoveAndFire)
                    {
                        const int dist = manhattanDistance(killer.pos, screen.pos);
                        if (dist >= killer.minRange && dist <= maxR)
                            killerOpts.push_back({ki, killer.pos, false,
                                                  std::numeric_limits<std::size_t>::max(),
                                                  killer.e0ShotNet, kBase, hitHp});
                    }
                    else if (killer.minRange > 1)
                    {
                        const int dist = manhattanDistance(killer.pos, screen.pos);
                        if ((dist >= killer.minRange && dist <= maxR) ||
                            attackRingPathCost(killer.ki, killer.pos, screen.pos, killer.minRange, maxR) <= killer.move)
                            killerOpts.push_back({ki, killer.pos, false,
                                                  std::numeric_limits<std::size_t>::max(),
                                                  killer.e0ShotNet, kBase, hitHp});
                    }
                    else
                    {
                        for (const EntryDirection dir : ENTRY_DIRECTIONS)
                        {
                            const StepVector step = entryStep(dir);
                            const TilePoint adj{screen.pos.x + step.dx, screen.pos.y + step.dy};
                            if (adj.x < 0 || adj.x >= m_local.width || adj.y < 0 || adj.y >= m_local.height)
                                continue;
                            if (isOccupiedByFriendly(adj, INVALID_TILE))
                                continue;
                            std::size_t occIdx = std::numeric_limits<std::size_t>::max();
                            if (fastEnemyGrid)
                            {
                                const std::size_t aIdx = static_cast<std::size_t>(adj.y) * static_cast<std::size_t>(m_local.width) +
                                    static_cast<std::size_t>(adj.x);
                                if (m_fast->vacEnemyIdxGen[aIdx] == vacIdxGen && m_fast->vacEnemyIdx[aIdx] != ki)
                                    occIdx = m_fast->vacEnemyIdx[aIdx];
                            }
                            else
                            {
                                for (std::size_t oi = 0; oi < enemies.size(); ++oi)
                                {
                                    if (oi != ki && enemies[oi].pos == adj)
                                    {
                                        occIdx = oi;
                                        break;
                                    }
                                }
                            }
                            if (occIdx != std::numeric_limits<std::size_t>::max() &&
                                enemyStepAside[occIdx] == 0)
                                continue;
                            if (attackerCanReachTile(killer, adj, INVALID_TILE))
                            {
                                const MilliFunds occForgo = occIdx != std::numeric_limits<std::size_t>::max()
                                    ? enemies[occIdx].e0ShotNet : 0;
                                killerOpts.push_back({ki, adj, true, occIdx,
                                                      killer.e0ShotNet + occForgo, kBase, hitHp});
                            }
                        }
                    }
                }
                if (killerOpts.empty())
                    continue;

                // Group options per enemy killer and keep top candidates by screen hit damage.
                std::vector<std::size_t> uniqueKillers;
                std::vector<double> maxHitByEnemy(enemies.size(), 0.0);
                for (const auto & ko : killerOpts)
                {
                    if (ko.maxHitHp > maxHitByEnemy[ko.enemyIdx])
                        maxHitByEnemy[ko.enemyIdx] = ko.maxHitHp;
                    if (std::ranges::find(uniqueKillers, ko.enemyIdx) == uniqueKillers.end())
                        uniqueKillers.push_back(ko.enemyIdx);
                }
                std::stable_sort(uniqueKillers.begin(), uniqueKillers.end(), [&](std::size_t a, std::size_t b) {
                    return maxHitByEnemy[a] > maxHitByEnemy[b];
                });
                constexpr std::size_t MAX_MIRROR_KILLER_POOL = 6;
                if (uniqueKillers.size() > MAX_MIRROR_KILLER_POOL)
                    uniqueKillers.resize(MAX_MIRROR_KILLER_POOL);

                // Find cheapest 1..3 enemy wallbreak combo (distinct clear adjacent tiles) excluding breakthrough attacker ei.
                const auto findBestEnemyWallbreak = [&](std::size_t excludeAttIdx,
                                                        std::array<std::size_t, MAX_WALLBREAK_ENEMY_KILLERS> & outKillers,
                                                        std::array<std::size_t, MAX_WALLBREAK_ENEMY_KILLERS> * outAllOccs,
                                                        std::size_t & outCount,
                                                        std::size_t & outOccIdx,
                                                        MilliFunds & outCostOffset) -> bool {
                    bool found = false;
                    MilliFunds bestCost = std::numeric_limits<MilliFunds>::max();
                    std::array<std::size_t, MAX_WALLBREAK_ENEMY_KILLERS> curKillers{};
                    std::array<std::size_t, MAX_WALLBREAK_ENEMY_KILLERS> curAllOccs{
                        std::numeric_limits<std::size_t>::max(),
                        std::numeric_limits<std::size_t>::max(),
                        std::numeric_limits<std::size_t>::max()};
                    std::array<TilePoint, MAX_WALLBREAK_ENEMY_KILLERS> curAdj{};
                    std::size_t curAdjCount = 0;

                    const auto dfs = [&](auto & self, std::size_t startU, std::size_t depth,
                                         double remScreenHp, MilliFunds curCost, std::size_t curOcc) -> void {
                        if (found && curCost >= bestCost)
                            return;
                        if (remScreenHp <= 0.0)
                        {
                            found = true;
                            bestCost = curCost;
                            outKillers = curKillers;
                            if (outAllOccs != nullptr)
                                *outAllOccs = curAllOccs;
                            outCount = depth;
                            outOccIdx = curOcc;
                            outCostOffset = curCost;
                            return;
                        }
                        if (depth >= MAX_WALLBREAK_ENEMY_KILLERS || startU >= uniqueKillers.size())
                            return;
                        for (std::size_t ui = startU; ui < uniqueKillers.size(); ++ui)
                        {
                            const std::size_t eIdx = uniqueKillers[ui];
                            if (eIdx == excludeAttIdx || eIdx == curOcc)
                                continue;
                            const auto & kEnemy = enemies[eIdx];
                            for (const auto & ko : killerOpts)
                            {
                                if (ko.enemyIdx != eIdx)
                                    continue;
                                if (ko.occIdx != std::numeric_limits<std::size_t>::max() && ko.occIdx == excludeAttIdx)
                                    continue;
                                if (ko.occIdx != std::numeric_limits<std::size_t>::max())
                                {
                                    bool occUsed = false;
                                    for (std::size_t j = 0; j < depth; ++j)
                                        if (curKillers[j] == ko.occIdx) occUsed = true;
                                    if (occUsed)
                                        continue;
                                }
                                if (ko.consumesAdjTile)
                                {
                                    bool tileUsed = false;
                                    for (std::size_t j = 0; j < curAdjCount; ++j)
                                        if (curAdj[j] == ko.strikeTile) tileUsed = true;
                                    if (tileUsed)
                                        continue;
                                }
                                const double rawHit = terrainReducedDamage(
                                    sDef, ko.baseDmg, kEnemy.hp, ceilHpSteps(remScreenHp));
                                const double hit = engineShotDamage(rawHit);
                                if (hit <= 0.0)
                                    continue;
                                const double afterS = engineHpAfterReply(remScreenHp, hit);
                                MilliFunds counterLoss = 0;
                                const int kMaxR = (kEnemy.ki < static_cast<int>(m_knowledge.units().size()))
                                    ? std::max(kEnemy.minRange, m_knowledge.units()[static_cast<std::size_t>(kEnemy.ki)].maxRange)
                                    : kEnemy.minRange;
                                const int strikeDist = ko.consumesAdjTile
                                    ? 1
                                    : std::clamp(manhattanDistance(ko.strikeTile, screen.pos), kEnemy.minRange, kMaxR);
                                const bool screenCounters = strikeDist == 1
                                    ? screen.directCounter
                                    : unitCanCounterAtDistance(screen.ki, strikeDist);
                                if (screenCounters && afterS > 0.0)
                                {
                                    const double cBase = maxWeaponBaseDamage(screen.ki, kEnemy.ki, strikeDist);
                                    if (cBase > 0.0)
                                    {
                                        const TerrainDefenseRule aDef = m_local.defense
                                            ? m_local.defense(kEnemy.ki, ko.strikeTile)
                                            : TerrainDefenseRule{};
                                        const double rawC = sameActionCounterDamage(
                                            aDef, cBase, remScreenHp, rawHit, ceilHpSteps(kEnemy.hp));
                                        counterLoss = combatCapitalLoss(
                                            kEnemy.cost, kEnemy.hp,
                                            engineHpAfterReply(kEnemy.hp, engineShotDamage(rawC)));
                                    }
                                }
                                const MilliFunds nextCost = curCost + ko.forgoCost + counterLoss;
                                if (found && nextCost >= bestCost)
                                    continue;
                                curKillers[depth] = eIdx;
                                curAllOccs[depth] = ko.occIdx;
                                const std::size_t prevAdj = curAdjCount;
                                if (ko.consumesAdjTile)
                                    curAdj[curAdjCount++] = ko.strikeTile;
                                const std::size_t nextOcc = curOcc != std::numeric_limits<std::size_t>::max()
                                    ? curOcc : ko.occIdx;
                                self(self, ui + 1, depth + 1, afterS, nextCost, nextOcc);
                                curAdjCount = prevAdj;
                            }
                        }
                    };
                    dfs(dfs, 0, 0, screen.hp, 0, std::numeric_limits<std::size_t>::max());
                    return found;
                };

                // Base unrestricted wallbreak is invariant across any excluded attacker absent from its killer/occ set.
                std::array<std::size_t, MAX_WALLBREAK_ENEMY_KILLERS> baseIds{
                    std::numeric_limits<std::size_t>::max(),
                    std::numeric_limits<std::size_t>::max(),
                    std::numeric_limits<std::size_t>::max()};
                std::array<std::size_t, MAX_WALLBREAK_ENEMY_KILLERS> baseAllOccs{
                    std::numeric_limits<std::size_t>::max(),
                    std::numeric_limits<std::size_t>::max(),
                    std::numeric_limits<std::size_t>::max()};
                std::size_t baseCnt = 0;
                std::size_t baseOcc = std::numeric_limits<std::size_t>::max();
                MilliFunds baseCost = 0;
                if (!findBestEnemyWallbreak(
                        std::numeric_limits<std::size_t>::max(), baseIds, &baseAllOccs, baseCnt, baseOcc, baseCost))
                    continue;

                const MilliFunds screenLoss = combatCapitalLoss(screen.cost, screen.hp, 0.0);
                const auto processCase2bVictim = [&](std::size_t fi) {
                    const auto & victim = friendlies[fi];
                    for (std::size_t ei = 0; ei < enemies.size(); ++ei)
                    {
                        const auto & att = enemies[ei];
                        if (att.firedInE0 || att.deterred || !att.canMoveAndFire || att.minRange > 1 || att.move <= 0)
                            continue;
                        if (!attackerCanReachTile(att, screen.pos, screen.pos))
                            continue;
                        bool conflictsWithBase = (baseOcc != std::numeric_limits<std::size_t>::max() && ei == baseOcc);
                        for (std::size_t k = 0; k < baseCnt; ++k)
                        {
                            if (baseIds[k] == ei ||
                                (baseAllOccs[k] != std::numeric_limits<std::size_t>::max() && baseAllOccs[k] == ei))
                            {
                                conflictsWithBase = true;
                                break;
                            }
                        }
                        std::array<std::size_t, MAX_WALLBREAK_ENEMY_KILLERS> kIds = baseIds;
                        std::size_t kCnt = baseCnt;
                        std::size_t kOcc = baseOcc;
                        MilliFunds kCost = baseCost;
                        if (conflictsWithBase)
                        {
                            kIds = {std::numeric_limits<std::size_t>::max(),
                                    std::numeric_limits<std::size_t>::max(),
                                    std::numeric_limits<std::size_t>::max()};
                            kCnt = 0;
                            kOcc = std::numeric_limits<std::size_t>::max();
                            kCost = 0;
                            if (!findBestEnemyWallbreak(ei, kIds, nullptr, kCnt, kOcc, kCost))
                                continue;
                        }
                        const auto [net, afterV] = directTradeFrom(att, screen.pos, victim, victim.hp);
                        const MilliFunds totalGain = screenLoss + net - kCost;
                        if (totalGain > 0)
                        {
                            VacateStrike st;
                            st.attackerIdx = ei;
                            st.killerEnemyIndices = kIds;
                            st.killerCount = kCnt;
                            st.occEnemyIdx = kOcc;
                            st.openedTile = screen.pos;
                            st.screenFriendlyIdx = si;
                            st.victimIdx = fi;
                            st.netGain = totalGain;
                            st.killerCostOffset = kCost;
                            st.victimAfterHp = afterV;
                            strikes.push_back(st);
                        }
                    }
                };
                if (fastFriendlyGrid)
                {
                    for (std::size_t ai = 0; ai < screenAdjCount; ++ai)
                        processCase2bVictim(screenAdjFis[ai]);
                }
                else
                {
                    for (std::size_t fi = 0; fi < friendlies.size(); ++fi)
                    {
                        if (fi != si && manhattanDistance(screen.pos, friendlies[fi].pos) == 1)
                            processCase2bVictim(fi);
                    }
                }
            }
        }
        if (strikes.empty())
            return out;

        std::ranges::sort(strikes, [](const VacateStrike & a, const VacateStrike & b) {
            return a.netGain > b.netGain;
        });
        std::vector<std::uint8_t> enemyUsed(enemies.size(), 0);
        std::vector<TilePoint> openedUsed;
        std::vector<double> victimRemHp(friendlies.size(), 0.0);
        for (std::size_t i = 0; i < friendlies.size(); ++i)
            victimRemHp[i] = friendlies[i].hp;

        for (const auto & st : strikes)
        {
            if (enemyUsed[st.attackerIdx] || victimRemHp[st.victimIdx] <= 0.0)
                continue;
            bool killerBusy = false;
            for (std::size_t k = 0; k < st.killerCount; ++k)
            {
                if (st.killerEnemyIndices[k] < enemies.size() && enemyUsed[st.killerEnemyIndices[k]])
                {
                    killerBusy = true;
                    break;
                }
            }
            if (killerBusy)
                continue;
            if (st.occEnemyIdx < enemies.size() && enemyUsed[st.occEnemyIdx])
                continue;
            if (st.screenFriendlyIdx < friendlies.size() && victimRemHp[st.screenFriendlyIdx] <= 0.0)
                continue;
            if (std::ranges::find(openedUsed, st.openedTile) != openedUsed.end())
                continue;
            MilliFunds gain = st.netGain;
            double nextHp = st.victimAfterHp;
            if (victimRemHp[st.victimIdx] < friendlies[st.victimIdx].hp)
            {
                const auto [reNet, reAfter] = directTradeFrom(
                    enemies[st.attackerIdx], st.openedTile, friendlies[st.victimIdx], victimRemHp[st.victimIdx]);
                const MilliFunds sLoss = st.screenFriendlyIdx < friendlies.size()
                    ? combatCapitalLoss(friendlies[st.screenFriendlyIdx].cost, victimRemHp[st.screenFriendlyIdx], 0.0)
                    : 0;
                if (sLoss + reNet - st.killerCostOffset <= 0)
                    continue;
                gain = sLoss + reNet - st.killerCostOffset;
                nextHp = reAfter;
            }
            enemyUsed[st.attackerIdx] = 1;
            for (std::size_t k = 0; k < st.killerCount; ++k)
            {
                if (st.killerEnemyIndices[k] < enemies.size())
                    enemyUsed[st.killerEnemyIndices[k]] = 1;
            }
            if (st.occEnemyIdx < enemies.size())
                enemyUsed[st.occEnemyIdx] = 1;
            if (st.screenFriendlyIdx < friendlies.size())
            {
                victimRemHp[st.screenFriendlyIdx] = 0.0;
                out.kills.push_back(friendlies[st.screenFriendlyIdx].ki);
            }
            openedUsed.push_back(st.openedTile);
            victimRemHp[st.victimIdx] = nextHp;
            if (nextHp <= 0.0)
                out.kills.push_back(friendlies[st.victimIdx].ki);
            out.strikes.push_back({enemies[st.attackerIdx].ki, st.openedTile, gain});
            RelativeStockDetail::checkedAdd(out.totalLoss, gain);
        }
        return out;
    }

    MilliFunds UnifiedTeamEvaluator::computeFollowupTrapLoss(const ReplyPassEvaluation & eval,
                                       std::span<const int> vacateKills) const
    {
        if (m_local.width <= 0 || m_local.height <= 0 || (!m_local.weapon && !m_local.weaponSlots))
            return 0;
        struct EscapeVictim
        {
            int ki{NO_UNIT};
            TilePoint tile{INVALID_TILE};
            double hpAfterE0{0.0};
            int stepsAfterE0{0};
            bool damaged{false};
        };
        struct FriendlyCoverUnit
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            int moveBudget{0};
            int strikeRange{1};
            int maxRange{1};
            MilliFunds cost{0};
        };
        const bool hasSnap = m_fast && m_fast->evalSnap.activeEval == &eval;
        const std::uint32_t snapGen = hasSnap ? m_fast->evalSnap.gen : 0;
        const bool hasPrecompCounter = m_fast && !m_fast->enemyFactoryCounter.empty() && m_unitCount > 0;
        std::vector<EscapeVictim> victims;
        std::vector<FriendlyCoverUnit> friendlyCover;
        std::vector<std::pair<int, TilePoint>> friendlyOccupied;
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            if (actor.stepsAfterReply <= 0 || std::ranges::find(vacateKills, ki) != vacateKills.end()) continue;
            if (ki < 0 || ki >= static_cast<int>(m_local.units.size())) continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            friendlyOccupied.emplace_back(ki, cand.destination);
            const auto & fp = m_local.units[static_cast<std::size_t>(ki)];
            const auto & knownF = m_knowledge.units()[static_cast<std::size_t>(ki)];
            double hp = static_cast<double>(actor.stepsAfterReply);
            if (hasSnap)
            {
                if (m_fast->evalSnap.realAfterReplyGen[static_cast<std::size_t>(ki)] == snapGen)
                    hp = m_fast->evalSnap.realAfterReplyVal[static_cast<std::size_t>(ki)];
            }
            else if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
            {
                hp = it->second;
            }
            if (hp <= 0.0) continue;
            if (member.stockRow == NO_STOCK_ROW)
            {
                const int minR = std::max(1, knownF.minRange);
                const int maxR = std::max(1, knownF.maxRange);
                const int moveB = unitCanMoveAndFire(ki) ? std::max(0, fp.movement) : 0;
                friendlyCover.push_back({ki, cand.destination, hp, moveB, minR, maxR, fp.replacementCost});
            }
            const int initialSteps = knownF.hpRounded;
            if (actor.stepsAfterReply < initialSteps)
            {
                if (member.stockRow != NO_STOCK_ROW && cand.capture.has_value()) continue;
                victims.push_back({ki, cand.destination, hp, actor.stepsAfterReply, true});
            }
            else if (member.stockRow == NO_STOCK_ROW)
            {
                bool nearEnemyFactory = false;
                if (m_productionModel != nullptr)
                {
                    for (std::size_t fi = 0; fi < m_enemyFactories.size(); ++fi)
                    {
                        const TilePoint f = m_enemyFactories[fi];
                        const auto & counter = hasPrecompCounter
                            ? m_fast->enemyFactoryCounter[fi * m_unitCount + static_cast<std::size_t>(ki)]
                            : m_productionModel->bestEnemyCounterFromSite(f, ki);
                        if (!counter)
                            continue;
                        const int cMove = counter->canMoveAndFire ? counter->movementPoints : 0;
                        if (canSpawnReachAttack(
                                counter->gridId, cMove, counter->minRange, counter->maxRange,
                                f, cand.destination))
                        {
                            nearEnemyFactory = true;
                            break;
                        }
                    }
                }
                const bool repositionedIndirect = !unitCanMoveAndFire(ki) && cand.destination != cand.origin;
                if (nearEnemyFactory || repositionedIndirect)
                    victims.push_back({ki, cand.destination, hp, actor.stepsAfterReply, false});
            }
        }
        for (const auto & obs : m_local.observedDefenders)
        {
            const int ki = obs.knowledgeIndex;
            if (std::ranges::find(vacateKills, ki) != vacateKills.end()) continue;
            if (ki < 0 || ki >= static_cast<int>(m_local.units.size()) ||
                ki >= static_cast<int>(m_knowledge.units().size()))
                continue;
            double obsHp = -1.0;
            if (hasSnap)
            {
                if (m_fast->evalSnap.realAfterReplyGen[static_cast<std::size_t>(ki)] == snapGen)
                    obsHp = m_fast->evalSnap.realAfterReplyVal[static_cast<std::size_t>(ki)];
            }
            else if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
            {
                obsHp = it->second;
            }
            if (obsHp <= 0.0)
                continue;
            friendlyOccupied.emplace_back(ki, obs.tile);
            const auto & fp = m_local.units[static_cast<std::size_t>(ki)];
            const auto & knownObs = m_knowledge.units()[static_cast<std::size_t>(ki)];
            if (obs.stockRow == NO_STOCK_ROW)
            {
                const int minR = std::max(1, knownObs.minRange);
                const int maxR = std::max(1, knownObs.maxRange);
                const int moveB = unitCanMoveAndFire(ki) ? std::max(0, fp.movement) : 0;
                friendlyCover.push_back({ki, obs.tile, obsHp, moveB, minR, maxR, fp.replacementCost});
            }
            const int beforeSteps = obs.facts ? ceilHpSteps(obs.facts->actorRealHp) : knownObs.hpRounded;
            const int afterSteps = ceilHpSteps(obsHp);
            if (afterSteps < beforeSteps)
                victims.push_back({ki, obs.tile, obsHp, afterSteps, true});
        }
        if (victims.empty()) return 0;

        struct EnemyThreat
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            int damagedMove{0};
            int oneTurnMove{0};
            int strikeRange{1};
            int maxRange{1};
            bool capper{false};
            MilliFunds cost{0};
        };
        std::vector<EnemyThreat> threats;
        std::vector<TilePoint> enemyTiles;
        for (int e = 0; e < static_cast<int>(m_local.units.size()); ++e)
        {
            const auto & ep = m_local.units[static_cast<std::size_t>(e)];
            if (!ep.present || !ep.enemy) continue;
            double hpE = ep.realHp >= 0.0
                ? ep.realHp
                : static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(e)].hpRounded);
            if (hasSnap)
            {
                if (m_fast->evalSnap.enemyReplyHpGen[static_cast<std::size_t>(e)] == snapGen)
                    hpE = static_cast<double>(m_fast->evalSnap.enemyReplyHpVal[static_cast<std::size_t>(e)]);
                else if (m_fast->evalSnap.enemyAfterOwnGen[static_cast<std::size_t>(e)] == snapGen)
                    hpE = static_cast<double>(m_fast->evalSnap.enemyAfterOwnVal[static_cast<std::size_t>(e)]);
            }
            else if (const auto it = eval.enemyReplyHp.find(e); it != eval.enemyReplyHp.end())
            {
                hpE = static_cast<double>(it->second);
            }
            else if (const auto itOwn = eval.enemyAfterOwn.find(e); itOwn != eval.enemyAfterOwn.end())
            {
                hpE = static_cast<double>(itOwn->second);
            }
            if (hpE <= 0.0) continue;
            const bool firedE0 = hasSnap
                ? (m_fast->evalSnap.enemyFiredGen[static_cast<std::size_t>(e)] == snapGen)
                : std::ranges::any_of(eval.shots, [&](const ReplyPassShot & s) {
                    return s.shooterIndex == e;
                });
            const TilePoint posE = (firedE0 && e < static_cast<int>(eval.combatLocations.size()) &&
                                    eval.combatLocations[static_cast<std::size_t>(e)] != INVALID_TILE)
                ? eval.combatLocations[static_cast<std::size_t>(e)]
                : ep.tile;
            enemyTiles.push_back(posE);
            const auto & knownE = m_knowledge.units()[static_cast<std::size_t>(e)];
            const int minR = std::max(1, knownE.minRange);
            const int maxR = std::max(1, knownE.maxRange);
            const int moveE = std::max(0, ep.movement);
            // Symmetric 1-turn pursuit vs 1-turn F1 escape so healthy units do not retreat from phantom double moves.
            const bool eCanMoveFire = unitCanMoveAndFire(e);
            const int oneTurnMove = eCanMoveFire ? moveE : 0;
            const int damagedMove = !eCanMoveFire ? (firedE0 ? 0 : moveE) : oneTurnMove;
            threats.push_back({e, posE, hpE, damagedMove, oneTurnMove, minR, maxR,
                               ep.capper, ep.replacementCost});
        }
        if (threats.empty()) return 0;

        const std::uint32_t occEnemyGen = nextOccEnemyGen();
        for (const auto & th : threats)
        {
            if (th.pos.x >= 0 && th.pos.x < m_local.width && th.pos.y >= 0 && th.pos.y < m_local.height)
            {
                const std::size_t cIdx = static_cast<std::size_t>(th.pos.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(th.pos.x);
                m_occEnemyGen[cIdx] = occEnemyGen;
                m_occEnemyKi[cIdx] = th.ki;
            }
        }
        const std::uint32_t occFriendlyGen = nextOccFriendlyGen();
        for (const auto & ft : friendlyOccupied)
        {
            if (ft.second.x >= 0 && ft.second.x < m_local.width &&
                ft.second.y >= 0 && ft.second.y < m_local.height)
            {
                const std::size_t cIdx = static_cast<std::size_t>(ft.second.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(ft.second.x);
                m_occFriendlyGen[cIdx] = occFriendlyGen;
                m_occFriendlyKi[cIdx] = ft.first;
            }
        }
        std::vector<std::size_t> openEnemyFactoryIndices;
        openEnemyFactoryIndices.reserve(m_enemyFactories.size());
        for (std::size_t fi = 0; fi < m_enemyFactories.size(); ++fi)
        {
            const TilePoint f = m_enemyFactories[fi];
            bool busy = false;
            if (f.x >= 0 && f.x < m_local.width && f.y >= 0 && f.y < m_local.height)
            {
                const std::size_t fIdx = static_cast<std::size_t>(f.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(f.x);
                busy = (m_occEnemyGen[fIdx] == occEnemyGen) || (m_occFriendlyGen[fIdx] == occFriendlyGen);
            }
            else
            {
                busy = std::ranges::any_of(enemyTiles, [&](TilePoint t) { return t == f; }) ||
                    std::ranges::any_of(friendlyOccupied, [&](const auto & ft) { return ft.second == f; });
            }
            if (!busy) openEnemyFactoryIndices.push_back(fi);
        }
        const auto coverDetersThreat = [&](const FriendlyCoverUnit & fc, const EnemyThreat & th) {
            if (fc.ki == th.ki)
                return false;
            const double baseD = maxWeaponBaseDamage(fc.ki, th.ki, fc.strikeRange);
            if (baseD <= 0.0)
                return false;
            const TerrainDefenseRule thDef = m_local.defense ? m_local.defense(th.ki, th.pos) : TerrainDefenseRule{};
            const double rawH = terrainReducedDamage(thDef, baseD, fc.hp, ceilHpSteps(th.hp));
            const double hit = engineShotDamage(rawH);
            if (hit <= 0.0)
                return false;
            const double thAfter = engineHpAfterReply(th.hp, hit);
            const MilliFunds thLoss = combatCapitalLoss(th.cost, th.hp, thAfter);
            MilliFunds fcCounter = 0;
            const int fcFireDist = (fc.strikeRange == 1 && fc.maxRange == 1)
                ? 1
                : std::clamp(manhattanDistance(fc.pos, th.pos), fc.strikeRange, fc.maxRange);
            if (thAfter > 0.0 && unitCanCounterAtDistance(th.ki, fcFireDist))
            {
                const double cB = maxWeaponBaseDamage(th.ki, fc.ki, fcFireDist);
                if (cB > 0.0)
                {
                    const TerrainDefenseRule fcDef = m_local.defense ? m_local.defense(fc.ki, fc.pos) : TerrainDefenseRule{};
                    const double rawC = sameActionCounterDamage(fcDef, cB, th.hp, rawH, ceilHpSteps(fc.hp));
                    fcCounter = combatCapitalLoss(fc.cost, fc.hp, engineHpAfterReply(fc.hp, engineShotDamage(rawC)));
                }
            }
            return thLoss > fcCounter;
        };
        const std::size_t fcCount = friendlyCover.size();
        const std::size_t thCount = threats.size();
        // Lazy tri-state cache: 0 = uncomputed, 1 = false, 2 = true.
        std::vector<std::uint8_t> fcDetersTh(fcCount * thCount, 0);

        std::vector<std::uint8_t> threatSpent(threats.size(), 0);
        std::ranges::sort(victims, [&](const EscapeVictim & a, const EscapeVictim & b) {
            return m_local.units[static_cast<std::size_t>(a.ki)].replacementCost >
                m_local.units[static_cast<std::size_t>(b.ki)].replacementCost;
        });

        struct ShotPlan
        {
            std::size_t threatIdx{std::numeric_limits<std::size_t>::max()};
            double baseDmg{0.0};
            double attackerHp{0.0};
            double counterBase{0.0};
            int strikeRange{1};
            MilliFunds attackerCost{0};
            int attackerKi{NO_UNIT};
            std::uint8_t adjMask{0};
        };
        struct DamagingThreatRef
        {
            std::size_t ti{0};
            double baseDmg{0.0};
            int moveB{0};
        };
        std::vector<DamagingThreatRef> damagingThreats;
        std::vector<ShotPlan> shotsAtQ;
        std::vector<std::size_t> usedHere;
        std::vector<std::size_t> bestUsedThreats;
        MilliFunds totalTrapLoss = 0;
        const auto isThreatCoveredAt = [&](std::size_t fci, std::size_t ti, int victimKi, TilePoint q,
                                           const EnemyThreat & th, int moveB, std::uint8_t adjMask,
                                           TilePoint ignoredFriendly) -> bool {
            std::uint8_t & detState = fcDetersTh[fci * thCount + ti];
            if (detState == 0)
                detState = coverDetersThreat(friendlyCover[fci], th) ? 2 : 1;
            if (detState == 1)
                return false;
            const auto & fc = friendlyCover[fci];
            if (fc.strikeRange > 1)
            {
                if (fc.ki == victimKi)
                    return false;
                if (th.strikeRange == 1)
                {
                    std::uint8_t effMask = 0;
                    for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                    {
                        if ((adjMask & static_cast<std::uint8_t>(1u << dirIdx)) == 0)
                            continue;
                        const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                        const TilePoint adj{q.x + step.dx, q.y + step.dy};
                        if (adj != fc.pos)
                            effMask |= static_cast<std::uint8_t>(1u << dirIdx);
                    }
                    if (effMask == 0)
                        return false;
                    if (canEnemyReachAttackOccupied(th.ki, th.pos, fc.pos, moveB, th.strikeRange, th.maxRange,
                                                    occFriendlyGen, ignoredFriendly))
                        return false;
                    return indirectCoversMeleeSquares(
                        fc.ki, fc.pos, fc.moveBudget, fc.strikeRange, fc.maxRange, q, effMask, occEnemyGen);
                }
                return canFriendlyReachAttackOccupied(
                    fc.ki, fc.pos, th.pos, fc.moveBudget, fc.strikeRange, fc.maxRange, occEnemyGen);
            }
            return canFriendlyReachAttackOccupied(
                fc.ki, fc.pos, q, fc.moveBudget, fc.strikeRange, fc.maxRange, occEnemyGen);
        };
        for (const auto & v : victims)
        {
            const auto & pawn = m_local.units[static_cast<std::size_t>(v.ki)];
            const int gridId = pawnTravelGrid(pawn);
            if (gridId < 0 || gridId >= static_cast<int>(m_local.grids.size()) || pawn.movement <= 0)
                continue;
            collectReachableEscapeTiles(v.ki, gridId, v.tile, pawn.movement, pawn.ignoresCollision, occEnemyGen);
            if (m_escapeTilesScratch.empty()) continue;
            damagingThreats.clear();
            for (std::size_t ti = 0; ti < threats.size(); ++ti)
            {
                if (threatSpent[ti] != 0)
                    continue;
                const auto & th = threats[ti];
                const double baseDmg = maxWeaponBaseDamage(th.ki, v.ki, th.strikeRange);
                if (baseDmg <= 0.0)
                    continue;
                damagingThreats.push_back({ti, baseDmg, v.damaged ? th.damagedMove : th.oneTurnMove});
            }
            if (damagingThreats.empty())
                continue;
            // Exact zero-loss fast probe from furthest escape tiles first (0 is global minimum with empty usedThreats).
            bool foundZeroEscape = false;
            for (auto it = m_escapeTilesScratch.rbegin(); it != m_escapeTilesScratch.rend(); ++it)
            {
                const TilePoint q = *it;
                const TilePoint ignoredFriendly = q != v.tile ? v.tile : INVALID_TILE;
                bool anyUncoveredThreat = false;
                for (const auto & dt : damagingThreats)
                {
                    const auto & th = threats[dt.ti];
                    std::uint8_t probeAdjMask = 0;
                    bool reaches = false;
                    if (th.maxRange == 1)
                    {
                        for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                        {
                            const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                            const TilePoint adj{q.x + step.dx, q.y + step.dy};
                            if (canEnemyReachFiringSquare(th.ki, th.pos, adj, dt.moveB, occFriendlyGen, ignoredFriendly))
                                probeAdjMask |= static_cast<std::uint8_t>(1u << dirIdx);
                        }
                        reaches = probeAdjMask != 0;
                    }
                    else
                    {
                        reaches = canEnemyReachAttackOccupied(
                            th.ki, th.pos, q, dt.moveB, th.strikeRange, th.maxRange, occFriendlyGen, ignoredFriendly);
                    }
                    if (!reaches)
                        continue;
                    if (q != v.tile || !v.damaged)
                    {
                        bool covered = false;
                        for (std::size_t fci = 0; fci < fcCount; ++fci)
                        {
                            if (isThreatCoveredAt(fci, dt.ti, v.ki, q, th, dt.moveB, probeAdjMask, ignoredFriendly))
                            {
                                covered = true;
                                break;
                            }
                        }
                        if (covered)
                            continue;
                    }
                    anyUncoveredThreat = true;
                    break;
                }
                if (!anyUncoveredThreat)
                {
                    foundZeroEscape = true;
                    break;
                }
            }
            if (foundZeroEscape)
                continue;
            MilliFunds minEscapeLoss = std::numeric_limits<MilliFunds>::max();
            bestUsedThreats.clear();
            for (const TilePoint q : m_escapeTilesScratch)
            {
                const TilePoint ignoredFriendly = q != v.tile ? v.tile : INVALID_TILE;
                const TerrainDefenseRule defRule = m_local.defense ? m_local.defense(v.ki, q) : TerrainDefenseRule{};
                shotsAtQ.clear();
                bool hasCombatUnitThreat = false;
                for (const auto & dt : damagingThreats)
                {
                    const auto & th = threats[dt.ti];
                    std::uint8_t adjMask = 0;
                    if (th.maxRange == 1)
                    {
                        for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                        {
                            const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                            const TilePoint adj{q.x + step.dx, q.y + step.dy};
                            if (canEnemyReachFiringSquare(th.ki, th.pos, adj, dt.moveB, occFriendlyGen, ignoredFriendly))
                                adjMask |= static_cast<std::uint8_t>(1u << dirIdx);
                        }
                        if (adjMask == 0)
                            continue;
                    }
                    else if (!canEnemyReachAttackOccupied(th.ki, th.pos, q, dt.moveB, th.strikeRange, th.maxRange,
                                                          occFriendlyGen, ignoredFriendly))
                    {
                        continue;
                    }
                    if (v.damaged && q != v.tile)
                    {
                        bool coveredByFriendly = false;
                        for (std::size_t fci = 0; fci < fcCount; ++fci)
                        {
                            if (isThreatCoveredAt(fci, dt.ti, v.ki, q, th, dt.moveB, adjMask, ignoredFriendly))
                            {
                                coveredByFriendly = true;
                                break;
                            }
                        }
                        if (coveredByFriendly) continue;
                    }
                    if (!th.capper) hasCombatUnitThreat = true;
                    const int fireDist = (th.strikeRange == 1 && th.maxRange == 1)
                        ? 1
                        : std::clamp(manhattanDistance(th.pos, q), th.strikeRange, th.maxRange);
                    const double cBase = unitCanCounterAtDistance(v.ki, fireDist)
                        ? maxWeaponBaseDamage(v.ki, th.ki, fireDist) : 0.0;
                    shotsAtQ.push_back({dt.ti, dt.baseDmg, th.hp, cBase, th.strikeRange, th.cost, th.ki, adjMask});
                }
                if (!v.damaged && !shotsAtQ.empty())
                {
                    const bool allCovered = std::ranges::all_of(shotsAtQ, [&](const ShotPlan & sp) {
                        if (sp.threatIdx >= threats.size())
                            return false;
                        const auto & th = threats[sp.threatIdx];
                        const int moveB = th.oneTurnMove;
                        for (std::size_t fci = 0; fci < fcCount; ++fci)
                        {
                            if (isThreatCoveredAt(fci, sp.threatIdx, v.ki, q, th, moveB, sp.adjMask, ignoredFriendly))
                                return true;
                        }
                        return false;
                    });
                    if (allCovered)
                    {
                        minEscapeLoss = 0;
                        bestUsedThreats.clear();
                        break;
                    }
                }
                if (!v.damaged && hasCombatUnitThreat && m_productionModel != nullptr)
                {
                    for (const std::size_t fi : openEnemyFactoryIndices)
                    {
                        const TilePoint f = m_enemyFactories[fi];
                        const auto & counter = hasPrecompCounter
                            ? m_fast->enemyFactoryCounter[fi * m_unitCount + static_cast<std::size_t>(v.ki)]
                            : m_productionModel->bestEnemyCounterFromSite(f, v.ki);
                        if (!counter || counter->baseDamageVsFriendly <= 0.0)
                            continue;
                        const int cMove = counter->canMoveAndFire ? counter->movementPoints : 0;
                        std::uint8_t cAdjMask = 0;
                        if (counter->maxRange == 1)
                        {
                            for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                            {
                                const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                                const TilePoint adj{q.x + step.dx, q.y + step.dy};
                                if (adj.x < 0 || adj.x >= m_local.width || adj.y < 0 || adj.y >= m_local.height)
                                    continue;
                                const std::size_t aIdx =
                                    static_cast<std::size_t>(adj.y) * static_cast<std::size_t>(m_local.width) +
                                    static_cast<std::size_t>(adj.x);
                                if (m_occEnemyGen[aIdx] == occEnemyGen)
                                    continue;
                                if (m_occFriendlyGen[aIdx] == occFriendlyGen && adj != ignoredFriendly)
                                    continue;
                                if (gridTileDistance(counter->gridId, f, adj, false) <= cMove)
                                    cAdjMask |= static_cast<std::uint8_t>(1u << dirIdx);
                            }
                        }
                        const bool reachesQ = counter->maxRange == 1
                            ? cAdjMask != 0
                            : canSpawnReachAttack(counter->gridId, cMove, counter->minRange, counter->maxRange, f, q);
                        if (reachesQ)
                        {
                            shotsAtQ.push_back({std::numeric_limits<std::size_t>::max(),
                                                counter->baseDamageVsFriendly,
                                                static_cast<double>(UNIT_HP_STEPS),
                                                counter->friendlyReturnDamage, counter->minRange,
                                                counter->cost, NO_UNIT, cAdjMask});
                            break;
                        }
                    }
                }
                std::stable_sort(shotsAtQ.begin(), shotsAtQ.end(), [](const ShotPlan & a, const ShotPlan & b) {
                    const double sa = a.baseDmg * a.attackerHp;
                    const double sb = b.baseDmg * b.attackerHp;
                    if (sa != sb) return sa > sb;
                    return std::popcount(a.adjMask) < std::popcount(b.adjMask);
                });
                MilliFunds worstAtQ = 0;
                double remHp = v.hpAfterE0;
                MilliFunds combinedGain = 0;
                usedHere.clear();
                std::uint8_t usedAdjMask = 0;
                for (const auto & sp : shotsAtQ)
                {
                    if (remHp <= 0.0) break;
                    std::uint8_t chosenDirMask = 0;
                    if (sp.adjMask != 0)
                    {
                        const std::uint8_t freeMask = static_cast<std::uint8_t>(sp.adjMask & ~usedAdjMask);
                        if (freeMask == 0)
                            continue;
                        for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                        {
                            if ((freeMask & static_cast<std::uint8_t>(1u << dirIdx)) != 0)
                            {
                                chosenDirMask = static_cast<std::uint8_t>(1u << dirIdx);
                                break;
                            }
                        }
                    }
                    const double rawHit = terrainReducedDamage(defRule, sp.baseDmg, sp.attackerHp, ceilHpSteps(remHp));
                    const double hit = engineShotDamage(rawHit);
                    if (hit <= 0.0) continue;
                    const double afterU = engineHpAfterReply(remHp, hit);
                    MilliFunds capLoss = combatCapitalLoss(pawn.replacementCost, remHp, afterU);
                    if (afterU <= 0.0)
                        capLoss += pawn.loadedCargoCost;
                    MilliFunds counterLoss = 0;
                    if (afterU > 0.0 && sp.counterBase > 0.0)
                    {
                        const TerrainDefenseRule eDef = (sp.attackerKi != NO_UNIT && m_local.defense)
                            ? m_local.defense(sp.attackerKi, q) : TerrainDefenseRule{};
                        const double rawC = sameActionCounterDamage(
                            eDef, sp.counterBase, remHp, rawHit, ceilHpSteps(sp.attackerHp));
                        const double eAfter = engineHpAfterReply(sp.attackerHp, engineShotDamage(rawC));
                        counterLoss = combatCapitalLoss(sp.attackerCost, sp.attackerHp, eAfter);
                    }
                    const MilliFunds netGain = capLoss - counterLoss;
                    if (netGain > worstAtQ) worstAtQ = netGain;
                    if (netGain > 0 || afterU <= 0.0)
                    {
                        combinedGain += netGain;
                        remHp = afterU;
                        usedAdjMask |= chosenDirMask;
                        if (sp.threatIdx < threats.size())
                            usedHere.push_back(sp.threatIdx);
                        if (combinedGain > worstAtQ) worstAtQ = combinedGain;
                    }
                }
                if (worstAtQ < minEscapeLoss)
                {
                    minEscapeLoss = worstAtQ;
                    bestUsedThreats.assign(usedHere.begin(), usedHere.end());
                }
                if (minEscapeLoss == 0)
                    break;
            }
            if (minEscapeLoss > 0 && minEscapeLoss < std::numeric_limits<MilliFunds>::max())
            {
                for (const std::size_t ti : bestUsedThreats)
                    threatSpent[ti] = 1;
                RelativeStockDetail::checkedAdd(totalTrapLoss, minEscapeLoss);
            }
        }
        return totalTrapLoss;
    }

    MilliFunds UnifiedTeamEvaluator::computeEnemyDenial(const ReplyPassEvaluation & eval)
    {
        std::vector<std::pair<int, double>> finalEnemyHp;
        finalEnemyHp.reserve(eval.actors.size());
        for (const auto & actor : eval.actors)
        {
            if (actor.ownShot.target == NO_UNIT || isTerrainTargetId(actor.ownShot.target)) continue;
            finalEnemyHp.emplace_back(actor.ownShot.target, actor.ownShot.targetAfter);
        }
        if (finalEnemyHp.empty() && m_fast && !m_fast->anyEnemyCapturing)
            return 0;
        if (finalEnemyHp.size() > 1)
        {
            std::sort(finalEnemyHp.begin(), finalEnemyHp.end(),
                      [](const auto & a, const auto & b) { return a.first < b.first; });
            std::size_t writeIdx = 0;
            for (std::size_t i = 0; i < finalEnemyHp.size(); ++i)
            {
                if (writeIdx > 0 && finalEnemyHp[writeIdx - 1].first == finalEnemyHp[i].first)
                    finalEnemyHp[writeIdx - 1].second = std::min(finalEnemyHp[writeIdx - 1].second, finalEnemyHp[i].second);
                else
                    finalEnemyHp[writeIdx++] = finalEnemyHp[i];
            }
            finalEnemyHp.resize(writeIdx);
        }
        const int horizon = m_stockField.horizonTurns();
        const int capPts = m_stockField.capturePointsToCapture();
        const auto isKilledInF0 = [&](int ki) {
            for (const auto & [tk, hp] : finalEnemyHp)
            {
                if (tk == ki)
                    return hp <= 0.0;
                if (tk > ki)
                    break;
            }
            return false;
        };
        const auto findCapturingProp = [&](int targetKi) -> const PropertyFacts * {
            if (m_fast && targetKi >= 0 && static_cast<std::size_t>(targetKi) < m_fast->capturingPropIdxByEnemyKi.size())
            {
                const int idx = m_fast->capturingPropIdxByEnemyKi[static_cast<std::size_t>(targetKi)];
                return (idx >= 0 && static_cast<std::size_t>(idx) < m_properties.size())
                    ? &m_properties[static_cast<std::size_t>(idx)] : nullptr;
            }
            const auto prop = std::ranges::find_if(m_properties, [&](const PropertyFacts & p) {
                return p.capturable && p.capturerIndex == targetKi && p.capturePoints > 0;
            });
            return prop != m_properties.end() ? &(*prop) : nullptr;
        };
        // Bound killed-capper interrupt delay by the fastest surviving backup capper or factory replacement.
        const auto boundedKillInterruptCredit = [&](int targetKi, const OpenCaptureInterruptInfo & raw) -> MilliFunds {
            if (raw.delayCredit <= 0 || targetKi < 0 ||
                targetKi >= static_cast<int>(m_knowledge.units().size()))
                return raw.delayCredit;
            const PropertyFacts * prop = findCapturingProp(targetKi);
            if (prop == nullptr) return raw.delayCredit;
            const int slot = m_stockField.columnSlotAt({prop->x, prop->y});
            if (slot == NO_STOCK_COLUMN) return raw.delayCredit;
            const auto & killedUnit = m_knowledge.units()[static_cast<std::size_t>(targetKi)];
            const int beforeTurns = static_cast<int>(widenedCaptureTurns(
                prop->capturePoints, killedUnit.captureRate, capPts));
            int bestReplaceFinish = std::numeric_limits<int>::max();
            const TilePoint propTile{prop->x, prop->y};
            const auto checkBackupCapper = [&](int e) {
                if (e == targetKi || isKilledInF0(e)) return;
                const auto & ep = m_local.units[static_cast<std::size_t>(e)];
                if (!ep.present || !ep.enemy || !ep.capper) return;
                const auto & knownE = m_knowledge.units()[static_cast<std::size_t>(e)];
                if (knownE.captureRate <= 0 || knownE.movementPoints <= 0) return;
                const int dist = gridMoveCostForUnit(e, ep.tile, propTile);
                const int arriveTurns = (dist + knownE.movementPoints - 1) / knownE.movementPoints;
                if (m_fast && m_fast->overmatch.evalGen != 0 && e >= 0 &&
                    static_cast<std::size_t>(e) < m_unitCount &&
                    m_fast->overmatch.enemyConcededMask[static_cast<std::size_t>(e)] != 0 &&
                    m_fast->overmatch.enemyOvermatchTurn[static_cast<std::size_t>(e)] <= std::max(1, arriveTurns))
                    return;
                const int capTurns = (capPts + knownE.captureRate - 1) / knownE.captureRate;
                bestReplaceFinish = std::min(bestReplaceFinish, arriveTurns + capTurns);
            };
            if (m_fast)
            {
                for (const int e : m_fast->enemyCapperKis)
                    checkBackupCapper(e);
            }
            else
            {
                for (int e = 0; e < static_cast<int>(m_local.units.size()); ++e)
                    checkBackupCapper(e);
            }
            for (const TilePoint f : m_enemyCapperFactories)
            {
                const int dist = m_sampleCapperKi != NO_UNIT
                    ? gridMoveCostForUnit(m_sampleCapperKi, f, propTile)
                    : (!m_local.grids.empty() ? gridTileDistance(0, f, propTile, false) : UNIFIED_UNREACHABLE_COST);
                if (dist >= UNIFIED_UNREACHABLE_COST)
                    continue;
                const int moveCap = m_sampleCapperKi != NO_UNIT
                    ? std::max(1, m_knowledge.units()[static_cast<std::size_t>(m_sampleCapperKi)].movementPoints)
                    : std::max(1, killedUnit.movementPoints);
                const int arriveTurns = 1 + (dist + moveCap - 1) / moveCap;
                const int capTurns = (capPts + UNIT_HP_STEPS - 1) / UNIT_HP_STEPS;
                bestReplaceFinish = std::min(bestReplaceFinish, arriveTurns + capTurns - 1);
            }
            if (bestReplaceFinish >= std::numeric_limits<int>::max()) return raw.delayCredit;
            const int delayTurns = std::max(0, std::min(horizon, bestReplaceFinish - beforeTurns));
            const auto col = mirroredColumn(m_stockField.enemyColumn(slot));
            const MilliFunds swing = incomeSwing(col.income, delayTurns, col.ownerBefore, OwnerSign::Enemy);
            const MilliFunds bounded = swing < 0 ? -swing : swing;
            return std::min(raw.delayCredit, bounded);
        };
        MilliFunds total = 0;
        if (!finalEnemyHp.empty())
        {
            std::vector<std::int32_t> killedCapturingEnemies;
            std::vector<std::int32_t> killedRoamingCappers;
            MilliFunds woundedInterruptCredit = 0;
            MilliFunds killedInterruptFloor = 0;
            for (const auto & [targetKi, hpAfter] : finalEnemyHp)
            {
                const auto interrupt = openRefinementCaptureInterruptCredit(
                    m_knowledge, m_stockField, m_properties, targetKi, hpAfter);
                if (hpAfter <= 0.0)
                {
                    const bool hasKnown = targetKi >= 0 &&
                        targetKi < static_cast<int>(m_knowledge.units().size());
                    const bool capturing = hasKnown &&
                        m_knowledge.units()[static_cast<std::size_t>(targetKi)].capturePoints > 0;
                    const int rateE = hasKnown
                        ? m_knowledge.units()[static_cast<std::size_t>(targetKi)].captureRate : 0;
                    const bool viableCapper = hasKnown &&
                        (capturing || (rateE > 0 && (capPts + rateE - 1) / rateE <= horizon));
                    bool killedCpZeroOnOwnProp = false;
                    if (hasKnown && !capturing)
                    {
                        const auto & ku = m_knowledge.units()[static_cast<std::size_t>(targetKi)];
                        if (ku.canCapture && ku.captureRate > 0)
                        {
                            const TilePoint kuTile{ku.x, ku.y};
                            const auto ownPropIt = std::ranges::find_if(m_ownCapturableProperties, [&](const OwnCapturableProperty & op) {
                                return op.tile == kuTile;
                            });
                            if (ownPropIt != m_ownCapturableProperties.end())
                            {
                                killedCpZeroOnOwnProp = true;
                                const int beforeTurns = static_cast<int>(widenedCaptureTurns(0, ku.captureRate, capPts));
                                int bestReplaceFinish = std::numeric_limits<int>::max();
                                const auto checkBackup = [&](int e) {
                                    if (e == targetKi || isKilledInF0(e))
                                        return;
                                    const auto & ep = m_local.units[static_cast<std::size_t>(e)];
                                    if (!ep.present || !ep.enemy || !ep.capper)
                                        return;
                                    const auto & knownE = m_knowledge.units()[static_cast<std::size_t>(e)];
                                    if (knownE.captureRate <= 0 || knownE.movementPoints <= 0)
                                        return;
                                    const int dist = gridMoveCostForUnit(e, ep.tile, kuTile);
                                    if (dist >= UNIFIED_UNREACHABLE_COST)
                                        return;
                                    const int arriveTurns = (dist + knownE.movementPoints - 1) / knownE.movementPoints;
                                    if (m_fast && m_fast->overmatch.evalGen != 0 && e >= 0 &&
                                        static_cast<std::size_t>(e) < m_unitCount &&
                                        m_fast->overmatch.enemyConcededMask[static_cast<std::size_t>(e)] != 0 &&
                                        m_fast->overmatch.enemyOvermatchTurn[static_cast<std::size_t>(e)] <= std::max(1, arriveTurns))
                                        return;
                                    const int capTurns = (capPts + knownE.captureRate - 1) / knownE.captureRate;
                                    bestReplaceFinish = std::min(bestReplaceFinish, arriveTurns + capTurns);
                                };
                                if (m_fast)
                                {
                                    for (const int e : m_fast->enemyCapperKis)
                                        checkBackup(e);
                                }
                                else
                                {
                                    for (int e = 0; e < static_cast<int>(m_local.units.size()); ++e)
                                        checkBackup(e);
                                }
                                for (const TilePoint f : m_enemyCapperFactories)
                                {
                                    const int dist = m_sampleCapperKi != NO_UNIT
                                        ? gridMoveCostForUnit(m_sampleCapperKi, f, kuTile)
                                        : (!m_local.grids.empty() ? gridTileDistance(0, f, kuTile, false) : UNIFIED_UNREACHABLE_COST);
                                    if (dist >= UNIFIED_UNREACHABLE_COST)
                                        continue;
                                    const int moveCap = m_sampleCapperKi != NO_UNIT
                                        ? std::max(1, m_knowledge.units()[static_cast<std::size_t>(m_sampleCapperKi)].movementPoints)
                                        : std::max(1, ku.movementPoints);
                                    const int arriveTurns = 1 + (dist + moveCap - 1) / moveCap;
                                    const int capTurns = (capPts + UNIT_HP_STEPS - 1) / UNIT_HP_STEPS;
                                    bestReplaceFinish = std::min(bestReplaceFinish, arriveTurns + capTurns - 1);
                                }
                                const int delayTurns = bestReplaceFinish < std::numeric_limits<int>::max()
                                    ? std::max(0, std::min(horizon, bestReplaceFinish - beforeTurns))
                                    : std::max(0, horizon - beforeTurns);
                                if (delayTurns > 0)
                                {
                                    const MilliFunds swing = incomeSwing(
                                        ownPropIt->income, delayTurns, OwnerSign::Ours, OwnerSign::Enemy);
                                    const MilliFunds incDelay = swing < 0 ? -swing : swing;
                                    RelativeStockDetail::checkedAdd(killedInterruptFloor, incDelay);
                                    if (m_productionModel != nullptr && m_productionModel->valid())
                                    {
                                        RelativeStockDetail::checkedAdd(
                                            killedInterruptFloor,
                                            m_productionModel->enemyCaptureInterruptStrategicValue(
                                                ownPropIt->tile, delayTurns, horizon));
                                    }
                                }
                            }
                        }
                    }
                    if (viableCapper)
                    {
                        if (capturing)
                            killedCapturingEnemies.push_back(targetKi);
                        else if (!killedCpZeroOnOwnProp)
                            killedRoamingCappers.push_back(targetKi);
                    }
                    RelativeStockDetail::checkedAdd(
                        killedInterruptFloor, boundedKillInterruptCredit(targetKi, interrupt));
                    // Also mirror strategic capture denial when killing an enemy capturing a Com Tower, Power Plant, or production site.
                    if (capturing && m_productionModel != nullptr && m_productionModel->valid())
                    {
                        const PropertyFacts * prop = findCapturingProp(targetKi);
                        if (prop != nullptr)
                        {
                            const int delayTurns = std::max(1, (capPts + std::max(1, rateE) - 1) / std::max(1, rateE));
                            RelativeStockDetail::checkedAdd(
                                killedInterruptFloor,
                                m_productionModel->enemyCaptureInterruptStrategicValue({prop->x, prop->y}, delayTurns, horizon));
                        }
                    }
                }
                else
                {
                    if (interrupt.delayCredit > 0)
                        RelativeStockDetail::checkedAdd(woundedInterruptCredit, interrupt.delayCredit);
                    if (targetKi >= 0 && targetKi < static_cast<int>(m_knowledge.units().size()))
                    {
                        const auto & ku = m_knowledge.units()[static_cast<std::size_t>(targetKi)];
                        if (ku.capturePoints > 0 && ku.captureRate > 0)
                        {
                            if (m_productionModel != nullptr && m_productionModel->valid())
                            {
                                const PropertyFacts * prop = findCapturingProp(targetKi);
                                if (prop != nullptr)
                                {
                                    const int beforeTurns = static_cast<int>(widenedCaptureTurns(prop->capturePoints, ku.captureRate, capPts));
                                    const int afterSteps = ceilHpSteps(hpAfter);
                                    const int afterRate = replyCaptureRate(
                                        ku.captureRate, std::max(0, ku.hpRounded - afterSteps), afterSteps <= 0);
                                    const int afterTurns = afterRate > 0
                                        ? static_cast<int>(widenedCaptureTurns(prop->capturePoints, afterRate, capPts))
                                        : horizon;
                                    const int delayTurns = std::max(0, afterTurns - beforeTurns);
                                    if (delayTurns > 0)
                                    {
                                        RelativeStockDetail::checkedAdd(
                                            woundedInterruptCredit,
                                            m_productionModel->enemyCaptureInterruptStrategicValue(
                                                {prop->x, prop->y}, delayTurns, horizon));
                                    }
                                }
                            }
                        }
                        else if (ku.canCapture && ku.capturePoints == 0 && ku.captureRate > 0)
                        {
                            // Price exact capture-delay credit when wounding a cp==0 enemy capper already standing on an own property.
                            const TilePoint kuTile{ku.x, ku.y};
                            const auto ownPropIt = std::ranges::find_if(m_ownCapturableProperties, [&](const OwnCapturableProperty & op) {
                                return op.tile == kuTile;
                            });
                            if (ownPropIt != m_ownCapturableProperties.end())
                            {
                                const int beforeTurns = static_cast<int>(widenedCaptureTurns(0, ku.captureRate, capPts));
                                const int afterSteps = ceilHpSteps(hpAfter);
                                const int afterRate = replyCaptureRate(
                                    ku.captureRate, std::max(0, ku.hpRounded - afterSteps), afterSteps <= 0);
                                const int afterTurns = afterRate > 0
                                    ? static_cast<int>(widenedCaptureTurns(0, afterRate, capPts))
                                    : horizon;
                                const int delayTurns = std::max(0, std::min(horizon, afterTurns - beforeTurns));
                                if (delayTurns > 0)
                                {
                                    const MilliFunds swing = incomeSwing(
                                        ownPropIt->income, delayTurns, OwnerSign::Ours, OwnerSign::Enemy);
                                    const MilliFunds incDelay = swing < 0 ? -swing : swing;
                                    RelativeStockDetail::checkedAdd(woundedInterruptCredit, incDelay);
                                    if (m_productionModel != nullptr && m_productionModel->valid())
                                    {
                                        RelativeStockDetail::checkedAdd(
                                            woundedInterruptCredit,
                                            m_productionModel->enemyCaptureInterruptStrategicValue(
                                                ownPropIt->tile, delayTurns, horizon));
                                    }
                                }
                            }
                        }
                    }
                }
            }
            // Active capturing enemies use exact stock loss; non-capturing enemies use exact neutral-race delay only.
            const MilliFunds killedStockLoss = killedCapturingEnemies.empty()
                ? 0 : m_stockField.enemyStockLoss(killedCapturingEnemies);
            MilliFunds roamingDenialCredit = 0;
            if (!killedRoamingCappers.empty() && !m_unownedNeutralProperties.empty())
            {
                std::vector<TilePoint> claimedProps;
                const bool hasNeutralSwings = m_fast &&
                    m_fast->neutralPropSwings.size() == m_unownedNeutralProperties.size();
                for (const std::int32_t killedKi : killedRoamingCappers)
                {
                    const auto & ku = m_knowledge.units()[static_cast<std::size_t>(killedKi)];
                    const int moveE = std::max(1, ku.movementPoints);
                    TilePoint bestProp = INVALID_TILE;
                    MilliFunds bestCredit = 0;
                    for (std::size_t pi = 0; pi < m_unownedNeutralProperties.size(); ++pi)
                    {
                        const TilePoint propTile = m_unownedNeutralProperties[pi];
                        if (std::ranges::find(claimedProps, propTile) != claimedProps.end())
                            continue;
                        const int killDist = gridMoveCostForUnit(killedKi, {ku.x, ku.y}, propTile);
                        if (killDist >= UNIFIED_UNREACHABLE_COST)
                            continue;
                        const int killArrive = (killDist + moveE - 1) / moveE;
                        if (killArrive >= horizon)
                            continue;
                        int replaceArrive = std::numeric_limits<int>::max();
                        const auto checkReplaceCapper = [&](int e) {
                            if (e == killedKi || isKilledInF0(e) ||
                                std::ranges::find(killedRoamingCappers, e) != killedRoamingCappers.end())
                                return;
                            const auto & ep = m_local.units[static_cast<std::size_t>(e)];
                            if (!ep.present || !ep.enemy || !ep.capper) return;
                            const int eMove = std::max(1, ep.movement);
                            const int dist = gridMoveCostForUnit(e, ep.tile, propTile);
                            if (dist < UNIFIED_UNREACHABLE_COST)
                            {
                                const int eArrive = (dist + eMove - 1) / eMove;
                                if (m_fast && m_fast->overmatch.evalGen != 0 && e >= 0 &&
                                    static_cast<std::size_t>(e) < m_unitCount &&
                                    m_fast->overmatch.enemyConcededMask[static_cast<std::size_t>(e)] != 0 &&
                                    m_fast->overmatch.enemyOvermatchTurn[static_cast<std::size_t>(e)] <= std::max(1, eArrive))
                                    return;
                                replaceArrive = std::min(replaceArrive, eArrive);
                            }
                        };
                        if (m_fast)
                        {
                            for (const int e : m_fast->enemyCapperKis)
                                checkReplaceCapper(e);
                        }
                        else
                        {
                            for (int e = 0; e < static_cast<int>(m_local.units.size()); ++e)
                                checkReplaceCapper(e);
                        }
                        for (const TilePoint f : m_enemyCapperFactories)
                        {
                            const int dist = gridMoveCostForUnit(killedKi, f, propTile);
                            if (dist < UNIFIED_UNREACHABLE_COST)
                                replaceArrive = std::min(replaceArrive, 1 + (dist + moveE - 1) / moveE);
                        }
                        const int delay = replaceArrive >= std::numeric_limits<int>::max()
                            ? (horizon - killArrive)
                            : std::max(0, std::min(horizon, replaceArrive) - killArrive);
                        const MilliFunds swing = hasNeutralSwings
                            ? m_fast->neutralPropSwings[pi]
                            : propertyOneTurnSwingAt(propTile);
                        const MilliFunds propCredit = static_cast<MilliFunds>(delay) * swing;
                        if (propCredit > bestCredit)
                        {
                            bestCredit = propCredit;
                            bestProp = propTile;
                        }
                    }
                    if (bestCredit > 0 && bestProp != INVALID_TILE)
                    {
                        claimedProps.push_back(bestProp);
                        RelativeStockDetail::checkedAdd(roamingDenialCredit, bestCredit);
                    }
                }
            }
            total = std::max(killedStockLoss, killedInterruptFloor);
            RelativeStockDetail::checkedAdd(total, roamingDenialCredit);
            RelativeStockDetail::checkedAdd(total, woundedInterruptCredit);
        }
        // Credit exact capture delay when an active enemy capper shoots instead of capturing on E0.
        if (!eval.shots.empty() && (!m_fast || m_fast->anyEnemyCapturing))
        {
            const bool hasSnap = m_fast && m_fast->evalSnap.activeEval == &eval;
            const std::uint32_t snapGen = hasSnap ? m_fast->evalSnap.gen : 0;
            std::vector<std::uint8_t> replyShooterSeen(m_local.units.size(), 0);
            for (const ReplyPassShot & shot : eval.shots)
            {
                const int e = shot.shooterIndex;
                if (e < 0 || e >= static_cast<int>(m_local.units.size()) ||
                    e >= static_cast<int>(m_knowledge.units().size()) ||
                    replyShooterSeen[static_cast<std::size_t>(e)] != 0)
                    continue;
                replyShooterSeen[static_cast<std::size_t>(e)] = 1;
                const auto & ep = m_local.units[static_cast<std::size_t>(e)];
                if (!ep.present || !ep.enemy || !ep.capper) continue;
                const auto & knownE = m_knowledge.units()[static_cast<std::size_t>(e)];
                if (knownE.captureRate <= 0 || knownE.capturePoints <= 0) continue;
                const TilePoint shotPos = (e < static_cast<int>(eval.combatLocations.size()) &&
                                           eval.combatLocations[static_cast<std::size_t>(e)] != INVALID_TILE)
                    ? eval.combatLocations[static_cast<std::size_t>(e)]
                    : ep.tile;
                double afterHp = static_cast<double>(knownE.hpRounded);
                if (hasSnap)
                {
                    if (m_fast->evalSnap.enemyReplyHpGen[static_cast<std::size_t>(e)] == snapGen)
                        afterHp = static_cast<double>(m_fast->evalSnap.enemyReplyHpVal[static_cast<std::size_t>(e)]);
                }
                else if (const auto replyHpIt = eval.enemyReplyHp.find(e); replyHpIt != eval.enemyReplyHp.end())
                {
                    afterHp = static_cast<double>(replyHpIt->second);
                }
                const MilliFunds shotNet = shot.targetCapital - shot.counterCapital;
                MilliFunds capperInterruptCredit = 0;
                if (shotPos != ep.tile)
                {
                    const auto abandoned = openRefinementCaptureInterruptCredit(
                        m_knowledge, m_stockField, m_properties, e, 0.0);
                    RelativeStockDetail::checkedAdd(capperInterruptCredit, boundedKillInterruptCredit(e, abandoned));
                }
                else
                {
                    RelativeStockDetail::checkedAdd(capperInterruptCredit, propertyOneTurnSwingAt(ep.tile));
                    const auto wounded = openRefinementCaptureInterruptCredit(
                        m_knowledge, m_stockField, m_properties, e, afterHp);
                    RelativeStockDetail::checkedAdd(capperInterruptCredit, wounded.delayCredit);
                }
                if (shotNet > capperInterruptCredit)
                    RelativeStockDetail::checkedAdd(total, capperInterruptCredit);
            }
        }
        return scalePaybackToRelevanceHorizon(total, horizon);
    }

    std::pair<int, int> UnifiedTeamEvaluator::unitAttackRangeUncached(int ki) const
    {
        if (ki >= 0 && ki < static_cast<int>(m_knowledge.units().size()))
        {
            const auto & known = m_knowledge.units()[static_cast<std::size_t>(ki)];
            return {std::max(1, known.minRange), std::max(1, known.maxRange)};
        }
        return {1, 1};
    }

    std::pair<int, int> UnifiedTeamEvaluator::unitAttackRange(int ki) const
    {
        if (ki >= 0 && ki < static_cast<int>(m_unitRanges.size()))
            return m_unitRanges[static_cast<std::size_t>(ki)];
        return unitAttackRangeUncached(ki);
    }

    bool UnifiedTeamEvaluator::tileEnterable(const MobilityCostGrid & grid, TilePoint t)
    {
        if (!grid.onGrid(t.x, t.y)) return false;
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
        const std::size_t cellCount = static_cast<std::size_t>(m_local.width) * static_cast<std::size_t>(m_local.height);
        std::vector<std::int32_t> dist(cellCount, std::numeric_limits<std::int32_t>::max());
        if (targets.empty() || m_local.width <= 0 || m_local.height <= 0)
            return dist;
        const int width = m_local.width;
        const auto idxOf = [width](TilePoint t) {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(t.x);
        };
        const bool useDial = m_fast && minStepCost >= 1 && maxFiniteCost >= 1 && maxFiniteCost <= MAX_DIAL_COST;
        if (useDial)
        {
            const std::size_t bucketCount = static_cast<std::size_t>(maxFiniteCost) + 1;
            auto & buckets = m_fast->revDialBuckets;
            for (std::size_t b = 0; b < bucketCount; ++b)
                buckets[b].clear();
            std::size_t remaining = 0;
            for (const TilePoint t : targets)
            {
                if (!grid.onGrid(t.x, t.y)) continue;
                if (minRange == 0)
                {
                    const std::size_t tIdx = idxOf(t);
                    if (dist[tIdx] > 0)
                    {
                        dist[tIdx] = 0;
                        buckets[0].push_back(static_cast<std::uint32_t>(tIdx));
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
                            if (d < minRange || d > maxRange || !tileEnterable(grid, p)) continue;
                            const std::size_t pIdx = idxOf(p);
                            if (dist[pIdx] > 0)
                            {
                                dist[pIdx] = 0;
                                buckets[0].push_back(static_cast<std::uint32_t>(pIdx));
                                ++remaining;
                            }
                        }
                    }
                }
            }
            std::int32_t curD = 0;
            while (remaining > 0)
            {
                auto & bucket = buckets[static_cast<std::size_t>(curD) % bucketCount];
                while (bucket.empty())
                {
                    ++curD;
                    const std::size_t bIdx = static_cast<std::size_t>(curD) % bucketCount;
                    if (!buckets[bIdx].empty())
                        break;
                }
                auto & active = buckets[static_cast<std::size_t>(curD) % bucketCount];
                while (!active.empty())
                {
                    const std::size_t curIdx = active.back();
                    active.pop_back();
                    --remaining;
                    if (curD > dist[curIdx]) continue;
                    const int cx = static_cast<int>(curIdx % static_cast<std::size_t>(width));
                    const int cy = static_cast<int>(curIdx / static_cast<std::size_t>(width));
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        const StepVector step = entryStep(dir);
                        const int px = cx - step.dx;
                        const int py = cy - step.dy;
                        if (!grid.onGrid(px, py)) continue;
                        const std::int32_t c = grid.cost(cx, cy, dir);
                        if (c == IMPASSABLE_COST) continue;
                        const std::int32_t nd = curD + c;
                        const std::size_t pIdx = static_cast<std::size_t>(py) * static_cast<std::size_t>(width) +
                            static_cast<std::size_t>(px);
                        if (nd < dist[pIdx])
                        {
                            dist[pIdx] = nd;
                            buckets[static_cast<std::size_t>(nd) % bucketCount].push_back(static_cast<std::uint32_t>(pIdx));
                            ++remaining;
                        }
                    }
                }
                ++curD;
            }
            return dist;
        }
        using Node = std::pair<std::int32_t, TilePoint>;
        const auto cmp = [](const Node & a, const Node & b) { return a.first > b.first; };
        std::vector<Node> localHeap;
        auto & heap = m_fast ? m_fast->revBfsHeap : localHeap;
        heap.clear();
        for (const TilePoint t : targets)
        {
            if (!grid.onGrid(t.x, t.y)) continue;
            if (minRange == 0)
            {
                if (dist[idxOf(t)] > 0)
                {
                    dist[idxOf(t)] = 0;
                    heap.push_back({0, t});
                    std::push_heap(heap.begin(), heap.end(), cmp);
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
                        if (d < minRange || d > maxRange || !tileEnterable(grid, p)) continue;
                        if (dist[idxOf(p)] > 0)
                        {
                            dist[idxOf(p)] = 0;
                            heap.push_back({0, p});
                            std::push_heap(heap.begin(), heap.end(), cmp);
                        }
                    }
                }
            }
        }
        while (!heap.empty())
        {
            std::pop_heap(heap.begin(), heap.end(), cmp);
            const auto [d, cur] = heap.back();
            heap.pop_back();
            if (d > dist[idxOf(cur)]) continue;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const TilePoint prev{cur.x - step.dx, cur.y - step.dy};
                if (!grid.onGrid(prev.x, prev.y)) continue;
                const std::int32_t c = grid.cost(cur.x, cur.y, dir);
                if (c == IMPASSABLE_COST) continue;
                const std::int32_t nd = d + c;
                if (nd < dist[idxOf(prev)])
                {
                    dist[idxOf(prev)] = nd;
                    heap.push_back({nd, prev});
                    std::push_heap(heap.begin(), heap.end(), cmp);
                }
            }
        }
        return dist;
    }

    std::vector<std::int32_t> UnifiedTeamEvaluator::buildReversePathDistances(
        int gridId, std::span<const TilePoint> targets, int minRange, int maxRange) const
    {
        if (gridId < 0 || gridId >= static_cast<int>(m_local.grids.size()))
            return std::vector<std::int32_t>(
                static_cast<std::size_t>(std::max(0, m_local.width)) * static_cast<std::size_t>(std::max(0, m_local.height)),
                std::numeric_limits<std::int32_t>::max());
        const int minStep = (m_fast && static_cast<std::size_t>(gridId) < m_fast->gridMinStepCost.size())
            ? m_fast->gridMinStepCost[static_cast<std::size_t>(gridId)] : -1;
        const int maxCost = (m_fast && static_cast<std::size_t>(gridId) < m_fast->gridMaxFiniteCost.size())
            ? m_fast->gridMaxFiniteCost[static_cast<std::size_t>(gridId)] : -1;
        return buildReversePathDistancesOnGrid(
            m_local.grids[static_cast<std::size_t>(gridId)], targets, minRange, maxRange, minStep, maxCost);
    }

    int UnifiedTeamEvaluator::cachedSetPathDistance(const std::map<int, std::vector<std::int32_t>> & table,
                              std::span<const TilePoint> fallbackTargets, int ki, TilePoint dest) const
    {
        if (ki >= 0 && ki < static_cast<int>(m_local.units.size()) &&
            m_local.width > 0 && m_local.height > 0 &&
            dest.x >= 0 && dest.x < m_local.width && dest.y >= 0 && dest.y < m_local.height)
        {
            const int gridId = pawnTravelGrid(m_local.units[static_cast<std::size_t>(ki)]);
            if (const auto it = table.find(gridId); it != table.end())
            {
                const std::size_t idx = static_cast<std::size_t>(dest.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(dest.x);
                if (idx < it->second.size() && it->second[idx] < std::numeric_limits<std::int32_t>::max())
                    return it->second[idx];
            }
        }
        (void)fallbackTargets;
        return UNIFIED_UNREACHABLE_COST;
    }

    bool UnifiedTeamEvaluator::canUnitReachAttack(int ki, TilePoint from, TilePoint target, int moveBudget,
                            int minRange, int maxRange) const
    {
        const int effMin = std::max(1, minRange);
        const int effMax = std::max(effMin, maxRange);
        const int manh = manhattanDistance(from, target);
        if (manh >= effMin && manh <= effMax) return true;
        if (moveBudget <= 0) return false;
        const int gridId = (ki >= 0 && ki < static_cast<int>(m_local.units.size()))
            ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(ki)]) : -1;
        const int effGrid = (gridId >= 0 && gridId < static_cast<int>(m_local.grids.size()))
            ? gridId : (!m_local.grids.empty() ? 0 : -1);
        if (effGrid < 0 || m_local.width <= 0 || m_local.height <= 0 ||
            from.x < 0 || from.x >= m_local.width || from.y < 0 || from.y >= m_local.height ||
            target.x < 0 || target.x >= m_local.width || target.y < 0 || target.y >= m_local.height)
            return false;
        const int minStep = gridMinStepCost(effGrid);
        if (minStep >= 1)
        {
            const int ringDelta = manh < effMin ? (effMin - manh) : (manh - effMax);
            if (ringDelta * minStep > moveBudget)
                return false;
        }
        const auto * dist = reverseRingDistField(effGrid, target, effMin, effMax);
        const std::size_t idx = static_cast<std::size_t>(from.y) * static_cast<std::size_t>(m_local.width) +
            static_cast<std::size_t>(from.x);
        return dist != nullptr && idx < dist->size() && (*dist)[idx] <= moveBudget;
    }

    void UnifiedTeamEvaluator::computeBreakableProfiles()
    {
        m_breakableProfiles.clear();
        m_valuableBreakables.clear();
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
        std::vector<CapperCap> cappers;
        struct AttackerCap
        {
            int ki{NO_UNIT};
            int gridId{-1};
            TilePoint origin{INVALID_TILE};
            int move{1};
            int minR{1};
            int maxR{1};
            ProductionUnitTemplate tmpl{};
            double hp{static_cast<double>(UNIT_HP_STEPS)};
        };
        std::vector<AttackerCap> attackers;
        const bool hasWeaponModel = static_cast<bool>(m_local.weapon || m_local.weaponSlots);
        for (int ki = 0; ki < static_cast<int>(m_local.units.size()); ++ki)
        {
            const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
            if (!pawn.present || pawn.enemy || pawn.tile == INVALID_TILE) continue;
            const int gridId = pawnTravelGrid(pawn);
            if (gridId < 0 || gridId >= static_cast<int>(m_local.grids.size())) continue;
            const int move = std::max(1, pawn.movement);
            if (pawn.capper)
            {
                const int capRate = ki < static_cast<int>(m_knowledge.units().size())
                    ? std::max(1, m_knowledge.units()[static_cast<std::size_t>(ki)].captureRate)
                    : UNIT_HP_STEPS;
                cappers.push_back({gridId, pawn.tile, move, std::max(0, (capPts + capRate - 1) / capRate - 1)});
            }
            else if (hasWeaponModel)
            {
                const auto [minR, maxR] = unitAttackRange(ki);
                const double hp = pawn.realHp >= 0.0 ? pawn.realHp
                    : (ki < static_cast<int>(m_knowledge.units().size())
                           ? static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(ki)].hpRounded)
                           : static_cast<double>(UNIT_HP_STEPS));
                if (hp <= 0.0) continue;
                ProductionUnitTemplate tmpl;
                tmpl.cost = pawn.replacementCost;
                tmpl.canMoveAndFire = minR <= 1;
                tmpl.minRange = minR;
                tmpl.maxRange = maxR;
                attackers.push_back({ki, gridId, pawn.tile, move, minR, maxR, tmpl, hp});
            }
        }

        struct UnownedPropInfo
        {
            TilePoint tile{INVALID_TILE};
            PropertyIncome income{};
            OwnerSign ownerBefore{OwnerSign::Neutral};
        };
        std::vector<UnownedPropInfo> propInfos;
        for (const auto & prop : m_properties)
        {
            const Relation rel = m_knowledge.relation(prop.ownerId);
            const bool isEnemyProp = prop.ownerId != NO_OWNER &&
                (m_knowledge.observerId() == NO_OWNER ? true : rel == Relation::Enemy);
            if (!prop.capturable || (prop.ownerId != NO_OWNER && !isEnemyProp))
                continue;
            PropertyIncome inc = captureIncome(prop);
            OwnerSign ownerBefore = prop.ownerId == NO_OWNER ? OwnerSign::Neutral : OwnerSign::Enemy;
            if (const int colSlot = m_stockField.columnSlotAt({prop.x, prop.y}); colSlot != NO_STOCK_COLUMN)
            {
                const auto col = mirroredColumn(m_stockField.enemyColumn(colSlot));
                inc = col.income;
                ownerBefore = col.ownerBefore;
            }
            propInfos.push_back({{prop.x, prop.y}, inc, ownerBefore});
        }
        if (m_properties.empty())
        {
            for (const TilePoint p : m_unownedProperties)
                propInfos.push_back({p, PropertyIncome{}, OwnerSign::Neutral});
        }

        std::map<int, int> maxDmgByTarget;
        for (const auto & member : m_problem.actors())
        {
            for (const auto & cand : member.candidates)
            {
                if (!cand.plannable || !isTerrainTargetId(cand.targetUnitId)) continue;
                if (const auto * comp = singleComponentOf(cand.source.bundle);
                    comp != nullptr && comp->kind == ComponentKind::Fire)
                {
                    auto & best = maxDmgByTarget[cand.targetUnitId];
                    best = std::max(best, comp->fire.damageSteps);
                }
            }
        }

        for (const auto & bt : m_local.breakableTerrains)
        {
            pumpUiEventsIfDue();
            const int targetId = encodeTerrainTargetId(bt.tile);
            BreakableProfile prof;
            prof.targetId = targetId;
            prof.tile = bt.tile;
            prof.initialHpSteps = std::max<std::int32_t>(1, bt.hpSteps);
            int maxSingle = maxDmgByTarget.contains(targetId) ? maxDmgByTarget[targetId] : 0;
            if (maxSingle <= 0 && m_local.envWeapon)
            {
                for (const auto & att : attackers)
                {
                    const double raw = m_local.envWeapon(att.ki, bt.tile);
                    if (raw > 0.0)
                        maxSingle = std::max(maxSingle, damageStepsFrom(static_cast<double>(prof.initialHpSteps), raw));
                }
            }
            prof.maxSingleTurnSteps = std::max(1, maxSingle);
            prof.surplusByBreachDelay.assign(static_cast<std::size_t>(horizon + 2), 0);

            std::map<int, MobilityCostGrid> openGrids;
            const auto getOpenGrid = [&](int gridId) -> const MobilityCostGrid & {
                auto [it, ins] = openGrids.try_emplace(gridId);
                if (ins)
                {
                    it->second = m_local.grids[static_cast<std::size_t>(gridId)];
                    for (const TilePoint o : bt.openedTiles)
                        if (it->second.onGrid(o.x, o.y))
                            it->second.setTileCost(o.x, o.y, 1);
                }
                return it->second;
            };

            for (const auto & pInfo : propInfos)
            {
                int closedBestTurns = horizon + 1;
                int openBestTurns = horizon + 1;
                std::map<int, const std::vector<std::int32_t> *> closedCache;
                std::map<int, std::vector<std::int32_t>> closedFallback;
                std::map<int, std::vector<std::int32_t>> openCache;
                const bool pOnGrid = pInfo.tile.x >= 0 && pInfo.tile.x < m_local.width &&
                    pInfo.tile.y >= 0 && pInfo.tile.y < m_local.height;
                for (const auto & cap : cappers)
                {
                    const std::vector<std::int32_t> * cFieldPtr = nullptr;
                    if (const auto cit = closedCache.find(cap.gridId); cit != closedCache.end())
                    {
                        cFieldPtr = cit->second;
                    }
                    else if (pOnGrid)
                    {
                        cFieldPtr = reverseTileDistField(cap.gridId, pInfo.tile, false);
                        closedCache.emplace(cap.gridId, cFieldPtr);
                    }
                    else
                    {
                        auto & cf = closedFallback[cap.gridId];
                        cf = buildReversePathDistances(cap.gridId, std::span<const TilePoint>(&pInfo.tile, 1), 0, 0);
                        cFieldPtr = &cf;
                        closedCache.emplace(cap.gridId, cFieldPtr);
                    }
                    const int cd = cFieldPtr != nullptr ? distAt(*cFieldPtr, cap.origin)
                        : std::numeric_limits<std::int32_t>::max();
                    if (cd < std::numeric_limits<std::int32_t>::max())
                        closedBestTurns = std::min(closedBestTurns, (cd + cap.move - 1) / cap.move + cap.capTurns);

                    auto & oField = openCache[cap.gridId];
                    if (oField.empty())
                    {
                        const int origMin = gridMinStepCost(cap.gridId);
                        const int origMax = (m_fast && static_cast<std::size_t>(cap.gridId) < m_fast->gridMaxFiniteCost.size())
                            ? m_fast->gridMaxFiniteCost[static_cast<std::size_t>(cap.gridId)] : -1;
                        oField = buildReversePathDistancesOnGrid(
                            getOpenGrid(cap.gridId), std::span<const TilePoint>(&pInfo.tile, 1), 0, 0,
                            origMin >= 1 ? 1 : -1, origMax >= 1 ? std::max(1, origMax) : -1);
                    }
                    const int od = distAt(oField, cap.origin);
                    if (od < std::numeric_limits<std::int32_t>::max())
                        openBestTurns = std::min(openBestTurns, (od + cap.move - 1) / cap.move + cap.capTurns);
                }
                if (openBestTurns < closedBestTurns)
                {
                    const MilliFunds closedGain = closedBestTurns < horizon
                        ? incomeSwing(pInfo.income, horizon - closedBestTurns, pInfo.ownerBefore, OwnerSign::Ours)
                        : 0;
                    for (int d = 0; d <= horizon; ++d)
                    {
                        const int turnsAtD = d + openBestTurns;
                        if (turnsAtD < closedBestTurns && turnsAtD < horizon)
                        {
                            const MilliFunds openGain = incomeSwing(
                                pInfo.income, horizon - turnsAtD, pInfo.ownerBefore, OwnerSign::Ours);
                            if (openGain > closedGain)
                                RelativeStockDetail::checkedAdd(
                                    prof.surplusByBreachDelay[static_cast<std::size_t>(d)], openGain - closedGain);
                        }
                    }
                }
            }

            for (const auto & [eKi, eTile] : m_enemyUnits)
            {
                const auto & ep = m_local.units[static_cast<std::size_t>(eKi)];
                if (ep.replacementCost <= 0) continue;
                const double eHp = ep.realHp >= 0.0 ? ep.realHp
                    : (eKi < static_cast<int>(m_knowledge.units().size())
                           ? static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(eKi)].hpRounded)
                           : static_cast<double>(UNIT_HP_STEPS));
                const MilliFunds liveCap = static_cast<MilliFunds>(
                    std::llround((static_cast<double>(ep.replacementCost) * eHp) / UNIFIED_PROD_FULL_HP));
                if (liveCap <= 0) continue;
                const auto [eMinR, eMaxR] = unitAttackRange(eKi);
                ProductionEnemyUnit eu;
                eu.replacementCost = ep.replacementCost;
                eu.hp = eHp;
                eu.canMoveAndFire = eMinR <= 1;
                eu.minRange = eMinR;
                eu.maxRange = eMaxR;

                int closedEnemyTurns = horizon + 1;
                struct OpenAttackerTrade
                {
                    int openTurns{0};
                    MilliFunds netTrade{0};
                };
                std::vector<OpenAttackerTrade> unlockedTrades;
                std::map<std::tuple<int, int, int>, std::vector<std::int32_t>> openFieldCache;
                const bool eOnGrid = eTile.x >= 0 && eTile.x < m_local.width &&
                    eTile.y >= 0 && eTile.y < m_local.height;
                for (const auto & att : attackers)
                {
                    const double baseDmg = maxWeaponBaseDamage(att.ki, eKi, att.minR);
                    if (baseDmg <= 0.0) continue;
                    const double scaledDmg = baseDmg * (att.hp / UNIFIED_PROD_FULL_HP);
                    const double retDmg = (att.tmpl.canMoveAndFire && eu.canMoveAndFire)
                        ? std::max(0.0, maxWeaponBaseDamage(eKi, att.ki, 1))
                        : 0.0;
                    const MilliFunds netTrade = static_cast<MilliFunds>(std::llround(
                        UnifiedProductionModel::firstStrikeNetTrade(att.tmpl, eu, scaledDmg, retDmg)));
                    if (netTrade <= 0) continue;
                    int cd = std::numeric_limits<std::int32_t>::max();
                    if (eOnGrid)
                    {
                        const auto * closedFieldPtr = reverseRingDistField(att.gridId, eTile, att.minR, att.maxR);
                        if (closedFieldPtr != nullptr)
                            cd = distAt(*closedFieldPtr, att.origin);
                    }
                    else
                    {
                        const auto closedField = buildReversePathDistances(
                            att.gridId, std::span<const TilePoint>(&eTile, 1), att.minR, att.maxR);
                        cd = distAt(closedField, att.origin);
                    }
                    if (cd < std::numeric_limits<std::int32_t>::max())
                        closedEnemyTurns = std::min(closedEnemyTurns, (cd + att.move - 1) / att.move);
                    const auto openKey = std::tuple{att.gridId, att.minR, att.maxR};
                    auto & openField = openFieldCache[openKey];
                    if (openField.empty())
                    {
                        const int origMin = gridMinStepCost(att.gridId);
                        const int origMax = (m_fast && static_cast<std::size_t>(att.gridId) < m_fast->gridMaxFiniteCost.size())
                            ? m_fast->gridMaxFiniteCost[static_cast<std::size_t>(att.gridId)] : -1;
                        openField = buildReversePathDistancesOnGrid(
                            getOpenGrid(att.gridId), std::span<const TilePoint>(&eTile, 1), att.minR, att.maxR,
                            origMin >= 1 ? 1 : -1, origMax >= 1 ? std::max(1, origMax) : -1);
                    }
                    const int od = distAt(openField, att.origin);
                    if (od < std::numeric_limits<std::int32_t>::max())
                        unlockedTrades.push_back({(od + att.move - 1) / att.move, netTrade});
                }
                if (!unlockedTrades.empty())
                {
                    for (int d = 0; d <= horizon; ++d)
                    {
                        MilliFunds tradeSum = 0;
                        for (const auto & t : unlockedTrades)
                        {
                            const int arrival = d + t.openTurns;
                            if (arrival < closedEnemyTurns && arrival < horizon)
                                RelativeStockDetail::checkedAdd(tradeSum, t.netTrade);
                        }
                        if (tradeSum > 0)
                            RelativeStockDetail::checkedAdd(
                                prof.surplusByBreachDelay[static_cast<std::size_t>(d)], std::min(liveCap, tradeSum));
                    }
                }
            }

            if (bt.directWeaponStake > 0)
            {
                for (int d = 0; d < horizon; ++d)
                {
                    const MilliFunds timedWeaponStake =
                        (bt.directWeaponStake * (horizon - d)) / std::max(1, horizon);
                    RelativeStockDetail::checkedAdd(
                        prof.surplusByBreachDelay[static_cast<std::size_t>(d)], timedWeaponStake);
                }
            }
            if (!prof.surplusByBreachDelay.empty() && prof.surplusByBreachDelay.front() > 0 && bt.hpSteps > 0)
                m_valuableBreakables.push_back(bt.tile);
            if (bt.hpSteps > 0)
                m_breakableProfiles.emplace(targetId, std::move(prof));
        }
    }

    MilliFunds UnifiedTeamEvaluator::computeBreakableTerrainValue(const ReplyPassEvaluation & eval) const
    {
        if (m_breakableProfiles.empty() && m_local.breakableTerrains.empty())
            return 0;
        const bool anyActiveHazard = m_fast
            ? m_fast->hasActiveBreakableHazard
            : std::ranges::any_of(m_local.breakableTerrains, [](const BreakableTerrainTile & bt) {
                return bt.hazardActiveE0 && bt.hazardDamageSteps > 0 && !bt.hazardTiles.empty();
            });
        std::vector<std::pair<int, std::int32_t>> dealtByTarget;
        for (const auto & actor : eval.actors)
        {
            if (!isTerrainTargetId(actor.ownShot.target)) continue;
            const std::int32_t dealt = std::max<std::int32_t>(
                0, ceilHpSteps(actor.ownShot.targetBefore) - ceilHpSteps(actor.ownShot.targetAfter));
            if (dealt > 0)
            {
                bool found = false;
                for (auto & entry : dealtByTarget)
                {
                    if (entry.first == actor.ownShot.target)
                    {
                        entry.second += dealt;
                        found = true;
                        break;
                    }
                }
                if (!found)
                    dealtByTarget.emplace_back(actor.ownShot.target, dealt);
            }
        }
        if (dealtByTarget.empty() && !anyActiveHazard)
            return 0;
        const int horizon = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        MilliFunds total = 0;
        for (const auto & [targetId, dealt] : dealtByTarget)
        {
            const auto it = m_breakableProfiles.find(targetId);
            if (it == m_breakableProfiles.end() || it->second.surplusByBreachDelay.empty() ||
                it->second.surplusByBreachDelay.front() <= 0)
                continue;
            const auto & prof = it->second;
            const auto sampleSurplus = [&](std::int32_t steps) -> MilliFunds {
                if (steps <= 0)
                    return prof.surplusByBreachDelay.front();
                const double exactDelay = std::min(
                    static_cast<double>(horizon + 1),
                    static_cast<double>(steps) / static_cast<double>(prof.maxSingleTurnSteps));
                const int lo = static_cast<int>(std::floor(exactDelay));
                const int hi = std::min(horizon + 1, lo + 1);
                const double frac = exactDelay - static_cast<double>(lo);
                const double sLo = static_cast<double>(prof.surplusByBreachDelay[static_cast<std::size_t>(lo)]);
                const double sHi = static_cast<double>(prof.surplusByBreachDelay[static_cast<std::size_t>(hi)]);
                return static_cast<MilliFunds>(std::llround(sLo + (sHi - sLo) * frac));
            };
            const int remSteps = std::max(0, prof.initialHpSteps - dealt);
            const MilliFunds gain = sampleSurplus(remSteps) - sampleSurplus(prof.initialHpSteps);
            if (gain > 0)
                RelativeStockDetail::checkedAdd(total, gain);
        }
        // Price E0 weapon-building danger zones (Black Cannons, Mini Cannons, Lasers, Death Rays, Volcanoes) unless destroyed in F0.
        if (anyActiveHazard)
        {
            const bool hasHazardGrid = m_fast && !m_fast->hazardCellAny.empty() && m_local.width > 0 && m_local.height > 0;
            const auto tileInAnyHazard = [&](TilePoint dst) -> bool {
                if (!hasHazardGrid)
                    return true;
                if (dst.x < 0 || dst.x >= m_local.width || dst.y < 0 || dst.y >= m_local.height)
                    return false;
                return m_fast->hazardCellAny[static_cast<std::size_t>(dst.y) * static_cast<std::size_t>(m_local.width) +
                                             static_cast<std::size_t>(dst.x)] != 0;
            };
            const bool hasSnap = m_fast && m_fast->evalSnap.activeEval == &eval;
            const std::uint32_t snapGen = hasSnap ? m_fast->evalSnap.gen : 0;
            std::vector<std::tuple<TilePoint, MilliFunds, std::int32_t>> survivingFriendlies;
            survivingFriendlies.reserve(eval.actors.size());
            std::vector<std::uint8_t> seenActor(m_local.units.size(), 0);
            for (const auto & actor : eval.actors)
            {
                const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const int ki = member.knowledgeUnitIndex;
                if (ki >= 0 && ki < static_cast<int>(seenActor.size()))
                    seenActor[static_cast<std::size_t>(ki)] = 1;
                if (actor.stepsAfterReply <= 0) continue;
                const TilePoint dst = member.candidates[static_cast<std::size_t>(actor.candidateIndex)].destination;
                if (!tileInAnyHazard(dst)) continue;
                const MilliFunds cost = ki >= 0 && ki < static_cast<int>(m_local.units.size())
                    ? m_local.units[static_cast<std::size_t>(ki)].replacementCost : 0;
                if (cost > 0)
                    survivingFriendlies.emplace_back(dst, cost, actor.stepsAfterReply);
            }
            for (int ki = 0; ki < static_cast<int>(m_local.units.size()); ++ki)
            {
                if (seenActor[static_cast<std::size_t>(ki)] != 0) continue;
                const auto & p = m_local.units[static_cast<std::size_t>(ki)];
                if (!p.present || p.enemy || p.replacementCost <= 0 || p.tile == INVALID_TILE) continue;
                if (!tileInAnyHazard(p.tile)) continue;
                int steps = ki < static_cast<int>(m_knowledge.units().size())
                    ? m_knowledge.units()[static_cast<std::size_t>(ki)].hpRounded : UNIT_HP_STEPS;
                if (hasSnap)
                {
                    if (m_fast->evalSnap.realAfterReplyGen[static_cast<std::size_t>(ki)] == snapGen)
                        steps = ceilHpSteps(m_fast->evalSnap.realAfterReplyVal[static_cast<std::size_t>(ki)]);
                }
                else if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                {
                    steps = ceilHpSteps(it->second);
                }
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
                        bool destroyed = false;
                        for (const auto & entry : dealtByTarget)
                        {
                            if (entry.first == tid && entry.second >= bt.hpSteps)
                            {
                                destroyed = true;
                                break;
                            }
                        }
                        if (destroyed)
                            continue;
                    }
                    MilliFunds singleWorst = 0;
                    MilliFunds aoeSum = 0;
                    for (const auto & [dst, cost, steps] : survivingFriendlies)
                    {
                        if (std::ranges::find(bt.hazardTiles, dst) == bt.hazardTiles.end())
                            continue;
                        // Black Cannons/Lasers reduce unit HP down to 1 HP minimum (non-lethal engine cap).
                        const std::int32_t dealtSteps = std::min(bt.hazardDamageSteps, std::max<std::int32_t>(0, steps - 1));
                        const MilliFunds dmgVal = dealtSteps > 0 ? bookDamage(cost, dealtSteps) : 0;
                        if (bt.hazardSingleTarget)
                            singleWorst = std::max(singleWorst, dmgVal);
                        else
                            RelativeStockDetail::checkedAdd(aoeSum, dmgVal);
                    }
                    const MilliFunds hazardLoss = bt.hazardSingleTarget ? singleWorst : aoeSum;
                    if (hazardLoss > 0)
                        RelativeStockDetail::checkedSubtract(total, hazardLoss);
                }
            }
        }
        return total;
    }

    void UnifiedTeamEvaluator::buildPathDistances()
    {
        if (m_local.width <= 0 || m_local.height <= 0)
            return;

        const auto attackPathDistFromOrigin = [&](int gridId, TilePoint origin, TilePoint target, int minR, int maxR) -> int {
            if (origin == INVALID_TILE || gridId < 0 || gridId >= static_cast<int>(m_local.grids.size()) ||
                origin.x < 0 || origin.x >= m_local.width || origin.y < 0 || origin.y >= m_local.height)
                return std::numeric_limits<std::int32_t>::max();
            const std::size_t idx = static_cast<std::size_t>(origin.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(origin.x);
            const int effMin = minR > 1 ? minR : 1;
            const int effMax = minR > 1 ? maxR : 1;
            const auto * dist = reverseRingDistField(gridId, target, effMin, effMax);
            return (dist != nullptr && idx < dist->size()) ? (*dist)[idx] : std::numeric_limits<std::int32_t>::max();
        };

        const auto buildOpenPropGrid = [&](int gridId) {
            MobilityCostGrid openGrid = m_local.grids[static_cast<std::size_t>(gridId)];
            for (const auto & bt : m_local.breakableTerrains)
            {
                if (breakableTerrainStake(encodeTerrainTargetId(bt.tile)) <= 0) continue;
                for (const TilePoint o : bt.openedTiles)
                    if (openGrid.onGrid(o.x, o.y))
                        openGrid.setTileCost(o.x, o.y, 1);
            }
            return openGrid;
        };

        // Assign combat units to uncovered favorable enemy fronts using conserved action-economy coverage.
        struct FriendlyCombatRouter
        {
            int ki{NO_UNIT};
            int gridId{-1};
            int minR{1};
            int maxR{1};
            int move{1};
            double hp{static_cast<double>(UNIT_HP_STEPS)};
            MilliFunds cost{0};
            TilePoint origin{INVALID_TILE};
            std::vector<std::size_t> favorableEnemyIndices;
            std::vector<std::size_t> damageableEnemyIndices;
            std::vector<double> netTradeVsEnemy;
            int minFavDist{std::numeric_limits<int>::max()};
        };
        std::vector<FriendlyCombatRouter> combatRouters;
        const bool hasWeaponModel = static_cast<bool>(m_local.weapon || m_local.weaponSlots);

        m_repairPathDistByKi.assign(m_unitCount, nullptr);
        m_repairSiteMaskByKi.assign(m_unitCount, nullptr);
        for (int ki = 0; ki < static_cast<int>(m_local.units.size()); ++ki)
        {
            const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
            if (!pawn.present || pawn.enemy) continue;
            const int gridId = pawnTravelGrid(pawn);
            if (gridId < 0 || gridId >= static_cast<int>(m_local.grids.size())) continue;
            if (!m_friendlyFactories.empty() && !m_factoryPathDistByGrid.contains(gridId))
                m_factoryPathDistByGrid.emplace(gridId, buildReversePathDistances(gridId, m_friendlyFactories));
            if (!m_friendlyRepairSites.empty())
            {
                if (!m_repairPathDistByGrid.contains(gridId))
                    m_repairPathDistByGrid.emplace(gridId, buildReversePathDistances(gridId, m_friendlyRepairSites));
                std::vector<std::uint8_t> allowed(m_friendlyRepairSites.size(), 0);
                bool anyAllowed = false;
                for (std::size_t si = 0; si < m_friendlyRepairSites.size(); ++si)
                {
                    if (!m_local.canRepairOnTerrain || m_local.canRepairOnTerrain(ki, m_friendlyRepairSites[si]))
                    {
                        allowed[si] = 1;
                        anyAllowed = true;
                    }
                }
                if (anyAllowed)
                {
                    const auto maskIt = m_repairCellMaskCache.find(allowed);
                    const std::vector<std::uint8_t> * maskPtr = nullptr;
                    if (maskIt != m_repairCellMaskCache.end())
                    {
                        maskPtr = &maskIt->second;
                    }
                    else
                    {
                        std::vector<std::uint8_t> cellMask(m_cellCount, 0);
                        for (std::size_t si = 0; si < m_friendlyRepairSites.size(); ++si)
                        {
                            if (allowed[si] == 0) continue;
                            const TilePoint s = m_friendlyRepairSites[si];
                            if (s.x >= 0 && s.x < m_local.width && s.y >= 0 && s.y < m_local.height)
                                cellMask[static_cast<std::size_t>(s.y) * static_cast<std::size_t>(m_local.width) +
                                         static_cast<std::size_t>(s.x)] = 1;
                        }
                        maskPtr = &m_repairCellMaskCache.emplace(allowed, std::move(cellMask)).first->second;
                    }
                    m_repairSiteMaskByKi[static_cast<std::size_t>(ki)] = maskPtr;

                    const auto distKey = std::pair{gridId, allowed};
                    auto distIt = m_repairDistCache.find(distKey);
                    if (distIt == m_repairDistCache.end())
                    {
                        std::vector<TilePoint> allowedSites;
                        allowedSites.reserve(m_friendlyRepairSites.size());
                        for (std::size_t si = 0; si < m_friendlyRepairSites.size(); ++si)
                            if (allowed[si] != 0) allowedSites.push_back(m_friendlyRepairSites[si]);
                        distIt = m_repairDistCache.emplace(
                            std::move(distKey), buildReversePathDistances(gridId, allowedSites)).first;
                    }
                    m_repairPathDistByKi[static_cast<std::size_t>(ki)] = &distIt->second;
                }
            }
            if (!m_unownedProperties.empty() && !m_unownedPropPathDistByGrid.contains(gridId))
            {
                m_unownedPropPathDistByGrid.emplace(gridId, buildReversePathDistances(gridId, m_unownedProperties));
                if (!m_valuableBreakables.empty())
                    m_openPropPathDistByGrid.emplace(
                        gridId, buildReversePathDistancesOnGrid(buildOpenPropGrid(gridId), m_unownedProperties));
            }
            if (!m_unownedFactories.empty() && !m_unownedFactoryPathDistByGrid.contains(gridId))
                m_unownedFactoryPathDistByGrid.emplace(gridId, buildReversePathDistances(gridId, m_unownedFactories));
            if (!m_enemyOwnedProperties.empty() && !m_enemyPropPathDistByGrid.contains(gridId))
                m_enemyPropPathDistByGrid.emplace(gridId, buildReversePathDistances(gridId, m_enemyOwnedProperties));

            const bool unitHasWeapons = ki < static_cast<int>(m_knowledge.units().size())
                ? m_knowledge.units()[static_cast<std::size_t>(ki)].hasWeapons
                : hasWeaponModel;
            if (!unitHasWeapons && !pawn.capper && (pawn.supportsUnits || pawn.transportCapacity))
            {
                constexpr int UNIFIED_RESUPPLY_TARGET_TAG_BASE = -1000;
                constexpr int UNIFIED_SUPPORT_ESCORT_TAG_BASE = -1500;
                constexpr int UNIFIED_SUPPORT_PROP_TAG_BASE = -2000;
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
                        if (fKi == ki) continue;
                        const auto & ally = m_local.units[static_cast<std::size_t>(fKi)];
                        if (!ally.present || ally.enemy || ally.tile == INVALID_TILE) continue;
                        if (ally.hasNativeWeapon && ally.ammoByWeapon[0] == 0)
                        {
                            targetTiles.push_back(ally.tile);
                            targetIds.push_back(UNIFIED_RESUPPLY_TARGET_TAG_BASE - fKi);
                        }
                    }
                    if (targetTiles.empty())
                    {
                        for (int fKi = 0; fKi < static_cast<int>(m_local.units.size()); ++fKi)
                        {
                            if (fKi == ki) continue;
                            const auto & ally = m_local.units[static_cast<std::size_t>(fKi)];
                            if (!ally.present || ally.enemy || ally.tile == INVALID_TILE || ally.ignoresCollision) continue;
                            const bool allyArmed = fKi < static_cast<int>(m_knowledge.units().size())
                                ? m_knowledge.units()[static_cast<std::size_t>(fKi)].hasWeapons
                                : ally.hasNativeWeapon;
                            if (allyArmed && !ally.capper)
                            {
                                targetTiles.push_back(ally.tile);
                                targetIds.push_back(UNIFIED_SUPPORT_ESCORT_TAG_BASE - fKi);
                            }
                        }
                    }
                    if (targetTiles.empty())
                    {
                        for (int fKi = 0; fKi < static_cast<int>(m_local.units.size()); ++fKi)
                        {
                            if (fKi == ki) continue;
                            const auto & ally = m_local.units[static_cast<std::size_t>(fKi)];
                            if (!ally.present || ally.enemy || ally.tile == INVALID_TILE) continue;
                            targetTiles.push_back(ally.tile);
                            targetIds.push_back(UNIFIED_SUPPORT_ESCORT_TAG_BASE - fKi);
                        }
                    }
                }
                if (targetTiles.empty())
                {
                    supMinR = 0;
                    supMaxR = 0;
                    if (!m_unownedProperties.empty())
                    {
                        targetTiles = m_unownedProperties;
                        targetIds.push_back(UNIFIED_SUPPORT_PROP_TAG_BASE - gridId);
                    }
                    else if (!m_enemyOwnedProperties.empty())
                    {
                        targetTiles = m_enemyOwnedProperties;
                        targetIds.push_back(UNIFIED_SUPPORT_PROP_TAG_BASE - gridId);
                    }
                }
                if (!targetTiles.empty())
                {
                    const auto profKey = std::tuple{gridId, supMinR, supMaxR, targetIds};
                    auto [it, inserted] = m_enemyPathDistByTargetSet.emplace(profKey, std::vector<std::int32_t>{});
                    if (inserted)
                        it->second = buildReversePathDistances(gridId, targetTiles, supMinR, supMaxR);
                    m_enemyPathDistByKi.emplace(ki, &it->second);
                }
                continue;
            }

            if (m_enemyPositions.empty() && m_valuableBreakables.empty()) continue;
            const auto [minR, maxR] = unitAttackRange(ki);
            if (!hasWeaponModel || pawn.capper)
            {
                std::vector<TilePoint> targetTiles;
                std::vector<int> targetIds;
                if (hasWeaponModel)
                {
                    for (const auto & [eKi, eTile] : m_enemyUnits)
                    {
                        if (maxWeaponBaseDamage(ki, eKi, minR) > 0.0)
                        {
                            targetTiles.push_back(eTile);
                            targetIds.push_back(eKi);
                        }
                    }
                }
                const std::span<const TilePoint> effectiveTargets = targetTiles.empty()
                    ? std::span<const TilePoint>(m_enemyPositions)
                    : std::span<const TilePoint>(targetTiles);
                if (!targetTiles.empty())
                    m_targetableEnemiesByKi.emplace(ki, std::move(targetTiles));
                if (!effectiveTargets.empty())
                {
                    const auto profKey = std::tuple{gridId, minR, maxR, targetIds};
                    auto [it, inserted] = m_enemyPathDistByTargetSet.emplace(profKey, std::vector<std::int32_t>{});
                    if (inserted)
                        it->second = buildReversePathDistances(gridId, effectiveTargets, minR, maxR);
                    m_enemyPathDistByKi.emplace(ki, &it->second);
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
                       : static_cast<double>(UNIT_HP_STEPS));
            router.cost = pawn.replacementCost;
            router.origin = pawn.tile;
            router.netTradeVsEnemy.assign(m_enemyUnits.size(), 0.0);

            std::vector<TilePoint> allDamageableTiles;
            ProductionUnitTemplate fTmpl;
            fTmpl.cost = router.cost;
            fTmpl.canMoveAndFire = unitCanMoveAndFire(ki);
            fTmpl.canCounterOnRangeAttacks = unitCanCounterOnRangeAttacks(ki);
            fTmpl.minRange = minR;
            fTmpl.maxRange = maxR;

            for (std::size_t ei = 0; ei < m_enemyUnits.size(); ++ei)
            {
                const auto [eKi, eTile] = m_enemyUnits[ei];
                const double baseDmg = maxWeaponBaseDamage(ki, eKi, minR);
                if (baseDmg <= 0.0) continue;
                allDamageableTiles.push_back(eTile);
                router.damageableEnemyIndices.push_back(ei);
                const auto & ep = m_local.units[static_cast<std::size_t>(eKi)];
                const auto [eMinR, eMaxR] = unitAttackRange(eKi);
                ProductionEnemyUnit eu;
                eu.replacementCost = ep.replacementCost;
                eu.hp = ep.realHp >= 0.0 ? ep.realHp
                    : (eKi < static_cast<int>(m_knowledge.units().size())
                           ? static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(eKi)].hpRounded)
                           : static_cast<double>(UNIT_HP_STEPS));
                eu.canMoveAndFire = unitCanMoveAndFire(eKi);
                eu.canCounterOnRangeAttacks = unitCanCounterOnRangeAttacks(eKi);
                eu.minRange = eMinR;
                eu.maxRange = eMaxR;
                const double scaledDmg = baseDmg * (router.hp / UNIFIED_PROD_FULL_HP);
                const double retDmg = unitCanCounterAtDistance(eKi, minR)
                    ? std::max(0.0, maxWeaponBaseDamage(eKi, ki, minR))
                    : 0.0;
                const double netTrade = UnifiedProductionModel::firstStrikeNetTrade(fTmpl, eu, scaledDmg, retDmg);
                router.netTradeVsEnemy[ei] = netTrade;
                const double eStrike = std::max(0.0, maxWeaponBaseDamage(eKi, ki, eMinR));
                const double fCounter = unitCanCounterAtDistance(ki, eMinR)
                    ? std::max(0.0, maxWeaponBaseDamage(ki, eKi, eMinR))
                    : 0.0;
                const double threat = UnifiedProductionModel::enemyFirstStrikeNetThreat(fTmpl, eu, eStrike, fCounter);
                if (netTrade > 0.0 && (netTrade >= threat || !fTmpl.canMoveAndFire || minR > 1))
                {
                    router.favorableEnemyIndices.push_back(ei);
                    if (router.origin != INVALID_TILE)
                    {
                        const int pd = attackPathDistFromOrigin(
                            router.gridId, router.origin, eTile, router.minR, router.maxR);
                        router.minFavDist = std::min(router.minFavDist, pd);
                    }
                }
            }
            for (const TilePoint btTile : m_valuableBreakables)
            {
                if (!m_local.envWeapon || m_local.envWeapon(ki, btTile) > 0.0)
                    allDamageableTiles.push_back(btTile);
            }
            if (!allDamageableTiles.empty())
                m_targetableEnemiesByKi.emplace(ki, std::move(allDamageableTiles));
            combatRouters.push_back(std::move(router));
        }

        // Route specialized units first (fewest favorable targets), then nearest favorable target.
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
        m_enemyClusterOverwhelmed.assign(m_enemyUnits.size(), 0);
        m_unitOriginConceded.assign(m_local.units.size(), 0);
        if (!m_enemyUnits.empty())
        {
            const std::size_t nE = m_enemyUnits.size();
            std::vector<int> eComp(nE, -1);
            int numEComps = 0;
            std::vector<std::size_t> bfsQ;
            bfsQ.reserve(nE);
            for (std::size_t i = 0; i < nE; ++i)
            {
                if (eComp[i] >= 0)
                    continue;
                const int cid = numEComps++;
                eComp[i] = cid;
                bfsQ.clear();
                bfsQ.push_back(i);
                for (std::size_t qh = 0; qh < bfsQ.size(); ++qh)
                {
                    const std::size_t cur = bfsQ[qh];
                    const auto [aKi, aTile] = m_enemyUnits[cur];
                    const auto & pa = m_local.units[static_cast<std::size_t>(aKi)];
                    const auto [aMinR, aMaxR] = unitAttackRange(aKi);
                    (void)aMinR;
                    const int aReach = std::max(1, pa.movement) + std::max(1, aMaxR);
                    for (std::size_t j = 0; j < nE; ++j)
                    {
                        if (eComp[j] >= 0)
                            continue;
                        const auto [bKi, bTile] = m_enemyUnits[j];
                        const auto & pb = m_local.units[static_cast<std::size_t>(bKi)];
                        const auto [bMinR, bMaxR] = unitAttackRange(bKi);
                        (void)bMinR;
                        const int reach = std::max(aReach, std::max(1, pb.movement) + std::max(1, bMaxR));
                        if (manhattanDistance(aTile, bTile) <= reach)
                        {
                            eComp[j] = cid;
                            bfsQ.push_back(j);
                        }
                    }
                }
            }
            std::vector<double> enemyClusterCap(static_cast<std::size_t>(numEComps), 0.0);
            for (std::size_t ei = 0; ei < nE; ++ei)
            {
                const int eKi = m_enemyUnits[ei].first;
                const auto & ep = m_local.units[static_cast<std::size_t>(eKi)];
                if (!ep.hasNativeWeapon || ep.replacementCost <= 0)
                    continue;
                const double eHp = ep.realHp >= 0.0 ? ep.realHp : static_cast<double>(UNIT_HP_STEPS);
                enemyClusterCap[static_cast<std::size_t>(eComp[ei])] +=
                    static_cast<double>(ep.replacementCost) * (eHp / UNIFIED_PROD_FULL_HP);
            }
            std::vector<double> friendlyClusterCap(static_cast<std::size_t>(numEComps), 0.0);
            for (const auto & router : combatRouters)
            {
                if (router.cost <= 0 || router.hp <= 0.0 || router.origin == INVALID_TILE)
                    continue;
                const double fCap = static_cast<double>(router.cost) * (router.hp / UNIFIED_PROD_FULL_HP);
                std::vector<int> bestDistByComp(static_cast<std::size_t>(numEComps), UNIFIED_UNREACHABLE_COST);
                for (const std::size_t ei : router.damageableEnemyIndices)
                {
                    const int cd = attackPathDistFromOrigin(
                        router.gridId, router.origin, m_enemyUnits[ei].second, router.minR, router.maxR);
                    if (cd < bestDistByComp[static_cast<std::size_t>(eComp[ei])])
                        bestDistByComp[static_cast<std::size_t>(eComp[ei])] = cd;
                }
                for (int cid = 0; cid < numEComps; ++cid)
                {
                    const int cd = bestDistByComp[static_cast<std::size_t>(cid)];
                    if (cd >= UNIFIED_UNREACHABLE_COST)
                        continue;
                    const int arriveT = cd == 0 ? 0 : (cd + router.move - 1) / router.move;
                    if (arriveT < horizon)
                    {
                        friendlyClusterCap[static_cast<std::size_t>(cid)] +=
                            fCap * static_cast<double>(horizon - arriveT) / static_cast<double>(horizon);
                    }
                }
            }
            for (std::size_t ei = 0; ei < nE; ++ei)
            {
                const std::size_t cid = static_cast<std::size_t>(eComp[ei]);
                if (enemyClusterCap[cid] > 0.0 && enemyClusterCap[cid] > friendlyClusterCap[cid])
                    m_enemyClusterOverwhelmed[ei] = 1;
            }
            // Symmetric local cluster balance for friendly and enemy units pinned on overrun landmasses.
            for (int uKi = 0; uKi < static_cast<int>(m_local.units.size()); ++uKi)
            {
                const auto & up = m_local.units[static_cast<std::size_t>(uKi)];
                if (!up.present || up.tile == INVALID_TILE)
                    continue;
                const int uGrid = pawnTravelGrid(up);
                if (uGrid < 0 || uGrid >= static_cast<int>(m_local.grids.size()))
                    continue;
                if (!up.enemy)
                {
                    bool seesOverwhelmed = false;
                    bool seesWinnable = false;
                    for (std::size_t ei = 0; ei < nE; ++ei)
                    {
                        const int d = gridTileDistance(uGrid, up.tile, m_enemyUnits[ei].second, true);
                        if (d >= UNIFIED_UNREACHABLE_COST)
                            continue;
                        if (m_enemyClusterOverwhelmed[ei] != 0)
                            seesOverwhelmed = true;
                        else if (enemyClusterCap[static_cast<std::size_t>(eComp[ei])] > 0.0)
                            seesWinnable = true;
                    }
                    if (seesOverwhelmed && !seesWinnable)
                        m_unitOriginConceded[static_cast<std::size_t>(uKi)] = 1;
                }
                else
                {
                    for (std::size_t ei = 0; ei < nE; ++ei)
                    {
                        if (m_enemyUnits[ei].first != uKi)
                            continue;
                        const std::size_t cid = static_cast<std::size_t>(eComp[ei]);
                        if (friendlyClusterCap[cid] > enemyClusterCap[cid] && friendlyClusterCap[cid] > 0.0)
                            m_unitOriginConceded[static_cast<std::size_t>(uKi)] = 1;
                        break;
                    }
                }
            }
        }
        std::vector<double> frontCoverage(m_enemyUnits.size(), 0.0);
        for (const auto & router : combatRouters)
        {
            const auto & pool = !router.favorableEnemyIndices.empty()
                ? router.favorableEnemyIndices : router.damageableEnemyIndices;
            std::vector<std::pair<std::size_t, int>> reachablePool;
            for (const std::size_t ei : pool)
            {
                const int cd = attackPathDistFromOrigin(
                    router.gridId, router.origin, m_enemyUnits[ei].second, router.minR, router.maxR);
                if (cd < std::numeric_limits<std::int32_t>::max())
                    reachablePool.emplace_back(ei, cd);
            }

            std::vector<TilePoint> assignedTiles;
            std::vector<int> assignedIds;
            bool useOpenGrid = false;
            if (!reachablePool.empty())
            {
                const bool hasWinnableInPool = std::ranges::any_of(reachablePool, [&](const auto & pair) {
                    return pair.first < m_enemyClusterOverwhelmed.size() &&
                           m_enemyClusterOverwhelmed[pair.first] == 0;
                });
                std::size_t bestEi = reachablePool.front().first;
                double bestPriority = -std::numeric_limits<double>::infinity();
                const bool hasUncoveredInPool = std::ranges::any_of(reachablePool, [&](const auto & pair) {
                    if (hasWinnableInPool && pair.first < m_enemyClusterOverwhelmed.size() &&
                        m_enemyClusterOverwhelmed[pair.first] != 0)
                        return false;
                    return std::max(0.0, 1.0 - std::max(0.0, frontCoverage[pair.first])) > 0.0;
                });
                for (const auto & [ei, closedDist] : reachablePool)
                {
                    if (hasWinnableInPool && ei < m_enemyClusterOverwhelmed.size() &&
                        m_enemyClusterOverwhelmed[ei] != 0)
                        continue;
                    const auto [eKi, eTile] = m_enemyUnits[ei];
                    const double remaining = hasUncoveredInPool
                        ? std::max(0.0, 1.0 - std::max(0.0, frontCoverage[ei]))
                        : 1.0;
                    if (remaining <= 0.0)
                        continue;
                    const int arriveTurns = (closedDist + router.move - 1) / router.move;
                    const double trade = router.netTradeVsEnemy[ei] > 0.0
                        ? router.netTradeVsEnemy[ei]
                        : static_cast<double>(std::max<MilliFunds>(1, m_local.units[static_cast<std::size_t>(eKi)].replacementCost));
                    const double inHorizonFactor = arriveTurns < horizon
                        ? static_cast<double>(horizon - arriveTurns) / static_cast<double>(horizon)
                        : 0.0;
                    const double prio = inHorizonFactor > 0.0
                        ? (trade * remaining * inHorizonFactor)
                        : -static_cast<double>(closedDist);
                    if (prio > bestPriority)
                    {
                        bestPriority = prio;
                        bestEi = ei;
                    }
                }
                const TilePoint anchorTile = m_enemyUnits[bestEi].second;
                const int clusterReach = router.move + router.maxR;
                std::vector<std::pair<double, TilePoint>> otherFronts;
                otherFronts.reserve(reachablePool.size());
                for (const auto & [ei, closedDist] : reachablePool)
                {
                    const auto [eKi, eTile] = m_enemyUnits[ei];
                    if (ei == bestEi || gridTileDistance(router.gridId, anchorTile, eTile, false) <= clusterReach)
                    {
                        assignedTiles.push_back(eTile);
                        assignedIds.push_back(eKi);
                    }
                    else
                    {
                        if (hasWinnableInPool && ei < m_enemyClusterOverwhelmed.size() &&
                            m_enemyClusterOverwhelmed[ei] != 0)
                            continue;
                        const int arriveTurns = (closedDist + router.move - 1) / router.move;
                        const double trade = router.netTradeVsEnemy[ei] > 0.0
                            ? router.netTradeVsEnemy[ei]
                            : static_cast<double>(std::max<MilliFunds>(1, m_local.units[static_cast<std::size_t>(eKi)].replacementCost));
                        const double inHorizonFactor = arriveTurns < horizon
                            ? static_cast<double>(horizon - arriveTurns) / static_cast<double>(horizon)
                            : 0.0;
                        const double prio = inHorizonFactor > 0.0
                            ? (trade * inHorizonFactor)
                            : -static_cast<double>(closedDist);
                        otherFronts.emplace_back(prio, eTile);
                    }
                }
                if (UNIFIED_MAX_FRONT_ANCHORS > 1)
                {
                    std::vector<TilePoint> altAnchors;
                    altAnchors.reserve(UNIFIED_MAX_FRONT_ANCHORS - 1);
                    if (!otherFronts.empty())
                    {
                        std::stable_sort(otherFronts.begin(), otherFronts.end(), [](const auto & a, const auto & b) {
                            return a.first > b.first;
                        });
                        for (const auto & [prio, eTile] : otherFronts)
                        {
                            (void)prio;
                            const bool distinct = std::ranges::all_of(altAnchors, [&](TilePoint prev) {
                                return gridTileDistance(router.gridId, prev, eTile, false) > clusterReach;
                            });
                            if (!distinct)
                                continue;
                            altAnchors.push_back(eTile);
                            if (altAnchors.size() >= UNIFIED_MAX_FRONT_ANCHORS - 1)
                                break;
                        }
                    }
                    if (!hasWinnableInPool && altAnchors.size() < UNIFIED_MAX_FRONT_ANCHORS - 1 &&
                        !m_friendlyFactories.empty() && router.origin != INVALID_TILE)
                    {
                        TilePoint bestFac = INVALID_TILE;
                        int bestFacDist = UNIFIED_UNREACHABLE_COST;
                        for (const TilePoint fac : m_friendlyFactories)
                        {
                            const int fd = gridTileDistance(router.gridId, router.origin, fac, false);
                            if (fd < bestFacDist)
                            {
                                bestFacDist = fd;
                                bestFac = fac;
                            }
                        }
                        if (bestFac != INVALID_TILE &&
                            std::ranges::find(altAnchors, bestFac) == altAnchors.end())
                            altAnchors.push_back(bestFac);
                    }
                    if (!altAnchors.empty())
                        m_alternateFrontAnchorsByKi.emplace(router.ki, std::move(altAnchors));
                }
                const int bestEKi = m_enemyUnits[bestEi].first;
                const auto & bestEp = m_local.units[static_cast<std::size_t>(bestEKi)];
                const double bestHp = bestEp.realHp >= 0.0 ? bestEp.realHp
                    : (bestEKi < static_cast<int>(m_knowledge.units().size())
                           ? static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(bestEKi)].hpRounded)
                           : static_cast<double>(UNIT_HP_STEPS));
                const double liveCap = (static_cast<double>(bestEp.replacementCost) * bestHp) / UNIFIED_PROD_FULL_HP;
                const double deltaCov = liveCap > 0.0 && router.netTradeVsEnemy[bestEi] > 0.0
                    ? std::min(1.0, router.netTradeVsEnemy[bestEi] / liveCap)
                    : 1.0;
                frontCoverage[bestEi] += deltaCov;
            }
            else if (!m_valuableBreakables.empty())
            {
                for (const TilePoint btTile : m_valuableBreakables)
                {
                    if (m_local.envWeapon && m_local.envWeapon(router.ki, btTile) <= 0.0)
                        continue;
                    const int bd = attackPathDistFromOrigin(
                        router.gridId, router.origin, btTile, router.minR, router.maxR);
                    if (bd < std::numeric_limits<std::int32_t>::max())
                    {
                        assignedTiles.push_back(btTile);
                        assignedIds.push_back(encodeTerrainTargetId(btTile));
                    }
                }
                if (assignedTiles.empty() && !m_enemyPositions.empty())
                {
                    useOpenGrid = true;
                    assignedIds.push_back(-2 - router.gridId);
                }
            }
            const std::span<const TilePoint> effectiveTargets = assignedTiles.empty()
                ? std::span<const TilePoint>(m_enemyPositions)
                : std::span<const TilePoint>(assignedTiles);
            if (!effectiveTargets.empty())
            {
                const auto profKey = std::tuple{router.gridId, router.minR, router.maxR, assignedIds};
                auto [it, inserted] = m_enemyPathDistByTargetSet.emplace(profKey, std::vector<std::int32_t>{});
                if (inserted)
                {
                    it->second = useOpenGrid
                        ? buildReversePathDistancesOnGrid(
                              buildOpenPropGrid(router.gridId), effectiveTargets, router.minR, router.maxR)
                        : buildReversePathDistances(router.gridId, effectiveTargets, router.minR, router.maxR);
                }
                m_enemyPathDistByKi.emplace(router.ki, &it->second);
            }
        }
        precomputeTransportFerry();
    }

    std::pair<bool, MilliFunds> UnifiedTeamEvaluator::computeOwnPropertyCaptureRisk(
        const ReplyPassEvaluation & eval, std::span<const int> vacateKills,
        MilliFunds * f1RescueOut) const
    {
        if (f1RescueOut != nullptr)
            *f1RescueOut = 0;
        if (m_ownCapturableProperties.empty() || m_local.width <= 0 || m_local.height <= 0 ||
            (!m_local.weapon && !m_local.weaponSlots))
            return {true, 0};
        const std::int32_t capPts = m_stockField.capturePointsToCapture();
        const std::int32_t horizon = m_stockField.horizonTurns();
        if (horizon <= 1) return {true, 0};

        const bool hasSnap = m_fast && m_fast->evalSnap.activeEval == &eval;
        const std::uint32_t snapGen = hasSnap ? m_fast->evalSnap.gen : 0;
        struct FriendlyResponder
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            int moveBudget{0};
            int strikeRange{1};
            int maxRange{1};
            MilliFunds cost{0};
            bool busyCapturing{false};
        };
        std::vector<std::pair<int, TilePoint>> friendlyOccupied;
        std::vector<FriendlyResponder> responders;
        std::vector<std::uint8_t> actorKiSeen(m_local.units.size(), 0);
        const auto addFriendlyResponder = [&](int ki, TilePoint pos, double hpF, bool busyCap) {
            if (hpF <= 0.0 || pos == INVALID_TILE || std::ranges::find(vacateKills, ki) != vacateKills.end())
                return;
            friendlyOccupied.emplace_back(ki, pos);
            if (ki < 0 || ki >= static_cast<int>(m_local.units.size()) ||
                ki >= static_cast<int>(m_knowledge.units().size()))
                return;
            const auto & fp = m_local.units[static_cast<std::size_t>(ki)];
            const auto & knownF = m_knowledge.units()[static_cast<std::size_t>(ki)];
            const int minR = std::max(1, knownF.minRange);
            const int maxR = std::max(1, knownF.maxRange);
            const int moveB = unitCanMoveAndFire(ki) ? std::max(0, fp.movement) : 0;
            responders.push_back({ki, pos, hpF, moveB, minR, maxR, fp.replacementCost, busyCap});
        };
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            if (ki >= 0 && ki < static_cast<int>(actorKiSeen.size()))
                actorKiSeen[static_cast<std::size_t>(ki)] = 1;
            if (actor.stepsAfterReply <= 0) continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            double hpF = static_cast<double>(actor.stepsAfterReply);
            if (hasSnap && ki >= 0 && static_cast<std::size_t>(ki) < m_fast->evalSnap.realAfterReplyGen.size())
            {
                if (m_fast->evalSnap.realAfterReplyGen[static_cast<std::size_t>(ki)] == snapGen)
                    hpF = m_fast->evalSnap.realAfterReplyVal[static_cast<std::size_t>(ki)];
            }
            else if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
            {
                hpF = it->second;
            }
            const bool busyCap = cand.capture.has_value() && cand.capture->turnsUntilOwned > 0;
            addFriendlyResponder(ki, cand.destination, hpF, busyCap);
        }
        for (int ki = 0; ki < static_cast<int>(m_local.units.size()); ++ki)
        {
            if (actorKiSeen[static_cast<std::size_t>(ki)] != 0) continue;
            const auto & fp = m_local.units[static_cast<std::size_t>(ki)];
            if (!fp.present || fp.enemy || fp.tile == INVALID_TILE) continue;
            double hpF = fp.realHp >= 0.0
                ? fp.realHp
                : static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(ki)].hpRounded);
            if (hasSnap)
            {
                if (m_fast->evalSnap.realAfterReplyGen[static_cast<std::size_t>(ki)] == snapGen)
                    hpF = m_fast->evalSnap.realAfterReplyVal[static_cast<std::size_t>(ki)];
            }
            else if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
            {
                hpF = it->second;
            }
            const bool busyCap = m_knowledge.units()[static_cast<std::size_t>(ki)].capturePoints > 0;
            addFriendlyResponder(ki, fp.tile, hpF, busyCap);
        }

        struct EnemyCapper
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            int steps{0};
            int rate{0};
            int capturePoints{0};
            int movement{0};
            int grid{-1};
            bool fromLoadedTransport{false};
        };
        std::vector<EnemyCapper> enemyCappers;
        const auto addEnemyCapper = [&](int e) {
            const auto & ep = m_local.units[static_cast<std::size_t>(e)];
            if (!ep.present || !ep.enemy || !ep.capper || ep.movement <= 0) return;
            const bool firedE0 = hasSnap
                ? (m_fast->evalSnap.enemyFiredGen[static_cast<std::size_t>(e)] == snapGen)
                : std::ranges::any_of(eval.shots, [&](const ReplyPassShot & s) {
                    return s.shooterIndex == e;
                });
            if (firedE0) return;
            double hpE = ep.realHp >= 0.0
                ? ep.realHp
                : static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(e)].hpRounded);
            if (hasSnap)
            {
                if (m_fast->evalSnap.enemyReplyHpGen[static_cast<std::size_t>(e)] == snapGen)
                    hpE = static_cast<double>(m_fast->evalSnap.enemyReplyHpVal[static_cast<std::size_t>(e)]);
                else if (m_fast->evalSnap.enemyAfterOwnGen[static_cast<std::size_t>(e)] == snapGen)
                    hpE = static_cast<double>(m_fast->evalSnap.enemyAfterOwnVal[static_cast<std::size_t>(e)]);
            }
            else if (const auto it = eval.enemyReplyHp.find(e); it != eval.enemyReplyHp.end())
            {
                hpE = static_cast<double>(it->second);
            }
            else if (const auto itOwn = eval.enemyAfterOwn.find(e); itOwn != eval.enemyAfterOwn.end())
            {
                hpE = static_cast<double>(itOwn->second);
            }
            if (hpE <= 0.0) return;
            const int stepsE = ceilHpSteps(hpE);
            const auto & knownE = m_knowledge.units()[static_cast<std::size_t>(e)];
            const int rateE = replyCaptureRate(knownE.captureRate, std::max(0, knownE.hpRounded - stepsE), false);
            if (rateE <= 0) return;
            enemyCappers.push_back({e, ep.tile, hpE, stepsE, rateE, knownE.capturePoints, ep.movement, pawnTravelGrid(ep), false});
        };
        if (m_fast)
        {
            for (const int e : m_fast->enemyCapperKis)
                addEnemyCapper(e);
        }
        else
        {
            for (int e = 0; e < static_cast<int>(m_local.units.size()); ++e)
                addEnemyCapper(e);
        }
        // Also include legally visible loaded enemy transport cappers able to unload onto or adjacent to own properties on E0.
        for (int trKi = 0; trKi < static_cast<int>(m_local.units.size()); ++trKi)
        {
            const auto & trP = m_local.units[static_cast<std::size_t>(trKi)];
            if (!trP.present || !trP.enemy || !trP.transportCapacity ||
                trP.loadedUnitCount <= 0 || trP.loadedCargoKis.empty() || trP.movement <= 0)
                continue;
            double hpTr = trP.realHp >= 0.0
                ? trP.realHp
                : (trKi < static_cast<int>(m_knowledge.units().size())
                       ? static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(trKi)].hpRounded)
                       : UNIFIED_HP_STEPS_DOUBLE);
            if (hasSnap)
            {
                if (m_fast->evalSnap.enemyReplyHpGen[static_cast<std::size_t>(trKi)] == snapGen)
                    hpTr = static_cast<double>(m_fast->evalSnap.enemyReplyHpVal[static_cast<std::size_t>(trKi)]);
                else if (m_fast->evalSnap.enemyAfterOwnGen[static_cast<std::size_t>(trKi)] == snapGen)
                    hpTr = static_cast<double>(m_fast->evalSnap.enemyAfterOwnVal[static_cast<std::size_t>(trKi)]);
            }
            else if (const auto it = eval.enemyReplyHp.find(trKi); it != eval.enemyReplyHp.end())
            {
                hpTr = static_cast<double>(it->second);
            }
            else if (const auto itOwn = eval.enemyAfterOwn.find(trKi); itOwn != eval.enemyAfterOwn.end())
            {
                hpTr = static_cast<double>(itOwn->second);
            }
            if (hpTr <= 0.0)
                continue;
            const int trGrid = pawnTravelGrid(trP);
            if (trGrid < 0 || trGrid >= static_cast<int>(m_local.grids.size()))
                continue;
            const auto maskIt = m_local.transportUnloadTerrainMask.find(trKi);
            const std::vector<std::uint8_t> * unloadMask =
                maskIt != m_local.transportUnloadTerrainMask.end() ? &maskIt->second : nullptr;
            for (const int cKi : trP.loadedCargoKis)
            {
                if (cKi < 0 || cKi >= static_cast<int>(m_local.units.size()) ||
                    cKi >= static_cast<int>(m_knowledge.units().size()))
                    continue;
                const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
                if (!cp.capper || cp.movement <= 0)
                    continue;
                const auto & knownC = m_knowledge.units()[static_cast<std::size_t>(cKi)];
                const double hpC = cp.realHp >= 0.0 ? cp.realHp : static_cast<double>(knownC.hpRounded);
                if (hpC <= 0.0)
                    continue;
                const int stepsC = ceilHpSteps(hpC);
                const int rateC = replyCaptureRate(knownC.captureRate, std::max(0, knownC.hpRounded - stepsC), false);
                if (rateC <= 0)
                    continue;
                const int cGrid = pawnTravelGrid(cp);
                for (const auto & prop : m_ownCapturableProperties)
                {
                    if (manhattanDistance(trP.tile, prop.tile) > trP.movement + cp.movement + 1)
                        continue;
                    bool canLandNearProp = false;
                    TilePoint landingTile = INVALID_TILE;
                    const int rad = cp.movement + 1;
                    const int x0 = std::max(0, prop.tile.x - rad);
                    const int x1 = std::min(m_local.width - 1, prop.tile.x + rad);
                    const int y0 = std::max(0, prop.tile.y - rad);
                    const int y1 = std::min(m_local.height - 1, prop.tile.y + rad);
                    for (int y = y0; y <= y1 && !canLandNearProp; ++y)
                    {
                        for (int x = x0; x <= x1 && !canLandNearProp; ++x)
                        {
                            const TilePoint uTile{x, y};
                            if (unloadMask != nullptr)
                            {
                                const std::size_t cIdx =
                                    static_cast<std::size_t>(y) * static_cast<std::size_t>(m_local.width) +
                                    static_cast<std::size_t>(x);
                                if (cIdx < unloadMask->size() && (*unloadMask)[cIdx] == 0)
                                    continue;
                            }
                            if (gridTileDistance(trGrid, trP.tile, uTile, false) > trP.movement)
                                continue;
                            for (const EntryDirection dir : ENTRY_DIRECTIONS)
                            {
                                const StepVector sv = entryStep(dir);
                                const TilePoint dTile{uTile.x + sv.dx, uTile.y + sv.dy};
                                if (dTile.x < 0 || dTile.x >= m_local.width || dTile.y < 0 || dTile.y >= m_local.height)
                                    continue;
                                if (cGrid >= 0 && cGrid < static_cast<int>(m_local.grids.size()) &&
                                    !tileEnterable(m_local.grids[static_cast<std::size_t>(cGrid)], dTile))
                                    continue;
                                if (dTile == prop.tile ||
                                    (cGrid >= 0 && gridTileDistance(cGrid, dTile, prop.tile, false) <= cp.movement))
                                {
                                    canLandNearProp = true;
                                    landingTile = dTile;
                                    break;
                                }
                            }
                        }
                    }
                    if (canLandNearProp && landingTile != INVALID_TILE)
                    {
                        enemyCappers.push_back({cKi, landingTile, hpC, stepsC, rateC, 0, cp.movement, cGrid, true});
                        break;
                    }
                }
            }
        }
        if (enemyCappers.empty()) return {true, 0};

        const std::uint32_t occFriendlyGen = nextOccFriendlyGen();
        for (const auto & f : friendlyOccupied)
        {
            if (f.second.x >= 0 && f.second.x < m_local.width && f.second.y >= 0 && f.second.y < m_local.height)
            {
                const std::size_t cIdx = static_cast<std::size_t>(f.second.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(f.second.x);
                m_occFriendlyGen[cIdx] = occFriendlyGen;
                m_occFriendlyKi[cIdx] = f.first;
            }
        }
        const auto isFriendlyOccupied = [&](TilePoint t) {
            if (t.x < 0 || t.x >= m_local.width || t.y < 0 || t.y >= m_local.height)
                return false;
            return m_occFriendlyGen[static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_local.width) +
                                    static_cast<std::size_t>(t.x)] == occFriendlyGen;
        };
        const auto enemyCapperCanReach = [&](const EnemyCapper & ec, TilePoint goal) {
            const int effGrid = (ec.grid >= 0 && ec.grid < static_cast<int>(m_local.grids.size()))
                ? ec.grid : (!m_local.grids.empty() ? 0 : -1);
            const int minStep = effGrid >= 0 ? gridMinStepCost(effGrid) : 0;
            if (minStep >= 1 && manhattanDistance(ec.pos, goal) * minStep > ec.movement)
                return false;
            return boundedCanReachGoal(ec.ki, ec.grid, ec.pos, goal, ec.movement,
                                       occFriendlyGen, INVALID_TILE, false);
        };

        bool defenseDetailsReady = false;
        std::vector<CaptureCoverActor> enemyDefenders;
        std::vector<std::uint8_t> enemyDefenderFiredE0;
        std::vector<std::pair<int, TilePoint>> survivingEnemies;
        std::vector<std::uint8_t> usedResponders;
        const auto ensureDefenseDetails = [&]() {
            if (defenseDetailsReady)
                return;
            defenseDetailsReady = true;
            std::stable_sort(responders.begin(), responders.end(), [](const FriendlyResponder & a, const FriendlyResponder & b) {
                const double sa = a.hp * static_cast<double>(std::max<MilliFunds>(1, a.cost));
                const double sb = b.hp * static_cast<double>(std::max<MilliFunds>(1, b.cost));
                return sa > sb;
            });
            usedResponders.assign(responders.size(), 0);
            for (int e = 0; e < static_cast<int>(m_local.units.size()); ++e)
            {
                const auto & ep = m_local.units[static_cast<std::size_t>(e)];
                if (!ep.present || !ep.enemy)
                    continue;
                double hpE = ep.realHp >= 0.0
                    ? ep.realHp
                    : (e < static_cast<int>(m_knowledge.units().size())
                           ? static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(e)].hpRounded)
                           : UNIFIED_HP_STEPS_DOUBLE);
                if (hasSnap)
                {
                    if (m_fast->evalSnap.enemyReplyHpGen[static_cast<std::size_t>(e)] == snapGen)
                        hpE = static_cast<double>(m_fast->evalSnap.enemyReplyHpVal[static_cast<std::size_t>(e)]);
                    else if (m_fast->evalSnap.enemyAfterOwnGen[static_cast<std::size_t>(e)] == snapGen)
                        hpE = static_cast<double>(m_fast->evalSnap.enemyAfterOwnVal[static_cast<std::size_t>(e)]);
                }
                else if (const auto it = eval.enemyReplyHp.find(e); it != eval.enemyReplyHp.end())
                {
                    hpE = static_cast<double>(it->second);
                }
                else if (const auto itOwn = eval.enemyAfterOwn.find(e); itOwn != eval.enemyAfterOwn.end())
                {
                    hpE = static_cast<double>(itOwn->second);
                }
                if (hpE <= 0.0)
                    continue;
                const bool firedE0 = hasSnap
                    ? (m_fast->evalSnap.enemyFiredGen[static_cast<std::size_t>(e)] == snapGen)
                    : std::ranges::any_of(eval.shots, [&](const ReplyPassShot & s) {
                        return s.shooterIndex == e;
                    });
                const TilePoint ePos = (firedE0 && e < static_cast<int>(eval.combatLocations.size()) &&
                                        eval.combatLocations[static_cast<std::size_t>(e)] != INVALID_TILE)
                    ? eval.combatLocations[static_cast<std::size_t>(e)]
                    : ep.tile;
                survivingEnemies.emplace_back(e, ePos);
                const auto [eMinR, eMaxR] = unitAttackRange(e);
                const int eMoveB = unitCanMoveAndFire(e) ? std::max(0, ep.movement) : 0;
                if (ep.replacementCost > 0)
                {
                    enemyDefenders.push_back({e, ePos, hpE, eMoveB, eMinR, eMaxR, ep.replacementCost});
                    enemyDefenderFiredE0.push_back(firedE0 ? 1 : 0);
                }
            }
        };

        std::vector<TilePoint> globalClaimedMeleeAdj;
        bool hqCaptureStartSafe = true;
        MilliFunds totalRisk = 0;
        const bool hasOvermatchSurplus = m_fast && m_fast->overmatch.evalGen != 0 &&
            !m_fast->overmatch.uncoveredEnemyKis.empty();
        if (m_fast)
            m_fast->overmatch.ownPropOverrunTurn.assign(m_ownCapturableProperties.size(), horizon);
        for (std::size_t propIdx = 0; propIdx < m_ownCapturableProperties.size(); ++propIdx)
        {
            const auto & prop = m_ownCapturableProperties[propIdx];
            if (isFriendlyOccupied(prop.tile)) continue;
            const EnemyCapper * strongestThreat = nullptr;
            bool immediateE0Finish = false;
            for (const auto & ec : enemyCappers)
            {
                if (!ec.fromLoadedTransport && ec.pos == prop.tile &&
                    ec.capturePoints > 0 && ec.capturePoints + ec.rate >= capPts)
                {
                    strongestThreat = &ec;
                    immediateE0Finish = true;
                    break;
                }
                const int startPts = (!ec.fromLoadedTransport && ec.pos == prop.tile) ? ec.capturePoints : 0;
                const std::int32_t availCapTurns = ec.fromLoadedTransport
                    ? std::max<std::int32_t>(1, horizon - 2)
                    : std::max<std::int32_t>(1, horizon - 1);
                if (startPts + ec.rate * availCapTurns < capPts)
                    continue;
                if (ec.pos != prop.tile && !enemyCapperCanReach(ec, prop.tile))
                    continue;
                const bool preferNew = !strongestThreat ||
                    (!ec.fromLoadedTransport && strongestThreat->fromLoadedTransport) ||
                    (ec.fromLoadedTransport == strongestThreat->fromLoadedTransport &&
                     (ec.rate > strongestThreat->rate ||
                      (ec.rate == strongestThreat->rate && ec.hp > strongestThreat->hp)));
                if (preferNew)
                    strongestThreat = &ec;
            }
            if (!strongestThreat)
            {
                // Multi-turn combat+capper overrun risk on non-HQ own properties when uncovered enemy surplus escorts an approaching capper.
                if (!prop.isHq && hasOvermatchSurplus)
                {
                    const auto & ov = m_fast->overmatch;
                    int bestOverrunFinish = horizon;
                    int bestEcArrive = horizon;
                    for (const auto & ec : enemyCappers)
                    {
                        if (ec.fromLoadedTransport || ec.rate <= 0 || ec.movement <= 0)
                            continue;
                        const int dist = gridMoveCostForUnit(ec.ki, ec.pos, prop.tile);
                        if (dist >= UNIFIED_UNREACHABLE_COST)
                            continue;
                        const int ecArrive = std::max(2, (dist + ec.movement - 1) / ec.movement);
                        const int capTurns = (capPts + ec.rate - 1) / ec.rate;
                        const int finTurn = ecArrive + capTurns - 1;
                        if (finTurn >= horizon || finTurn >= bestOverrunFinish)
                            continue;
                        bool escortedBySurplus = false;
                        for (std::size_t ui = 0; ui < ov.uncoveredEnemyKis.size(); ++ui)
                        {
                            const int eKi = ov.uncoveredEnemyKis[ui];
                            if (eKi == ec.ki || eKi < 0 || eKi >= static_cast<int>(m_local.units.size()))
                                continue;
                            const auto [eMinR, eMaxR] = unitAttackRange(eKi);
                            const int eMove = std::max(0, m_local.units[static_cast<std::size_t>(eKi)].movement);
                            const int eMc = attackRingPathCost(eKi, ov.uncoveredEnemyPos[ui], prop.tile, eMinR, eMaxR);
                            if (eMc >= UNIFIED_UNREACHABLE_COST)
                                continue;
                            const int eArrive = unitCanMoveAndFire(eKi)
                                ? (eMc == 0 ? 1 : (eMove > 0 ? std::max(1, (eMc + eMove - 1) / eMove) : horizon))
                                : (eMc == 0 ? 1 : (eMove > 0 ? 1 + (std::max(1, eMc) + eMove - 1) / eMove : horizon));
                            if (eArrive <= ecArrive)
                            {
                                escortedBySurplus = true;
                                break;
                            }
                        }
                        if (!escortedBySurplus)
                            continue;
                        const bool hasUnconcededDefender = std::ranges::any_of(responders, [&](const FriendlyResponder & fr) {
                            if (fr.busyCapturing || fr.ki < 0 ||
                                static_cast<std::size_t>(fr.ki) >= ov.friendlyConcededMask.size() ||
                                ov.friendlyConcededMask[static_cast<std::size_t>(fr.ki)] != 0)
                                return false;
                            if (maxWeaponBaseDamage(fr.ki, ec.ki, fr.strikeRange) <= 0.0)
                                return false;
                            const int fMc = attackRingPathCost(fr.ki, fr.pos, prop.tile, fr.strikeRange, fr.maxRange);
                            if (fMc >= UNIFIED_UNREACHABLE_COST)
                                return false;
                            const int fMove = std::max(0, m_local.units[static_cast<std::size_t>(fr.ki)].movement);
                            const int fArrive = unitCanMoveAndFire(fr.ki)
                                ? (fMc == 0 ? 1 : (fMove > 0 ? std::max(1, (fMc + fMove - 1) / fMove) : horizon))
                                : (fMc == 0 ? 1 : (fMove > 0 ? 1 + (std::max(1, fMc) + fMove - 1) / fMove : horizon));
                            return fArrive <= ecArrive;
                        });
                        if (!hasUnconcededDefender)
                        {
                            bestOverrunFinish = finTurn;
                            bestEcArrive = ecArrive;
                        }
                    }
                    if (bestOverrunFinish < horizon && bestEcArrive < horizon)
                    {
                        m_fast->overmatch.ownPropOverrunTurn[propIdx] = bestOverrunFinish;
                        const MilliFunds swing = incomeSwing(
                            prop.income, m_stockContext.valid() ? 1 : std::max<std::int32_t>(1, horizon - bestOverrunFinish),
                            OwnerSign::Ours, OwnerSign::Enemy);
                        MilliFunds rawLoss = swing < 0 ? -swing : swing;
                        if (m_productionModel != nullptr && m_productionModel->valid())
                        {
                            const MilliFunds strat = m_productionModel->ownStrategicCaptureLoss(prop.tile, horizon);
                            const MilliFunds stratPart = m_stockContext.valid()
                                ? (strat / std::max<std::int32_t>(1, horizon - 1))
                                : ((strat * (horizon - bestOverrunFinish)) / std::max<std::int32_t>(1, horizon - 1));
                            RelativeStockDetail::checkedAdd(rawLoss, stratPart);
                        }
                        const MilliFunds loss = m_stockContext.valid()
                            ? (rawLoss * (horizon - bestOverrunFinish)) / std::max<std::int32_t>(1, horizon)
                            : rawLoss;
                        if (loss > 0)
                            RelativeStockDetail::checkedAdd(totalRisk, loss);
                    }
                }
                continue;
            }
            ensureDefenseDetails();
            const std::uint32_t occEnemyGen = nextOccEnemyGen();
            for (const auto & se : survivingEnemies)
            {
                if (se.first == strongestThreat->ki || se.second == INVALID_TILE)
                    continue;
                if (se.second.x >= 0 && se.second.x < m_local.width &&
                    se.second.y >= 0 && se.second.y < m_local.height)
                {
                    const std::size_t cIdx =
                        static_cast<std::size_t>(se.second.y) * static_cast<std::size_t>(m_local.width) +
                        static_cast<std::size_t>(se.second.x);
                    m_occEnemyGen[cIdx] = occEnemyGen;
                    m_occEnemyKi[cIdx] = se.first;
                }
            }
            if (prop.tile.x >= 0 && prop.tile.x < m_local.width &&
                prop.tile.y >= 0 && prop.tile.y < m_local.height)
            {
                const std::size_t pIdx =
                    static_cast<std::size_t>(prop.tile.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(prop.tile.x);
                m_occEnemyGen[pIdx] = occEnemyGen;
                m_occEnemyKi[pIdx] = strongestThreat->ki;
            }
            const TerrainDefenseRule defRule = m_local.defense
                ? m_local.defense(strongestThreat->ki, prop.tile) : TerrainDefenseRule{};
            bool canInterrupt = false;
            if (!immediateE0Finish)
            {
                const int startPts = (!strongestThreat->fromLoadedTransport && strongestThreat->pos == prop.tile)
                    ? strongestThreat->capturePoints : 0;
                const int initialCapProgress =
                    (strongestThreat->fromLoadedTransport && strongestThreat->pos == prop.tile)
                    ? 0 : strongestThreat->rate;
                const int baseFollowTurns = std::max<std::int32_t>(1, horizon - 2);
                const int maxEnemyFollowTurns =
                    (strongestThreat->fromLoadedTransport && strongestThreat->pos != prop.tile)
                    ? std::max<std::int32_t>(1, baseFollowTurns - 1)
                    : baseFollowTurns;
                std::vector<const CaptureCoverActor *> propThreatDefenders;
                bool propThreatDefendersBuilt = false;
                struct EligibleResponder
                {
                    std::size_t ri{0};
                    double hit{0.0};
                    std::uint8_t adjMask{0};
                    bool indirect{false};
                };
                std::vector<EligibleResponder> eligible;
                for (std::size_t ri = 0; ri < responders.size(); ++ri)
                {
                    if (usedResponders[ri] != 0)
                        continue;
                    const auto & fr = responders[ri];
                    if (!prop.isHq && fr.busyCapturing)
                        continue;
                    std::uint8_t adjMask = 0;
                    const bool frCanMoveFire = unitCanMoveAndFire(fr.ki);
                    const bool frRanged = fr.maxRange > 1;
                    if (frRanged)
                    {
                        if (!frCanMoveFire)
                        {
                            const int dist = manhattanDistance(fr.pos, prop.tile);
                            if (dist < fr.strikeRange || dist > fr.maxRange)
                                continue;
                        }
                        else if (!canFriendlyReachAttackOccupied(
                                     fr.ki, fr.pos, prop.tile, fr.moveBudget, fr.strikeRange, fr.maxRange, occEnemyGen))
                        {
                            continue;
                        }
                        if (fr.strikeRange > 1 && std::ranges::any_of(enemyDefenders, [&](const CaptureCoverActor & ed) {
                                return manhattanDistance(fr.pos, ed.pos) < fr.strikeRange &&
                                    canEnemyReachAttackOccupied(
                                        ed.ki, ed.pos, fr.pos, ed.moveBudget, ed.strikeRange, ed.maxRange,
                                        occFriendlyGen) &&
                                    maxWeaponBaseDamage(ed.ki, fr.ki, ed.strikeRange) > 0.0;
                            }))
                            continue;
                    }
                    else
                    {
                        for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                        {
                            const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                            const TilePoint adj{prop.tile.x + step.dx, prop.tile.y + step.dy};
                            if (adj.x < 0 || adj.x >= m_local.width || adj.y < 0 || adj.y >= m_local.height)
                                continue;
                            if (std::ranges::find(globalClaimedMeleeAdj, adj) != globalClaimedMeleeAdj.end())
                                continue;
                            if (isFriendlyOccupied(adj) && adj != fr.pos)
                                continue;
                            if (canFriendlyReachFiringSquare(fr.ki, fr.pos, adj, fr.moveBudget, occEnemyGen))
                                adjMask |= static_cast<std::uint8_t>(1u << dirIdx);
                        }
                        if (adjMask == 0)
                            continue;
                    }
                    const double baseDmg = maxWeaponBaseDamage(fr.ki, strongestThreat->ki, fr.strikeRange);
                    if (baseDmg <= 0.0) continue;
                    if (!prop.isHq)
                    {
                        if (!propThreatDefendersBuilt)
                        {
                            propThreatDefendersBuilt = true;
                            for (const auto & ed : enemyDefenders)
                            {
                                if (ed.ki == strongestThreat->ki)
                                    continue;
                                if (canEnemyReachAttackOccupied(
                                        ed.ki, ed.pos, prop.tile, ed.moveBudget, ed.strikeRange, ed.maxRange,
                                        occFriendlyGen))
                                    propThreatDefenders.push_back(&ed);
                            }
                        }
                        const CaptureCoverActor frActor{
                            fr.ki, fr.pos, fr.hp, fr.moveBudget, fr.strikeRange, fr.maxRange, fr.cost};
                        const bool blockedByDefender = std::ranges::any_of(
                            propThreatDefenders, [&](const CaptureCoverActor * ed) {
                                return !isCaptureTileCovered(frActor, *ed, prop.tile, occEnemyGen, occFriendlyGen);
                            });
                        if (blockedByDefender)
                            continue;
                    }
                    const double approxHit = engineShotDamage(terrainReducedDamage(
                        defRule, baseDmg, fr.hp, ceilHpSteps(strongestThreat->hp)));
                    if (approxHit <= 0.0) continue;
                    eligible.push_back({ri, baseDmg, adjMask, frRanged});
                }
                struct SpentResponderState
                {
                    double hp{0.0};
                    double baseDmg{0.0};
                    double eCounterBase{0.0};
                    TerrainDefenseRule frDef{};
                    bool indirect{false};
                };
                const auto multiTurnCapturePrevented = [&](double remHpAfterFirstWave,
                                                           const std::vector<SpentResponderState> & spentStates) {
                    double curEnemyHp = remHpAfterFirstWave;
                    int carried = startPts + initialCapProgress;
                    if (ceilHpSteps(curEnemyHp) <= 0)
                        return true;
                    std::vector<SpentResponderState> simStates = spentStates;
                    for (int t = 1; t <= maxEnemyFollowTurns; ++t)
                    {
                        const int curSteps = ceilHpSteps(curEnemyHp);
                        if (curSteps <= 0)
                            return true;
                        const int curRate = replyCaptureRate(
                            strongestThreat->rate, std::max(0, strongestThreat->steps - curSteps), false);
                        if (curRate <= 0)
                            return true;
                        carried += curRate;
                        if (carried >= capPts)
                            return false;
                        if (t == maxEnemyFollowTurns)
                            break;
                        for (auto & st : simStates)
                        {
                            if (st.hp <= 0.0)
                                continue;
                            const double rawH = terrainReducedDamage(
                                defRule, st.baseDmg, st.hp, ceilHpSteps(curEnemyHp));
                            const double h = engineShotDamage(rawH);
                            if (h <= 0.0)
                                continue;
                            const double nextE = engineHpAfterReply(curEnemyHp, h);
                            if (nextE > 0.0 && st.eCounterBase > 0.0)
                            {
                                const double rawC = sameActionCounterDamage(
                                    st.frDef, st.eCounterBase, curEnemyHp, rawH, ceilHpSteps(st.hp));
                                st.hp = engineHpAfterReply(st.hp, engineShotDamage(rawC));
                            }
                            curEnemyHp = nextE;
                            if (curEnemyHp <= 0.0)
                                return true;
                        }
                    }
                    return true;
                };
                const auto attemptInterrupt = [&](std::uint8_t blockedMask, std::vector<std::size_t> & spentOut,
                                                  std::vector<TilePoint> & adjOut,
                                                  double * remHpOut = nullptr) {
                    spentOut.clear();
                    adjOut.clear();
                    std::vector<SpentResponderState> spentStates;
                    spentStates.reserve(eligible.size());
                    double remHp = strongestThreat->hp;
                    std::uint8_t usedAdjMask = blockedMask;
                    for (const auto & item : eligible)
                    {
                        const auto & fr = responders[item.ri];
                        std::uint8_t chosenDirMask = 0;
                        TilePoint chosenAdj = INVALID_TILE;
                        if (!item.indirect)
                        {
                            const std::uint8_t freeMask = static_cast<std::uint8_t>(item.adjMask & ~usedAdjMask);
                            if (freeMask == 0)
                                continue;
                            for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                            {
                                if ((freeMask & static_cast<std::uint8_t>(1u << dirIdx)) != 0)
                                {
                                    chosenDirMask = static_cast<std::uint8_t>(1u << dirIdx);
                                    const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                                    chosenAdj = TilePoint{prop.tile.x + step.dx, prop.tile.y + step.dy};
                                    break;
                                }
                            }
                        }
                        const double rawHit = terrainReducedDamage(
                            defRule, item.hit, fr.hp, ceilHpSteps(remHp));
                        const double hit = engineShotDamage(rawHit);
                        if (hit <= 0.0) continue;
                        const double nextRemHp = engineHpAfterReply(remHp, hit);
                        double frAfterHp = fr.hp;
                        const int fireDist = item.indirect
                            ? std::clamp(manhattanDistance(fr.pos, prop.tile), fr.strikeRange, fr.maxRange)
                            : 1;
                        const double eCtrBase = unitCanCounterAtDistance(strongestThreat->ki, fireDist)
                            ? maxWeaponBaseDamage(strongestThreat->ki, fr.ki, fireDist) : 0.0;
                        const TilePoint frDefTile = (!item.indirect && chosenAdj != INVALID_TILE) ? chosenAdj : fr.pos;
                        const TerrainDefenseRule frDef = (eCtrBase > 0.0 && m_local.defense)
                            ? m_local.defense(fr.ki, frDefTile) : TerrainDefenseRule{};
                        if (nextRemHp > 0.0 && eCtrBase > 0.0)
                        {
                            const double rawC = sameActionCounterDamage(
                                frDef, eCtrBase, remHp, rawHit, ceilHpSteps(fr.hp));
                            frAfterHp = engineHpAfterReply(fr.hp, engineShotDamage(rawC));
                        }
                        remHp = nextRemHp;
                        usedAdjMask |= chosenDirMask;
                        spentOut.push_back(item.ri);
                        if (chosenAdj != INVALID_TILE)
                            adjOut.push_back(chosenAdj);
                        spentStates.push_back({frAfterHp, item.hit, eCtrBase, frDef, item.indirect});
                        if (multiTurnCapturePrevented(remHp, spentStates))
                        {
                            if (remHpOut != nullptr)
                                *remHpOut = remHp;
                            return true;
                        }
                    }
                    return false;
                };
                std::vector<std::size_t> spentHere;
                std::vector<TilePoint> adjHere;
                double f1RemHp = strongestThreat->hp;
                if (!prop.isHq)
                {
                    canInterrupt = attemptInterrupt(0, spentHere, adjHere, &f1RemHp);
                }
                else
                {
                    std::vector<std::uint8_t> blockerDirMasks;
                    for (std::size_t ei = 0; ei < enemyDefenders.size(); ++ei)
                    {
                        if (enemyDefenderFiredE0[ei] != 0)
                            continue;
                        const auto & ed = enemyDefenders[ei];
                        if (ed.ki == strongestThreat->ki || ed.moveBudget <= 0)
                            continue;
                        std::uint8_t bMask = 0;
                        for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                        {
                            const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                            const TilePoint adj{prop.tile.x + step.dx, prop.tile.y + step.dy};
                            if (adj.x < 0 || adj.x >= m_local.width || adj.y < 0 || adj.y >= m_local.height)
                                continue;
                            const std::size_t aIdx =
                                static_cast<std::size_t>(adj.y) * static_cast<std::size_t>(m_local.width) +
                                static_cast<std::size_t>(adj.x);
                            if (m_occEnemyGen[aIdx] == occEnemyGen || m_occFriendlyGen[aIdx] == occFriendlyGen)
                                continue;
                            if (canEnemyReachFiringSquare(ed.ki, ed.pos, adj, ed.moveBudget, occFriendlyGen))
                                bMask |= static_cast<std::uint8_t>(1u << dirIdx);
                        }
                        if (bMask != 0)
                            blockerDirMasks.push_back(bMask);
                    }
                    constexpr int ADJ_SUBSET_LIMIT = 1 << ENTRY_DIRECTIONS.size();
                    bool adversariallyBlocked = false;
                    const std::uint8_t allRelevantAdj = std::accumulate(
                        eligible.begin(), eligible.end(), std::uint8_t{0},
                        [](std::uint8_t acc, const EligibleResponder & e) {
                            return static_cast<std::uint8_t>(acc | e.adjMask);
                        });
                    std::vector<int> matchBlocker(blockerDirMasks.size(), -1);
                    std::vector<std::uint8_t> seen(blockerDirMasks.size(), 0);
                    for (int sub = 0; sub < ADJ_SUBSET_LIMIT; ++sub)
                    {
                        const std::uint8_t subMask = static_cast<std::uint8_t>(sub);
                        if ((subMask & allRelevantAdj) != subMask)
                            continue;
                        if (subMask != 0)
                        {
                            std::array<std::uint8_t, ENTRY_DIRECTIONS.size()> bits{};
                            std::size_t bitCount = 0;
                            for (std::uint8_t d = 0; d < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++d)
                            {
                                if ((subMask & static_cast<std::uint8_t>(1u << d)) != 0)
                                    bits[bitCount++] = d;
                            }
                            if (bitCount > blockerDirMasks.size())
                                continue;
                            std::fill(matchBlocker.begin(), matchBlocker.end(), -1);
                            const auto canCover = [&](auto & self, std::size_t bitIdx) -> bool {
                                for (std::size_t bi = 0; bi < blockerDirMasks.size(); ++bi)
                                {
                                    if (seen[bi] != 0 || (blockerDirMasks[bi] & (1u << bits[bitIdx])) == 0)
                                        continue;
                                    seen[bi] = 1;
                                    if (matchBlocker[bi] < 0 || self(self, static_cast<std::size_t>(matchBlocker[bi])))
                                    {
                                        matchBlocker[bi] = static_cast<int>(bitIdx);
                                        return true;
                                    }
                                }
                                return false;
                            };
                            bool matchedAll = true;
                            for (std::size_t bi = 0; bi < bitCount; ++bi)
                            {
                                std::fill(seen.begin(), seen.end(), 0);
                                if (!canCover(canCover, bi))
                                {
                                    matchedAll = false;
                                    break;
                                }
                            }
                            if (!matchedAll)
                                continue;
                        }
                        if (!attemptInterrupt(subMask, spentHere, adjHere))
                        {
                            adversariallyBlocked = true;
                            break;
                        }
                    }
                    if (!adversariallyBlocked)
                        canInterrupt = attemptInterrupt(0, spentHere, adjHere);
                }
                if (canInterrupt)
                {
                    for (const std::size_t sIdx : spentHere)
                        usedResponders[sIdx] = 1;
                    for (const TilePoint a : adjHere)
                        globalClaimedMeleeAdj.push_back(a);
                    // Price extra turns saved by F1 responders on own properties with an enemy stander without double-counting F0 delay or 1-turn cliff.
                    if (f1RescueOut != nullptr && m_stockContext.valid() && !prop.isHq &&
                        !strongestThreat->fromLoadedTransport &&
                        strongestThreat->pos == prop.tile && strongestThreat->capturePoints >= 0 &&
                        strongestThreat->ki >= 0 && strongestThreat->ki < static_cast<int>(m_knowledge.units().size()))
                    {
                        const auto & knownE = m_knowledge.units()[static_cast<std::size_t>(strongestThreat->ki)];
                        const int beforeTurns = static_cast<int>(widenedCaptureTurns(
                            strongestThreat->capturePoints, knownE.captureRate, capPts));
                        const int f0AfterTurns = static_cast<int>(widenedCaptureTurns(
                            strongestThreat->capturePoints, strongestThreat->rate, capPts));
                        const int f0Delay = std::max(0, f0AfterTurns - beforeTurns);
                        const int f1RemSteps = ceilHpSteps(f1RemHp);
                        const int f1NextRate = replyCaptureRate(
                            strongestThreat->rate, std::max(0, strongestThreat->steps - f1RemSteps), f1RemSteps <= 0);
                        int f1TotalDelay = 0;
                        if (f1NextRate <= 0)
                        {
                            int bestReplaceFinish = std::numeric_limits<int>::max();
                            for (const auto & ec : enemyCappers)
                            {
                                if (ec.ki == strongestThreat->ki || ec.rate <= 0 || ec.movement <= 0)
                                    continue;
                                const int dist = gridMoveCostForUnit(ec.ki, ec.pos, prop.tile);
                                if (dist >= UNIFIED_UNREACHABLE_COST)
                                    continue;
                                const int arriveTurns = (dist + ec.movement - 1) / ec.movement;
                                const int capTurns = (capPts + ec.rate - 1) / ec.rate;
                                bestReplaceFinish = std::min(bestReplaceFinish, 1 + arriveTurns + capTurns);
                            }
                            for (const TilePoint f : m_enemyCapperFactories)
                            {
                                const int dist = m_sampleCapperKi != NO_UNIT
                                    ? gridMoveCostForUnit(m_sampleCapperKi, f, prop.tile)
                                    : (!m_local.grids.empty() ? gridTileDistance(0, f, prop.tile, false) : UNIFIED_UNREACHABLE_COST);
                                if (dist >= UNIFIED_UNREACHABLE_COST)
                                    continue;
                                const int moveCap = m_sampleCapperKi != NO_UNIT
                                    ? std::max(1, m_knowledge.units()[static_cast<std::size_t>(m_sampleCapperKi)].movementPoints)
                                    : std::max(1, knownE.movementPoints);
                                const int arriveTurns = 1 + (dist + moveCap - 1) / moveCap;
                                const int capTurns = (capPts + UNIT_HP_STEPS - 1) / UNIT_HP_STEPS;
                                bestReplaceFinish = std::min(bestReplaceFinish, 1 + arriveTurns + capTurns - 1);
                            }
                            const int maxSavableTurns = std::max(0, horizon - beforeTurns);
                            f1TotalDelay = bestReplaceFinish < std::numeric_limits<int>::max()
                                ? std::max(0, std::min(maxSavableTurns, bestReplaceFinish - beforeTurns))
                                : maxSavableTurns;
                        }
                        else
                        {
                            const int maxSavableTurns = std::max(0, horizon - beforeTurns);
                            const int remCapPts = std::max(0, capPts - (strongestThreat->capturePoints + strongestThreat->rate));
                            const int f1AfterTurns = 1 + (remCapPts + f1NextRate - 1) / f1NextRate;
                            f1TotalDelay = std::max(0, std::min(maxSavableTurns, f1AfterTurns - beforeTurns));
                        }
                        const int extraRescueTurns = std::max(0, f1TotalDelay - f0Delay - 1);
                        if (extraRescueTurns > 0)
                        {
                            const MilliFunds swing = incomeSwing(
                                prop.income, extraRescueTurns, OwnerSign::Ours, OwnerSign::Enemy);
                            MilliFunds rescueVal = swing < 0 ? -swing : swing;
                            if (m_productionModel != nullptr && m_productionModel->valid())
                            {
                                const MilliFunds strat = m_productionModel->ownStrategicCaptureLoss(prop.tile, horizon);
                                const MilliFunds stratPart =
                                    (strat * extraRescueTurns) / std::max<std::int32_t>(1, horizon - 1);
                                RelativeStockDetail::checkedAdd(rescueVal, stratPart);
                            }
                            RelativeStockDetail::checkedAdd(
                                *f1RescueOut, scalePaybackToRelevanceHorizon(rescueVal, horizon));
                        }
                    }
                }
            }
            if (!canInterrupt)
            {
                if (prop.isHq)
                {
                    hqCaptureStartSafe = false;
                }
                else
                {
                    // Stock already prices full enemyOptimum loss; charge only the 1-turn response cliff here.
                    const std::int32_t riskTurns = m_stockContext.valid() ? 1 : std::max(1, horizon - 1);
                    const MilliFunds swing = incomeSwing(
                        prop.income, riskTurns, OwnerSign::Ours, OwnerSign::Enemy);
                    MilliFunds loss = swing < 0 ? -swing : swing;
                    if (m_productionModel != nullptr && m_productionModel->valid())
                    {
                        const MilliFunds strat = m_productionModel->ownStrategicCaptureLoss(prop.tile, horizon);
                        const MilliFunds stratPart = m_stockContext.valid()
                            ? (strat / std::max<std::int32_t>(1, horizon - 1)) : strat;
                        RelativeStockDetail::checkedAdd(loss, stratPart);
                    }
                    RelativeStockDetail::checkedAdd(totalRisk, loss);
                }
            }
        }
        return {hqCaptureStartSafe, scalePaybackToRelevanceHorizon(totalRisk, horizon)};
    }

    int UnifiedTeamEvaluator::deployTurnsFromFactory(int ki, TilePoint tile) const
    {
        const int horizon = std::max(1, m_stockField.horizonTurns());
        if (m_friendlyFactories.empty() || ki < 0 || ki >= static_cast<int>(m_local.units.size()))
            return 0;
        const int move = std::max(1, m_local.units[static_cast<std::size_t>(ki)].movement);
        const int dist = cachedSetPathDistance(m_factoryPathDistByGrid, m_friendlyFactories, ki, tile);
        if (dist >= UNIFIED_UNREACHABLE_COST)
            return horizon;
        return std::min(horizon, (dist + move - 1) / move);
    }

    std::optional<MilliFunds> UnifiedTeamEvaluator::computeUnifiedRealizedMaterial(const ReplyPassEvaluation & eval) const
    {
        MilliFunds net = 0;
        std::vector<std::uint8_t> cargoCredited(m_local.units.size(), 0);
        for (const auto & actor : eval.actors)
        {
            if (actor.ownShot.target == NO_UNIT || isTerrainTargetId(actor.ownShot.target))
                continue;
            if (!RelativeStockDetail::checkedAdd(net, actor.ownShot.targetCapital) ||
                !RelativeStockDetail::checkedSubtract(net, actor.ownShot.counterCapital))
                return std::nullopt;
            if (actor.ownShot.targetAfter <= 0.0 &&
                actor.ownShot.target >= 0 && actor.ownShot.target < static_cast<int>(m_local.units.size()) &&
                cargoCredited[static_cast<std::size_t>(actor.ownShot.target)] == 0)
            {
                cargoCredited[static_cast<std::size_t>(actor.ownShot.target)] = 1;
                const MilliFunds cargo = m_local.units[static_cast<std::size_t>(actor.ownShot.target)].loadedCargoCost;
                if (cargo > 0 && !RelativeStockDetail::checkedAdd(net, cargo))
                    return std::nullopt;
            }
        }
        for (const auto & shot : eval.shots)
        {
            if (!RelativeStockDetail::checkedAdd(net, shot.counterCapital) ||
                !RelativeStockDetail::checkedSubtract(net, shot.targetCapital))
                return std::nullopt;
            if (shot.hpStepsAfter <= 0 &&
                shot.targetKnowledge >= 0 && shot.targetKnowledge < static_cast<int>(m_local.units.size()) &&
                cargoCredited[static_cast<std::size_t>(shot.targetKnowledge)] == 0)
            {
                cargoCredited[static_cast<std::size_t>(shot.targetKnowledge)] = 1;
                const MilliFunds cargo = m_local.units[static_cast<std::size_t>(shot.targetKnowledge)].loadedCargoCost;
                if (cargo > 0 && !RelativeStockDetail::checkedSubtract(net, cargo))
                    return std::nullopt;
            }
        }
        if (!m_local.ownFire)
        {
            for (const auto & actor : eval.actors)
            {
                if (actor.grantedDamage <= 0 || actor.ownShot.target != NO_UNIT)
                    continue;
                if (actor.actorSlot < 0 || actor.actorSlot >= static_cast<int>(m_problem.actors().size()))
                    continue;
                const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                if (actor.candidateIndex < 0 || actor.candidateIndex >= static_cast<int>(member.candidates.size()))
                    continue;
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                for (const auto & comp : cand.source.bundle.components)
                {
                    if (comp.kind == ComponentKind::Fire && !isTerrainTargetId(comp.fire.targetUnitId))
                    {
                        const MilliFunds cap =
                            (comp.fire.targetReplacementCost * actor.grantedDamage) / UNIT_HP_STEPS;
                        if (cap > 0 && !RelativeStockDetail::checkedAdd(net, cap))
                            return std::nullopt;
                        break;
                    }
                }
            }
        }
        for (const auto & actor : eval.actors)
        {
            if (actor.actorSlot < 0 || actor.actorSlot >= static_cast<int>(m_actorHasSafeStayCapture.size()) ||
                m_actorHasSafeStayCapture[static_cast<std::size_t>(actor.actorSlot)] == 0)
                continue;
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            if (cand.capture.has_value() && cand.destination == cand.origin)
                continue;
            if (m_stockContext.valid() && m_stockField.columnSlotAt(cand.origin) != NO_STOCK_COLUMN)
                continue;
            const int ki = member.knowledgeUnitIndex;
            const int origPts = (ki >= 0 && ki < static_cast<int>(m_knowledge.units().size()))
                ? m_knowledge.units()[static_cast<std::size_t>(ki)].capturePoints : 0;
            const int capRate = (ki >= 0 && ki < static_cast<int>(m_knowledge.units().size()))
                ? m_knowledge.units()[static_cast<std::size_t>(ki)].captureRate : UNIT_HP_STEPS;
            const MilliFunds oneTurnSwing = propertyOneTurnSwingAt(cand.origin);
            const MilliFunds forfeited = (oneTurnSwing * origPts) / std::max(1, capRate);
            if (forfeited > 0 && !RelativeStockDetail::checkedSubtract(net, forfeited))
                return std::nullopt;
        }
        return net;
    }

    F1RetaliationResult UnifiedTeamEvaluator::computeF1RetaliationValue(
        const ReplyPassEvaluation & eval, std::span<const int> vacateKills,
        std::span<const VacateRetaliationStrike> vacateStrikes) const
    {
        F1RetaliationResult res;
        if ((eval.shots.empty() && vacateStrikes.empty()) || (!m_local.weapon && !m_local.weaponSlots))
            return res;
        const bool hasSnap = m_fast && m_fast->evalSnap.activeEval == &eval;
        const std::uint32_t snapGen = hasSnap ? m_fast->evalSnap.gen : 0;
        struct ReadyRetaliator
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            int move{0};
            int minR{1};
            int maxR{1};
            MilliFunds cost{0};
            bool canMoveAndFire{true};
            bool used{false};
        };
        std::vector<ReadyRetaliator> readyUnits;
        std::vector<std::uint8_t> friendlyActorSeen(m_local.units.size(), 0);
        const std::uint32_t occFriendlyGen = nextOccFriendlyGen();
        const auto stampFriendlyOcc = [&](int ki, TilePoint pos) {
            if (pos.x >= 0 && pos.x < m_local.width && pos.y >= 0 && pos.y < m_local.height)
            {
                const std::size_t cIdx = static_cast<std::size_t>(pos.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(pos.x);
                m_occFriendlyGen[cIdx] = occFriendlyGen;
                m_occFriendlyKi[cIdx] = ki;
            }
        };
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            if (ki >= 0 && ki < static_cast<int>(friendlyActorSeen.size()))
                friendlyActorSeen[static_cast<std::size_t>(ki)] = 1;
            if (actor.stepsAfterReply <= 0 || ki < 0 || ki >= static_cast<int>(m_local.units.size()) ||
                std::ranges::find(vacateKills, ki) != vacateKills.end())
                continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            stampFriendlyOcc(ki, cand.destination);
            if (member.stockRow != NO_STOCK_ROW)
                continue;
            const auto & fp = m_local.units[static_cast<std::size_t>(ki)];
            const auto [minR, maxR] = unitAttackRange(ki);
            double hp = static_cast<double>(actor.stepsAfterReply);
            if (hasSnap)
            {
                if (m_fast->evalSnap.realAfterReplyGen[static_cast<std::size_t>(ki)] == snapGen)
                    hp = m_fast->evalSnap.realAfterReplyVal[static_cast<std::size_t>(ki)];
            }
            else if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
            {
                hp = it->second;
            }
            readyUnits.push_back({ki, cand.destination, hp, std::max(0, fp.movement), minR, maxR,
                                  fp.replacementCost, unitCanMoveAndFire(ki), false});
        }
        if (readyUnits.empty())
            return res;
        for (int ki = 0; ki < static_cast<int>(m_local.units.size()); ++ki)
        {
            if (friendlyActorSeen[static_cast<std::size_t>(ki)] != 0)
                continue;
            const auto & fp = m_local.units[static_cast<std::size_t>(ki)];
            if (!fp.present || fp.enemy || fp.tile == INVALID_TILE ||
                std::ranges::find(vacateKills, ki) != vacateKills.end())
                continue;
            double hp = fp.realHp >= 0.0 ? fp.realHp : UNIFIED_HP_STEPS_DOUBLE;
            if (hasSnap)
            {
                if (m_fast->evalSnap.realAfterReplyGen[static_cast<std::size_t>(ki)] == snapGen)
                    hp = m_fast->evalSnap.realAfterReplyVal[static_cast<std::size_t>(ki)];
            }
            else if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
            {
                hp = it->second;
            }
            if (hp > 0.0)
                stampFriendlyOcc(ki, fp.tile);
        }
        std::unordered_map<int, double> enemyRealAfterOwn;
        std::unordered_map<int, MilliFunds> enemyE0CounterCap;
        if (!hasSnap)
        {
            for (const auto & actor : eval.actors)
            {
                if (actor.ownShot.target >= 0)
                {
                    auto [it, ins] = enemyRealAfterOwn.emplace(actor.ownShot.target, actor.ownShot.targetAfter);
                    if (!ins)
                        it->second = std::min(it->second, actor.ownShot.targetAfter);
                }
            }
            for (const ReplyPassShot & s : eval.shots)
            {
                if (s.shooterIndex >= 0 && s.counterCapital > 0)
                    enemyE0CounterCap[s.shooterIndex] += s.counterCapital;
            }
        }
        const auto exactEnemyHpAfterReply = [&](int e, const CombatPawn & ep) -> double {
            double hpE = ep.realHp >= 0.0
                ? ep.realHp
                : (e < static_cast<int>(m_knowledge.units().size())
                       ? static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(e)].hpRounded)
                       : UNIFIED_HP_STEPS_DOUBLE);
            if (hasSnap)
            {
                const std::size_t u = static_cast<std::size_t>(e);
                if (m_fast->evalSnap.enemyRealAfterOwnGen[u] == snapGen)
                    hpE = std::min(hpE, std::max(0.0, m_fast->evalSnap.enemyRealAfterOwnVal[u]));
                else if (m_fast->evalSnap.enemyAfterOwnGen[u] == snapGen)
                    hpE = std::min(hpE, static_cast<double>(m_fast->evalSnap.enemyAfterOwnVal[u]));
                if (m_fast->evalSnap.enemyE0CounterCapGen[u] == snapGen && ep.replacementCost > 0)
                {
                    const double ctrHp =
                        static_cast<double>(m_fast->evalSnap.enemyE0CounterCapVal[u]) * UNIFIED_HP_STEPS_DOUBLE /
                        static_cast<double>(ep.replacementCost);
                    hpE = std::max(0.0, hpE - ctrHp);
                }
                if (m_fast->evalSnap.enemyReplyHpGen[u] == snapGen)
                {
                    const int repHp = m_fast->evalSnap.enemyReplyHpVal[u];
                    hpE = repHp <= 0 ? 0.0 : std::min(hpE, static_cast<double>(repHp));
                }
                return hpE;
            }
            if (const auto itReal = enemyRealAfterOwn.find(e); itReal != enemyRealAfterOwn.end())
                hpE = std::min(hpE, std::max(0.0, itReal->second));
            else if (const auto itOwn = eval.enemyAfterOwn.find(e); itOwn != eval.enemyAfterOwn.end())
                hpE = std::min(hpE, static_cast<double>(itOwn->second));
            if (const auto itCtr = enemyE0CounterCap.find(e); itCtr != enemyE0CounterCap.end() && ep.replacementCost > 0)
            {
                const double ctrHp =
                    static_cast<double>(itCtr->second) * UNIFIED_HP_STEPS_DOUBLE / static_cast<double>(ep.replacementCost);
                hpE = std::max(0.0, hpE - ctrHp);
            }
            if (const auto itRep = eval.enemyReplyHp.find(e); itRep != eval.enemyReplyHp.end())
                hpE = itRep->second <= 0 ? 0.0 : std::min(hpE, static_cast<double>(itRep->second));
            return hpE;
        };
        struct LiveEnemyE1
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            int grid{-1};
            int move{0};
            int minR{1};
            int maxR{1};
            bool canMoveAndFire{true};
            MilliFunds cost{0};
        };
        std::vector<LiveEnemyE1> liveEnemiesE1;
        liveEnemiesE1.reserve(m_local.units.size());
        const std::uint32_t occEnemyGen = nextOccEnemyGen();
        for (int e = 0; e < static_cast<int>(m_local.units.size()); ++e)
        {
            const auto & ep = m_local.units[static_cast<std::size_t>(e)];
            if (!ep.present || !ep.enemy)
                continue;
            const double hpE = exactEnemyHpAfterReply(e, ep);
            if (hpE <= 0.0)
                continue;
            TilePoint ePos = (e < static_cast<int>(eval.combatLocations.size()) &&
                              eval.combatLocations[static_cast<std::size_t>(e)] != INVALID_TILE)
                ? eval.combatLocations[static_cast<std::size_t>(e)]
                : ep.tile;
            if (hasSnap)
            {
                const std::size_t u = static_cast<std::size_t>(e);
                if (m_fast->evalSnap.enemyFiredGen[u] == snapGen &&
                    m_fast->evalSnap.enemyFirstValidFiringTile[u] != INVALID_TILE)
                    ePos = m_fast->evalSnap.enemyFirstValidFiringTile[u];
            }
            else
            {
                for (const auto & s : eval.shots)
                {
                    if (s.shooterIndex == e && s.firingTile != INVALID_TILE)
                    {
                        ePos = s.firingTile;
                        break;
                    }
                }
            }
            if (ePos.x >= 0 && ePos.x < m_local.width && ePos.y >= 0 && ePos.y < m_local.height)
            {
                const std::size_t cIdx = static_cast<std::size_t>(ePos.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(ePos.x);
                m_occEnemyGen[cIdx] = occEnemyGen;
                m_occEnemyKi[cIdx] = e;
                const auto [eMinR, eMaxR] = unitAttackRange(e);
                const bool eHasWeapons = e < static_cast<int>(m_knowledge.units().size())
                    ? m_knowledge.units()[static_cast<std::size_t>(e)].hasWeapons
                    : ep.hasNativeWeapon;
                if (eHasWeapons && eMaxR > 0)
                {
                    liveEnemiesE1.push_back(LiveEnemyE1{
                        .ki = e, .pos = ePos, .hp = hpE, .grid = pawnTravelGrid(ep),
                        .move = std::max(0, ep.movement), .minR = eMinR, .maxR = eMaxR,
                        .canMoveAndFire = unitCanMoveAndFire(e), .cost = ep.replacementCost,
                    });
                }
            }
        }

        std::vector<MilliFunds> e0RealizedByShooter(m_local.units.size(), 0);
        std::vector<int> capperShooters;
        for (const auto & s : eval.shots)
        {
            if (s.shooterIndex < 0 || s.shooterIndex >= static_cast<int>(e0RealizedByShooter.size()))
                continue;
            const MilliFunds realizedStake = std::max<MilliFunds>(0, s.targetCapital - s.counterCapital);
            if (realizedStake > 0)
                RelativeStockDetail::checkedAdd(e0RealizedByShooter[static_cast<std::size_t>(s.shooterIndex)], realizedStake);
            bool isCapTarget = false;
            if (s.target < eval.actors.size())
            {
                const auto & act = eval.actors[s.target];
                if (act.actorSlot >= 0 && act.actorSlot < static_cast<int>(m_problem.actors().size()))
                {
                    const auto & mem = m_problem.actors()[static_cast<std::size_t>(act.actorSlot)];
                    if (act.candidateIndex >= 0 && act.candidateIndex < static_cast<int>(mem.candidates.size()) &&
                        mem.candidates[static_cast<std::size_t>(act.candidateIndex)].capture.has_value())
                    {
                        isCapTarget = true;
                    }
                }
            }
            else
            {
                const std::size_t obsIdx = s.target - eval.actors.size();
                if (obsIdx < m_local.observedDefenders.size())
                {
                    const auto & obs = m_local.observedDefenders[obsIdx];
                    if (obs.knowledgeIndex >= 0 && obs.knowledgeIndex < static_cast<int>(m_knowledge.units().size()) &&
                        m_knowledge.units()[static_cast<std::size_t>(obs.knowledgeIndex)].capturePoints > 0)
                    {
                        isCapTarget = true;
                    }
                }
            }
            if (isCapTarget && std::ranges::find(capperShooters, s.shooterIndex) == capperShooters.end())
                capperShooters.push_back(s.shooterIndex);
        }

        std::vector<TilePoint> claimedF1Squares;
        std::vector<std::uint8_t> shooterRemHpSet(m_local.units.size(), 0);
        std::vector<double> shooterRemHpVal(m_local.units.size(), 0.0);
        // Exact E1 counter-exposure for a direct F1 retaliator stepping onto adj from all other living enemies.
        const auto computeE1CounterExposure = [&](int retKi, TilePoint adj, double rHpAfter, MilliFunds rCost,
                                                  int targetEnemyKi, MilliFunds abortThreshold) -> MilliFunds {
            if (rHpAfter <= 0.0 || rCost <= 0 || liveEnemiesE1.empty())
                return 0;
            const TerrainDefenseRule rDef = m_local.defense ? m_local.defense(retKi, adj) : TerrainDefenseRule{};
            struct E1Strike
            {
                int enemyKi{NO_UNIT};
                double hit{0.0};
                double rawHit{0.0};
                double counterBase{0.0};
                MilliFunds enemyCost{0};
                double enemyHp{0.0};
                TilePoint fireSq{INVALID_TILE};
                TilePoint enemyPos{INVALID_TILE};
                MilliFunds approxNet{0};
            };
            std::vector<E1Strike> strikes;
            for (const auto & oe : liveEnemiesE1)
            {
                if (oe.ki == targetEnemyKi)
                    continue;
                double oeHp = oe.hp;
                if (shooterRemHpSet[static_cast<std::size_t>(oe.ki)] != 0)
                    oeHp = std::min(oeHp, shooterRemHpVal[static_cast<std::size_t>(oe.ki)]);
                if (oeHp <= 0.0)
                    continue;
                TilePoint bestSq = INVALID_TILE;
                double baseD = 0.0;
                int fireDist = 1;
                bool consumesMeleeSq = false;
                if (!oe.canMoveAndFire)
                {
                    const int d = manhattanDistance(oe.pos, adj);
                    if (d < oe.minR || d > oe.maxR)
                        continue;
                    baseD = maxWeaponBaseDamage(oe.ki, retKi, d);
                    if (baseD <= 0.0)
                        continue;
                    bestSq = oe.pos;
                    fireDist = d;
                }
                else if (oe.maxR > 1)
                {
                    if (attackRingPathCost(oe.ki, oe.pos, adj, oe.minR, oe.maxR) > oe.move)
                        continue;
                    fireDist = std::clamp(manhattanDistance(oe.pos, adj), oe.minR, oe.maxR);
                    baseD = maxWeaponBaseDamage(oe.ki, retKi, fireDist);
                    if (baseD <= 0.0)
                        continue;
                    bestSq = oe.pos;
                }
                else
                {
                    if (oe.grid < 0 || oe.grid >= static_cast<int>(m_local.grids.size()))
                        continue;
                    const int minStep = gridMinStepCost(oe.grid);
                    if (minStep >= 1 && std::max(0, manhattanDistance(oe.pos, adj) - 1) * minStep > oe.move)
                        continue;
                    baseD = maxWeaponBaseDamage(oe.ki, retKi, 1);
                    if (baseD <= 0.0)
                        continue;
                    int bestCost = UNIFIED_UNREACHABLE_COST;
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        const StepVector sv = entryStep(dir);
                        const TilePoint sq{adj.x + sv.dx, adj.y + sv.dy};
                        if (sq.x < 0 || sq.x >= m_local.width || sq.y < 0 || sq.y >= m_local.height)
                            continue;
                        const int mc = gridTileDistance(oe.grid, oe.pos, sq, false);
                        if (mc <= oe.move && mc < bestCost)
                        {
                            bestCost = mc;
                            bestSq = sq;
                        }
                    }
                    if (bestSq == INVALID_TILE)
                        continue;
                    consumesMeleeSq = true;
                }
                const double rawH = terrainReducedDamage(rDef, baseD, oeHp, ceilHpSteps(rHpAfter));
                const double hit = engineShotDamage(rawH);
                if (hit <= 0.0)
                    continue;
                const double rNext = engineHpAfterReply(rHpAfter, hit);
                const MilliFunds rLossE1 = combatCapitalLoss(rCost, rHpAfter, rNext);
                const double ctrBase = (rNext > 0.0 && unitCanCounterAtDistance(retKi, fireDist))
                    ? maxWeaponBaseDamage(retKi, oe.ki, fireDist) : 0.0;
                MilliFunds ctrLoss = 0;
                if (ctrBase > 0.0)
                {
                    const TerrainDefenseRule oDef = m_local.defense ? m_local.defense(oe.ki, bestSq) : TerrainDefenseRule{};
                    const double rawC = sameActionCounterDamage(oDef, ctrBase, rHpAfter, rawH, ceilHpSteps(oeHp));
                    ctrLoss = combatCapitalLoss(oe.cost, oeHp, engineHpAfterReply(oeHp, engineShotDamage(rawC)));
                }
                if (rLossE1 > ctrLoss)
                {
                    strikes.push_back(E1Strike{
                        .enemyKi = oe.ki, .hit = hit, .rawHit = rawH, .counterBase = ctrBase,
                        .enemyCost = oe.cost, .enemyHp = oeHp,
                        .fireSq = consumesMeleeSq ? bestSq : INVALID_TILE,
                        .enemyPos = bestSq,
                        .approxNet = rLossE1 - ctrLoss,
                    });
                }
            }
            if (strikes.empty())
                return 0;
            std::ranges::sort(strikes, [](const E1Strike & a, const E1Strike & b) {
                return std::tuple{a.approxNet, a.enemyKi} > std::tuple{b.approxNet, b.enemyKi};
            });
            std::vector<TilePoint> usedSq;
            double remHp = rHpAfter;
            MilliFunds totalE1Loss = 0;
            for (const auto & st : strikes)
            {
                if (remHp <= 0.0)
                    break;
                if (st.fireSq != INVALID_TILE && std::ranges::find(usedSq, st.fireSq) != usedSq.end())
                    continue;
                const double rNext = engineHpAfterReply(remHp, st.hit);
                const MilliFunds rLossE1 = combatCapitalLoss(rCost, remHp, rNext);
                MilliFunds ctrLoss = 0;
                if (st.counterBase > 0.0 && rNext > 0.0)
                {
                    const TilePoint defTile = st.fireSq != INVALID_TILE ? st.fireSq : st.enemyPos;
                    const TerrainDefenseRule oDef = (m_local.defense && defTile != INVALID_TILE)
                        ? m_local.defense(st.enemyKi, defTile) : TerrainDefenseRule{};
                    const double rawC = sameActionCounterDamage(
                        oDef, st.counterBase, remHp, st.rawHit, ceilHpSteps(st.enemyHp));
                    ctrLoss = combatCapitalLoss(
                        st.enemyCost, st.enemyHp, engineHpAfterReply(st.enemyHp, engineShotDamage(rawC)));
                }
                if (rLossE1 > ctrLoss)
                {
                    RelativeStockDetail::checkedAdd(totalE1Loss, rLossE1 - ctrLoss);
                    if (totalE1Loss >= abortThreshold)
                        return totalE1Loss;
                    remHp = rNext;
                    if (st.fireSq != INVALID_TILE)
                        usedSq.push_back(st.fireSq);
                }
            }
            return totalE1Loss;
        };
        const auto retaliateAgainst = [&](int e, TilePoint firingTile, MilliFunds & remRealized) {
            if (e < 0 || e >= static_cast<int>(m_local.units.size()) || firingTile == INVALID_TILE)
                return;
            const auto & ep = m_local.units[static_cast<std::size_t>(e)];
            if (!ep.present || !ep.enemy || ep.replacementCost <= 0)
                return;
            const std::size_t eIdx = static_cast<std::size_t>(e);
            if (shooterRemHpSet[eIdx] == 0)
            {
                shooterRemHpSet[eIdx] = 1;
                shooterRemHpVal[eIdx] = exactEnemyHpAfterReply(e, ep);
            }
            double & shooterHp = shooterRemHpVal[eIdx];
            if (shooterHp <= 0.0)
                return;

            const TerrainDefenseRule eDef = m_local.defense
                ? m_local.defense(e, firingTile) : TerrainDefenseRule{};
            int bestIdx = -1;
            MilliFunds bestNet = 0;
            double bestAfterE = shooterHp;
            TilePoint bestMeleeSq = INVALID_TILE;
            for (std::size_t ri = 0; ri < readyUnits.size(); ++ri)
            {
                const auto & r = readyUnits[ri];
                if (r.used)
                    continue;
                const double baseDmg = maxWeaponBaseDamage(r.ki, e, r.minR);
                if (baseDmg <= 0.0)
                    continue;
                if (!r.canMoveAndFire)
                {
                    const int dist = manhattanDistance(r.pos, firingTile);
                    if (dist < r.minR || dist > r.maxR)
                        continue;
                    // Exclude a blind-spot indirect retaliator when direct shooter e can strike inside r's blind spot on E0 for greater gain.
                    if (r.minR > 1)
                    {
                        const auto [eMinR, eMaxR] = unitAttackRange(e);
                        if (eMinR <= 1 && unitCanMoveAndFire(e) && ep.movement > 0)
                        {
                            const double eOnRBase = maxWeaponBaseDamage(e, r.ki, 1);
                            if (eOnRBase > 0.0 &&
                                canEnemyReachAttackOccupied(e, ep.tile, r.pos, ep.movement, 1, 1, occFriendlyGen))
                            {
                                double ePreReplyHp = ep.realHp >= 0.0
                                    ? ep.realHp
                                    : (e < static_cast<int>(m_knowledge.units().size())
                                           ? static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(e)].hpRounded)
                                           : UNIFIED_HP_STEPS_DOUBLE);
                                if (const auto itOwn = eval.enemyAfterOwn.find(e); itOwn != eval.enemyAfterOwn.end())
                                    ePreReplyHp = static_cast<double>(itOwn->second);
                                if (ePreReplyHp > 0.0)
                                {
                                    const TerrainDefenseRule rDef = m_local.defense
                                        ? m_local.defense(r.ki, r.pos) : TerrainDefenseRule{};
                                    const double rawOnR = terrainReducedDamage(rDef, eOnRBase, ePreReplyHp, ceilHpSteps(r.hp));
                                    const double hitOnR = engineShotDamage(rawOnR);
                                    const double rAfterE = engineHpAfterReply(r.hp, hitOnR);
                                    const MilliFunds eLossOnR = combatCapitalLoss(r.cost, r.hp, rAfterE);
                                    if (eLossOnR > remRealized)
                                        continue;
                                }
                            }
                        }
                    }
                    const double rawHit = terrainReducedDamage(eDef, baseDmg, r.hp, ceilHpSteps(shooterHp));
                    const double hit = engineShotDamage(rawHit);
                    if (hit <= 0.0)
                        continue;
                    const double eAfter = engineHpAfterReply(shooterHp, hit);
                    const MilliFunds eLoss = combatCapitalLoss(ep.replacementCost, shooterHp, eAfter);
                    MilliFunds rLoss = 0;
                    if (eAfter > 0.0 && unitCanCounterAtDistance(e, dist))
                    {
                        const double cBase = maxWeaponBaseDamage(e, r.ki, dist);
                        if (cBase > 0.0)
                        {
                            const TerrainDefenseRule rDef = m_local.defense
                                ? m_local.defense(r.ki, r.pos) : TerrainDefenseRule{};
                            const double rawC = sameActionCounterDamage(rDef, cBase, shooterHp, rawHit, ceilHpSteps(r.hp));
                            rLoss = combatCapitalLoss(r.cost, r.hp, engineHpAfterReply(r.hp, engineShotDamage(rawC)));
                        }
                    }
                    const MilliFunds net = eLoss - rLoss;
                    if (net > bestNet)
                    {
                        bestNet = net;
                        bestIdx = static_cast<int>(ri);
                        bestAfterE = eAfter;
                        bestMeleeSq = INVALID_TILE;
                    }
                    continue;
                }
                if (r.maxR > 1)
                {
                    if (!canFriendlyReachAttackOccupied(r.ki, r.pos, firingTile, r.move, r.minR, r.maxR, occEnemyGen))
                        continue;
                    const double rawHit = terrainReducedDamage(eDef, baseDmg, r.hp, ceilHpSteps(shooterHp));
                    const double hit = engineShotDamage(rawHit);
                    if (hit <= 0.0)
                        continue;
                    const double eAfter = engineHpAfterReply(shooterHp, hit);
                    const MilliFunds eLoss = combatCapitalLoss(ep.replacementCost, shooterHp, eAfter);
                    const int fireDist = std::clamp(manhattanDistance(r.pos, firingTile), r.minR, r.maxR);
                    MilliFunds rLoss = 0;
                    if (eAfter > 0.0 && unitCanCounterAtDistance(e, fireDist))
                    {
                        const double cBase = maxWeaponBaseDamage(e, r.ki, fireDist);
                        if (cBase > 0.0)
                        {
                            const TerrainDefenseRule rDef = m_local.defense
                                ? m_local.defense(r.ki, r.pos) : TerrainDefenseRule{};
                            const double rawC = sameActionCounterDamage(rDef, cBase, shooterHp, rawHit, ceilHpSteps(r.hp));
                            rLoss = combatCapitalLoss(r.cost, r.hp, engineHpAfterReply(r.hp, engineShotDamage(rawC)));
                        }
                    }
                    const MilliFunds net = eLoss - rLoss;
                    if (net > bestNet)
                    {
                        bestNet = net;
                        bestIdx = static_cast<int>(ri);
                        bestAfterE = eAfter;
                        bestMeleeSq = INVALID_TILE;
                    }
                    continue;
                }
                const double rawHit = terrainReducedDamage(eDef, baseDmg, r.hp, ceilHpSteps(shooterHp));
                const double hit = engineShotDamage(rawHit);
                if (hit <= 0.0)
                    continue;
                const double eAfter = engineHpAfterReply(shooterHp, hit);
                const MilliFunds eLoss = combatCapitalLoss(ep.replacementCost, shooterHp, eAfter);
                // Exact branch-and-bound: rLoss >= 0 and e1Exposure >= 0 so net <= eLoss.
                if (r.cost >= 0 && eLoss <= bestNet)
                    continue;
                const double cBase = (eAfter > 0.0 && unitCanCounterAtDistance(e, 1))
                    ? maxWeaponBaseDamage(e, r.ki, 1) : 0.0;
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector step = entryStep(dir);
                    const TilePoint adj{firingTile.x + step.dx, firingTile.y + step.dy};
                    if (adj.x < 0 || adj.x >= m_local.width || adj.y < 0 || adj.y >= m_local.height)
                        continue;
                    if (std::ranges::find(claimedF1Squares, adj) != claimedF1Squares.end())
                        continue;
                    const std::size_t aIdx =
                        static_cast<std::size_t>(adj.y) * static_cast<std::size_t>(m_local.width) +
                        static_cast<std::size_t>(adj.x);
                    if (m_occFriendlyGen[aIdx] == occFriendlyGen && adj != r.pos)
                        continue;
                    if (!canFriendlyReachFiringSquare(r.ki, r.pos, adj, r.move, occEnemyGen))
                        continue;
                    MilliFunds rLoss = 0;
                    double rAfterCtr = r.hp;
                    if (cBase > 0.0)
                    {
                        const TerrainDefenseRule rDef = m_local.defense
                            ? m_local.defense(r.ki, adj) : TerrainDefenseRule{};
                        const double rawC = sameActionCounterDamage(
                            rDef, cBase, shooterHp, rawHit, ceilHpSteps(r.hp));
                        rAfterCtr = engineHpAfterReply(r.hp, engineShotDamage(rawC));
                        rLoss = combatCapitalLoss(r.cost, r.hp, rAfterCtr);
                    }
                    const MilliFunds preExposureMargin = eLoss - rLoss - bestNet;
                    if (preExposureMargin <= 0)
                        continue;
                    const MilliFunds e1Exposure = computeE1CounterExposure(
                        r.ki, adj, rAfterCtr, r.cost, e, preExposureMargin);
                    const MilliFunds net = eLoss - rLoss - e1Exposure;
                    if (net > bestNet)
                    {
                        bestNet = net;
                        bestIdx = static_cast<int>(ri);
                        bestAfterE = eAfter;
                        bestMeleeSq = adj;
                    }
                }
            }
            if (bestIdx >= 0 && bestNet > 0)
            {
                const int retKi = readyUnits[static_cast<std::size_t>(bestIdx)].ki;
                const TilePoint retDest = bestMeleeSq != INVALID_TILE
                    ? bestMeleeSq : readyUnits[static_cast<std::size_t>(bestIdx)].pos;
                readyUnits[static_cast<std::size_t>(bestIdx)].used = true;
                if (bestMeleeSq != INVALID_TILE)
                    claimedF1Squares.push_back(bestMeleeSq);
                RelativeStockDetail::checkedAdd(res.total, bestNet);
                res.executedEnemyAfterF1[e] = bestAfterE;
                res.executedUsedFriendlies.push_back(retKi);
                res.executedFriendlyNextPos[retKi] = retDest;

                // Deterrence conservation: abstention yields 0 net material, never positive bait profit.
                if (bestNet <= remRealized)
                {
                    remRealized -= bestNet;
                    shooterHp = bestAfterE;
                    res.enemyAfterF1[e] = bestAfterE;
                    res.usedFriendlies.push_back(retKi);
                    res.friendlyNextPos[retKi] = retDest;
                    RelativeStockDetail::checkedAdd(res.minimaxTotal, bestNet);
                }
                else
                {
                    if (std::ranges::find(res.deterredShooters, e) == res.deterredShooters.end())
                        res.deterredShooters.push_back(e);
                    if (std::ranges::find(capperShooters, e) != capperShooters.end() &&
                        std::ranges::find(res.deterredCapShooters, e) == res.deterredCapShooters.end())
                    {
                        res.deterredCapShooters.push_back(e);
                    }
                    RelativeStockDetail::checkedAdd(res.deterredF1NetByShooter[e], bestNet);
                    if (remRealized > 0)
                    {
                        RelativeStockDetail::checkedAdd(res.deterredE0RealizedByShooter[e], remRealized);
                        RelativeStockDetail::checkedAdd(res.minimaxTotal, remRealized);
                    }
                    res.deterredRetaliatorByShooter[e] = retKi;
                    res.deterredRetDestByShooter[e] = retDest;
                    remRealized = 0;
                }
            }
        };
        for (const auto & shot : eval.shots)
        {
            if (shot.shooterIndex < 0 || shot.shooterIndex >= static_cast<int>(e0RealizedByShooter.size()))
                continue;
            retaliateAgainst(shot.shooterIndex, shot.firingTile,
                             e0RealizedByShooter[static_cast<std::size_t>(shot.shooterIndex)]);
        }
        res.shotsMinimaxTotal = res.minimaxTotal;
        for (const auto & vs : vacateStrikes)
        {
            if (vs.attackerKi < 0 || vs.netGain <= 0)
                continue;
            MilliFunds vRealized = vs.netGain;
            retaliateAgainst(vs.attackerKi, vs.firingTile, vRealized);
        }
        return res;
    }

    MilliFunds UnifiedTeamEvaluator::computeRepairValue(const ReplyPassEvaluation & eval,
                                  std::span<const int> vacateKills,
                                  std::span<const int> deterredShooters) const
    {
        const int horizon = std::max(1, m_stockField.horizonTurns());
        const bool zeroFactoryMap = m_friendlyFactories.empty();
        const bool hasSnap = m_fast && m_fast->evalSnap.activeEval == &eval;
        const std::uint32_t snapGen = hasSnap ? m_fast->evalSnap.gen : 0;
        const bool hasRepairMaskGrid = m_fast && !m_fast->propRepairMaskByCell.empty() &&
            m_local.width > 0 && m_local.height > 0;
        struct CapturingRepairPad
        {
            TilePoint tile{INVALID_TILE};
            int turnsUntilOwned{0};
            qint32 repairTypeMask{0};
        };
        struct SupportAllActionRec
        {
            int ki{NO_UNIT};
            TilePoint dest{INVALID_TILE};
            MilliFunds fundsCost{0};
            bool refillsFuel{false};
            bool refillsAmmo{false};
        };
        struct SupportSingleActionRec
        {
            int ki{NO_UNIT};
            int partnerKi{NO_UNIT};
            TilePoint targetTile{INVALID_TILE};
            int healSteps{0};
            MilliFunds fundsCost{0};
            bool refillsFuel{false};
            bool refillsAmmo{false};
        };
        std::vector<CapturingRepairPad> capturingPads;
        std::vector<SupportAllActionRec> supportAllActions;
        std::vector<SupportSingleActionRec> supportSingleActions;
        std::vector<std::pair<int, TilePoint>> autoRationUnits;
        std::vector<std::uint8_t> actorSeen;
        std::vector<TilePoint> actorDestByKi;
        std::vector<double> actorHpAfterByKi;
        std::vector<int> actorMoveFuelByKi;
        std::vector<std::uint8_t> actorLoadingByKi;
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            if (std::ranges::find(vacateKills, ki) != vacateKills.end())
                continue;
            double detHp = 0.0;
            const bool restored = isOnlyHitByDeterred(eval, ki, deterredShooters, detHp);
            if (!restored && actor.stepsAfterReply <= 0)
                continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            if (ki >= 0 && static_cast<std::size_t>(ki) < m_local.units.size())
            {
                const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
                if (const auto * comp = singleComponentOf(cand.source.bundle);
                    comp != nullptr && comp->kind == ComponentKind::Service)
                {
                    if (comp->service.serviceKind == ServiceActionKind::SupportAll)
                    {
                        supportAllActions.push_back(SupportAllActionRec{
                            .ki = ki,
                            .dest = cand.destination,
                            .fundsCost = comp->service.repairFundsCost,
                            .refillsFuel = comp->service.refillsFuel,
                            .refillsAmmo = comp->service.refillsAmmo,
                        });
                    }
                    else if (comp->service.serviceKind == ServiceActionKind::SupportSingle)
                    {
                        supportSingleActions.push_back(SupportSingleActionRec{
                            .ki = ki,
                            .partnerKi = comp->service.partnerKnowledgeIndex,
                            .targetTile = comp->service.supportTargetTile,
                            .healSteps = comp->service.repairHealSteps,
                            .fundsCost = comp->service.repairFundsCost,
                            .refillsFuel = comp->service.refillsFuel,
                            .refillsAmmo = comp->service.refillsAmmo,
                        });
                    }
                }
                if (pawn.autoRation && !isTransportLoadBundle(cand.source.bundle))
                    autoRationUnits.emplace_back(ki, cand.destination);
            }
            if (!cand.capture.has_value())
                continue;
            if (hasRepairMaskGrid &&
                cand.destination.x >= 0 && cand.destination.x < m_local.width &&
                cand.destination.y >= 0 && cand.destination.y < m_local.height)
            {
                const std::size_t cIdx =
                    static_cast<std::size_t>(cand.destination.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(cand.destination.x);
                const std::int32_t mask = m_fast->propRepairMaskByCell[cIdx];
                if (mask >= 0 && (m_local.canRepairOnTerrain || mask != 0))
                    capturingPads.push_back({cand.destination, std::max(0, cand.capture->turnsUntilOwned), mask});
            }
            else
            {
                for (const auto & prop : m_properties)
                {
                    if (TilePoint{prop.x, prop.y} == cand.destination &&
                        (m_local.canRepairOnTerrain || prop.repairTypeMask != 0))
                    {
                        capturingPads.push_back({cand.destination, std::max(0, cand.capture->turnsUntilOwned), prop.repairTypeMask});
                        break;
                    }
                }
            }
        }
        bool anyNonActorAutoRationOrFuel = false;
        for (int uKi = 0; uKi < static_cast<int>(m_local.units.size()); ++uKi)
        {
            const auto & up = m_local.units[static_cast<std::size_t>(uKi)];
            if (up.present && !up.enemy && (up.autoRation || (up.maxFuel > 0 && up.dailyFuelCost > 0)))
            {
                anyNonActorAutoRationOrFuel = true;
                break;
            }
        }
        const bool trackSupportState =
            !supportAllActions.empty() || !supportSingleActions.empty() ||
            !autoRationUnits.empty() || anyNonActorAutoRationOrFuel;
        if (trackSupportState)
        {
            actorSeen.assign(m_unitCount, 0);
            actorDestByKi.assign(m_unitCount, INVALID_TILE);
            actorHpAfterByKi.assign(m_unitCount, 0.0);
            actorMoveFuelByKi.assign(m_unitCount, 0);
            actorLoadingByKi.assign(m_unitCount, 0);
            for (const auto & actor : eval.actors)
            {
                const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const int ki = member.knowledgeUnitIndex;
                if (ki < 0 || static_cast<std::size_t>(ki) >= m_unitCount)
                    continue;
                const std::size_t u = static_cast<std::size_t>(ki);
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                actorSeen[u] = 1;
                actorDestByKi[u] = cand.destination;
                actorMoveFuelByKi[u] = cand.source.movementFuelCost >= 0
                    ? cand.source.movementFuelCost : std::max(0, cand.source.movementCost);
                if (isTransportLoadBundle(cand.source.bundle))
                    actorLoadingByKi[u] = 1;
                double detHp = 0.0;
                const bool restored = isOnlyHitByDeterred(eval, ki, deterredShooters, detHp);
                const bool dead = (!restored && actor.stepsAfterReply <= 0) ||
                    std::ranges::find(vacateKills, ki) != vacateKills.end();
                if (!dead)
                {
                    double hpA = restored ? detHp : static_cast<double>(actor.stepsAfterReply);
                    if (!restored)
                    {
                        if (hasSnap && m_fast->evalSnap.realAfterReplyGen[u] == snapGen)
                            hpA = m_fast->evalSnap.realAfterReplyVal[u];
                        else if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                            hpA = it->second;
                    }
                    actorHpAfterByKi[u] = std::max(0.0, hpA);
                }
            }
            for (int uKi = 0; uKi < static_cast<int>(m_local.units.size()); ++uKi)
            {
                const std::size_t u = static_cast<std::size_t>(uKi);
                if (actorSeen[u] != 0)
                    continue;
                const auto & up = m_local.units[u];
                if (up.present && !up.enemy && up.autoRation && up.tile != INVALID_TILE)
                    autoRationUnits.emplace_back(uKi, up.tile);
            }
        }
        const auto queryRepairDistAt = [&](int ki, TilePoint dest, bool & canHealAtDestOut) -> int {
            canHealAtDestOut = false;
            int minDist = UNIFIED_UNREACHABLE_COST;
            if (m_friendlyRepairSites.empty())
                return minDist;
            if (ki >= 0 && ki < static_cast<int>(m_repairPathDistByKi.size()) &&
                dest.x >= 0 && dest.x < m_local.width &&
                dest.y >= 0 && dest.y < m_local.height)
            {
                const auto * distVec = m_repairPathDistByKi[static_cast<std::size_t>(ki)];
                const auto * maskVec = m_repairSiteMaskByKi[static_cast<std::size_t>(ki)];
                if (distVec != nullptr && maskVec != nullptr)
                {
                    const std::size_t cIdx =
                        static_cast<std::size_t>(dest.y) * static_cast<std::size_t>(m_local.width) +
                        static_cast<std::size_t>(dest.x);
                    if (cIdx < maskVec->size() && (*maskVec)[cIdx] != 0)
                    {
                        canHealAtDestOut = true;
                        return 0;
                    }
                    if (cIdx < distVec->size() && (*distVec)[cIdx] < std::numeric_limits<std::int32_t>::max())
                        return (*distVec)[cIdx];
                }
                return minDist;
            }
            for (const TilePoint site : m_friendlyRepairSites)
            {
                if (m_local.canRepairOnTerrain && !m_local.canRepairOnTerrain(ki, site))
                    continue;
                if (site == dest)
                {
                    canHealAtDestOut = true;
                    return 0;
                }
                minDist = std::min(minDist, tilePathDistance(ki, dest, site, false));
            }
            return minDist;
        };
        const auto isFuelRefilledBySupport = [&](int targetKi, TilePoint targetPos) -> bool {
            for (const auto & sa : supportAllActions)
            {
                if (sa.ki != targetKi && sa.refillsFuel && manhattanDistance(sa.dest, targetPos) == 1)
                    return true;
            }
            for (const auto & ss : supportSingleActions)
            {
                if (ss.ki != targetKi && ss.refillsFuel &&
                    (ss.partnerKi == targetKi || (ss.partnerKi == NO_UNIT && ss.targetTile == targetPos)))
                    return true;
            }
            for (const auto & [rKi, rPos] : autoRationUnits)
            {
                if (rKi != targetKi && manhattanDistance(rPos, targetPos) == 1)
                    return true;
            }
            return false;
        };
        const auto isFuelDoomedAt = [&](const CombatPawn & pawn, int moveFuel, int minRepairDist) -> bool {
            const int move = std::max(1, pawn.movement);
            const int fuelAfterMove = pawn.fuel - moveFuel;
            const int fuelNextTurn = fuelAfterMove - pawn.dailyFuelCost;
            if (fuelNextTurn < 0)
                return true;
            if (minRepairDist < UNIFIED_UNREACHABLE_COST)
            {
                const int turnsHome = std::max(1, (minRepairDist + move - 1) / move);
                const int minDaily = std::max(0, pawn.dailyFuelCost - (pawn.isStealthed ? pawn.stealthFuelExtra : 0));
                const int requiredToReturn = minRepairDist + std::max(0, turnsHome - 1) * minDaily;
                return fuelNextTurn < requiredToReturn;
            }
            return fuelNextTurn <= pawn.dailyFuelCost;
        };
        std::vector<std::uint8_t> unitWasFuelDoomedWithoutSupport;
        if (trackSupportState)
            unitWasFuelDoomedWithoutSupport.assign(m_unitCount, 0);
        MilliFunds total = 0;
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            if (ki < 0 || ki >= static_cast<int>(m_local.units.size()) ||
                ki >= static_cast<int>(m_knowledge.units().size()))
                continue;
            const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
            const MilliFunds cost = pawn.replacementCost;
            if (cost <= 0)
                continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            MilliFunds embodiedCap = 0;
            if (!zeroFactoryMap)
            {
                const std::size_t slotIdx = static_cast<std::size_t>(actor.actorSlot);
                if (m_fast && slotIdx < m_fast->actorEmbodiedCap.size() &&
                    cand.source.bundle.origin == m_fast->actorOrigin[slotIdx])
                {
                    embodiedCap = m_fast->actorEmbodiedCap[slotIdx];
                }
                else
                {
                    const int deployTurns = deployTurnsFromFactory(ki, cand.source.bundle.origin);
                    embodiedCap = (cost * deployTurns) / horizon;
                }
            }
            const double hpStartReal = pawn.realHp >= 0.0
                ? pawn.realHp
                : static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(ki)].hpRounded);
            double preDeterredHp = -1.0;
            const bool hitOnlyByDeterred = isOnlyHitByDeterred(eval, ki, deterredShooters, preDeterredHp);
            const bool dead = (!hitOnlyByDeterred && actor.stepsAfterReply <= 0) ||
                std::ranges::find(vacateKills, ki) != vacateKills.end();
            double hpAfter = 0.0;
            if (!dead)
            {
                hpAfter = hitOnlyByDeterred ? preDeterredHp : static_cast<double>(actor.stepsAfterReply);
                if (!hitOnlyByDeterred)
                {
                    if (hasSnap)
                    {
                        if (m_fast->evalSnap.realAfterReplyGen[static_cast<std::size_t>(ki)] == snapGen)
                            hpAfter = m_fast->evalSnap.realAfterReplyVal[static_cast<std::size_t>(ki)];
                    }
                    else if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                    {
                        hpAfter = it->second;
                    }
                }
                hpAfter = std::max(0.0, hpAfter);
            }
            // Charge embodied transit capital proportionally to HP lost rather than as a binary death cliff.
            if (embodiedCap > 0 && hpStartReal > 0.0 && hpAfter < hpStartReal)
            {
                const MilliFunds embodiedLoss = combatCapitalLoss(embodiedCap, hpStartReal, hpAfter);
                if (embodiedLoss > 0)
                    RelativeStockDetail::checkedSubtract(total, embodiedLoss);
            }
            if (dead || hpAfter <= 0.0)
            {
                const int hpStart = m_knowledge.units()[static_cast<std::size_t>(ki)].hpRounded;
                if (zeroFactoryMap && !m_friendlyRepairSites.empty() && hpStart < UNIT_HP_STEPS)
                {
                    const int lostRepairSteps = std::min(UNIFIED_CITY_REPAIR_STEPS, UNIT_HP_STEPS - hpStart);
                    RelativeStockDetail::checkedSubtract(total, (cost * lostRepairSteps) / UNIT_HP_STEPS);
                }
                continue;
            }
            const bool hasFuelUpkeep = pawn.maxFuel > 0 && pawn.dailyFuelCost > 0 && !isTransportLoadBundle(cand.source.bundle);
            const bool needsHeal = hpAfter < UNIFIED_HP_STEPS_DOUBLE;
            if (!hasFuelUpkeep && ((m_friendlyRepairSites.empty() && capturingPads.empty()) || !needsHeal))
                continue;
            bool canHealAtDest = false;
            const int minRepairDist = queryRepairDistAt(ki, cand.destination, canHealAtDest);
            const int move = std::max(1, pawn.movement);
            if (hasFuelUpkeep && !canHealAtDest)
            {
                const int moveFuel = cand.source.movementFuelCost >= 0
                    ? cand.source.movementFuelCost : std::max(0, cand.source.movementCost);
                if (isFuelDoomedAt(pawn, moveFuel, minRepairDist))
                {
                    if (trackSupportState)
                        unitWasFuelDoomedWithoutSupport[static_cast<std::size_t>(ki)] = 1;
                    if (!isFuelRefilledBySupport(ki, cand.destination))
                    {
                        const MilliFunds doomLoss = combatCapitalLoss(cost, hpAfter, 0.0) + pawn.loadedCargoCost;
                        if (doomLoss > 0)
                            RelativeStockDetail::checkedSubtract(total, doomLoss);
                        continue;
                    }
                }
            }
            if ((m_friendlyRepairSites.empty() && capturingPads.empty()) || !needsHeal)
                continue;
            const double healSteps = std::min(
                static_cast<double>(UNIFIED_CITY_REPAIR_STEPS), UNIFIED_HP_STEPS_DOUBLE - hpAfter);
            int turnsToRepair = canHealAtDest
                ? 0
                : (minRepairDist < UNIFIED_UNREACHABLE_COST ? 1 + (minRepairDist + move - 1) / move : horizon);
            for (const CapturingRepairPad & pad : capturingPads)
            {
                const bool repairable = m_local.canRepairOnTerrain
                    ? m_local.canRepairOnTerrain(ki, pad.tile)
                    : (pad.repairTypeMask != 0);
                if (!repairable)
                    continue;
                if (pad.tile == cand.destination && pad.turnsUntilOwned <= 0)
                {
                    turnsToRepair = 0;
                    canHealAtDest = true;
                    break;
                }
                const int d = tilePathDistance(ki, cand.destination, pad.tile, false);
                if (d >= UNIFIED_UNREACHABLE_COST)
                    continue;
                const int transitTurns = d == 0 ? 0 : 1 + (d + move - 1) / move;
                const int padTurns = std::max(pad.turnsUntilOwned + 1, transitTurns);
                if (padTurns < turnsToRepair)
                    turnsToRepair = padTurns;
            }
            if (turnsToRepair >= horizon)
                continue;
            // Do not credit off-site repair value to a unit battered below 1.0 HP in this turn's combat.
            if (!canHealAtDest && hpAfter < 1.0 && hpAfter < hpStartReal)
                continue;
            const MilliFunds baseCap = zeroFactoryMap ? cost : embodiedCap;
            const MilliFunds gross = static_cast<MilliFunds>(std::llround(
                (static_cast<double>(baseCap) * healSteps) / UNIFIED_HP_STEPS_DOUBLE));
            const MilliFunds disc = (gross * (horizon - turnsToRepair)) / horizon;
            const MilliFunds liveCap = static_cast<MilliFunds>(std::llround(
                (static_cast<double>(baseCap) * hpAfter) / UNIFIED_HP_STEPS_DOUBLE));
            const MilliFunds offlineCost = (liveCap * 2 * turnsToRepair) / horizon;
            const MilliFunds netRepair = disc - offlineCost;
            if (netRepair > 0)
                RelativeStockDetail::checkedAdd(total, netRepair);
        }

        // Price already-moved non-actor fuel-doomed friendlies and explicit SupportSingle/SupportAll heal and resupply conservation.
        if (trackSupportState)
        {
            for (int uKi = 0; uKi < static_cast<int>(m_local.units.size()); ++uKi)
            {
                const std::size_t u = static_cast<std::size_t>(uKi);
                if (actorSeen[u] != 0)
                    continue;
                const auto & up = m_local.units[u];
                if (!up.present || up.enemy || up.replacementCost <= 0 || up.tile == INVALID_TILE)
                    continue;
                if (up.maxFuel <= 0 || up.dailyFuelCost <= 0)
                    continue;
                bool onSite = false;
                const int minDist = queryRepairDistAt(uKi, up.tile, onSite);
                if (onSite)
                    continue;
                if (isFuelDoomedAt(up, 0, minDist))
                {
                    unitWasFuelDoomedWithoutSupport[u] = 1;
                    if (!isFuelRefilledBySupport(uKi, up.tile))
                    {
                        const double hpU = up.realHp > 0.0 ? up.realHp : static_cast<double>(UNIT_HP_STEPS);
                        const MilliFunds doomLoss = combatCapitalLoss(up.replacementCost, hpU, 0.0) + up.loadedCargoCost;
                        if (doomLoss > 0)
                            RelativeStockDetail::checkedSubtract(total, doomLoss);
                    }
                }
            }
            if (!supportSingleActions.empty() || !supportAllActions.empty())
            {
                std::vector<std::uint8_t> allyHealClaimed(m_unitCount, 0);
                std::vector<std::uint8_t> allyRefillClaimed(m_unitCount, 0);
                const auto liveAllyState = [&](int allyKi, TilePoint & posOut, double & hpOut, int & moveFuelOut) -> bool {
                    if (allyKi < 0 || static_cast<std::size_t>(allyKi) >= m_unitCount)
                        return false;
                    const std::size_t aU = static_cast<std::size_t>(allyKi);
                    const auto & ap = m_local.units[aU];
                    if (!ap.present || ap.enemy || ap.replacementCost <= 0)
                        return false;
                    if (actorSeen[aU] != 0)
                    {
                        if (actorLoadingByKi[aU] != 0 || actorHpAfterByKi[aU] <= 0.0)
                            return false;
                        posOut = actorDestByKi[aU];
                        hpOut = actorHpAfterByKi[aU];
                        moveFuelOut = actorMoveFuelByKi[aU];
                        return true;
                    }
                    if (ap.tile == INVALID_TILE)
                        return false;
                    posOut = ap.tile;
                    hpOut = ap.realHp > 0.0 ? ap.realHp : static_cast<double>(UNIT_HP_STEPS);
                    moveFuelOut = 0;
                    return hpOut > 0.0;
                };
                const auto priceNonDoomedRefill = [&](int allyKi, bool refillsFuel, bool refillsAmmo) -> MilliFunds {
                    if (!refillsFuel && !refillsAmmo)
                        return 0;
                    const std::size_t aU = static_cast<std::size_t>(allyKi);
                    if (aU >= m_unitCount || allyRefillClaimed[aU] != 0)
                        return 0;
                    // Allies already rescued from fuelDoomed got their exact capital saved above; never double-count.
                    if (unitWasFuelDoomedWithoutSupport[aU] != 0)
                    {
                        allyRefillClaimed[aU] = 1;
                        return 0;
                    }
                    TilePoint aPos = INVALID_TILE;
                    double aHp = 0.0;
                    int aMoveFuel = 0;
                    if (!liveAllyState(allyKi, aPos, aHp, aMoveFuel))
                        return 0;
                    bool onRepairSite = false;
                    const int minDist = queryRepairDistAt(allyKi, aPos, onRepairSite);
                    if (onRepairSite)
                        return 0;
                    const auto & ap = m_local.units[aU];
                    double maxMissingFrac = 0.0;
                    if (refillsFuel && ap.maxFuel > 0)
                    {
                        const int curFuel = std::max(0, ap.fuel - aMoveFuel);
                        if (curFuel * 2 <= ap.maxFuel)
                        {
                            maxMissingFrac = std::max(
                                maxMissingFrac,
                                static_cast<double>(ap.maxFuel - curFuel) / static_cast<double>(ap.maxFuel));
                        }
                    }
                    if (refillsAmmo)
                    {
                        for (std::size_t w = 0; w < ap.ammoByWeapon.size(); ++w)
                        {
                            const int maxA = ap.maxAmmoByWeapon[w];
                            const int curA = ap.ammoByWeapon[w];
                            if (maxA > 0 && curA >= 0 && curA * 2 <= maxA)
                            {
                                maxMissingFrac = std::max(
                                    maxMissingFrac,
                                    static_cast<double>(maxA - curA) / static_cast<double>(maxA));
                            }
                        }
                    }
                    if (maxMissingFrac <= 0.0)
                        return 0;
                    const int aMove = std::max(1, ap.movement);
                    int roundTripTurns = minDist < UNIFIED_UNREACHABLE_COST
                        ? std::min(horizon, 2 * std::max(1, (minDist + aMove - 1) / aMove))
                        : std::max(1, horizon / 2);
                    MilliFunds allyLiveCap = static_cast<MilliFunds>(std::llround(
                        static_cast<double>(ap.replacementCost) * (aHp / UNIFIED_HP_STEPS_DOUBLE)));
                    if (m_fast && aU < m_fast->overmatch.friendlyConcededMask.size() &&
                        m_fast->overmatch.friendlyConcededMask[aU] != 0)
                    {
                        const int ovTurn = m_fast->overmatch.friendlyOvermatchTurn[aU];
                        if (ovTurn <= 1)
                            allyLiveCap = std::max<MilliFunds>(0, allyLiveCap - m_fast->overmatch.friendlyOvermatchLoss[aU]);
                        else
                            roundTripTurns = std::min(roundTripTurns, ovTurn);
                    }
                    const MilliFunds saved = static_cast<MilliFunds>(std::llround(
                        (static_cast<double>(allyLiveCap) * static_cast<double>(roundTripTurns) * maxMissingFrac) /
                        static_cast<double>(horizon)));
                    allyRefillClaimed[aU] = 1;
                    return std::max<MilliFunds>(0, saved);
                };
                for (const auto & ss : supportSingleActions)
                {
                    int allyKi = ss.partnerKi;
                    if (allyKi == NO_UNIT && ss.targetTile != INVALID_TILE)
                    {
                        for (int uKi = 0; uKi < static_cast<int>(m_local.units.size()); ++uKi)
                        {
                            if (uKi == ss.ki)
                                continue;
                            TilePoint p = INVALID_TILE;
                            double h = 0.0;
                            int mf = 0;
                            if (liveAllyState(uKi, p, h, mf) && p == ss.targetTile)
                            {
                                allyKi = uKi;
                                break;
                            }
                        }
                    }
                    if (allyKi < 0 || allyKi == ss.ki || static_cast<std::size_t>(allyKi) >= m_unitCount)
                        continue;
                    TilePoint aPos = INVALID_TILE;
                    double aHp = 0.0;
                    int aMoveFuel = 0;
                    if (!liveAllyState(allyKi, aPos, aHp, aMoveFuel))
                        continue;
                    const std::size_t aU = static_cast<std::size_t>(allyKi);
                    const auto & ap = m_local.units[aU];
                    if (ss.healSteps > 0 && allyHealClaimed[aU] == 0 && aHp < UNIFIED_HP_STEPS_DOUBLE)
                    {
                        const double healedHp = std::min(
                            UNIFIED_HP_STEPS_DOUBLE, aHp + static_cast<double>(ss.healSteps));
                        MilliFunds hpGain = combatCapitalLoss(ap.replacementCost, healedHp, aHp);
                        if (m_fast && aU < m_fast->overmatch.friendlyConcededMask.size() &&
                            m_fast->overmatch.friendlyConcededMask[aU] != 0)
                        {
                            const int ovTurn = m_fast->overmatch.friendlyOvermatchTurn[aU];
                            if (ovTurn <= 1)
                            {
                                const MilliFunds allyLiveCap = static_cast<MilliFunds>(std::llround(
                                    static_cast<double>(ap.replacementCost) * (aHp / UNIFIED_HP_STEPS_DOUBLE)));
                                const MilliFunds survivingCap = std::max<MilliFunds>(
                                    0, allyLiveCap - m_fast->overmatch.friendlyOvermatchLoss[aU]);
                                hpGain = std::min(hpGain, survivingCap);
                            }
                            else if (ovTurn < horizon)
                            {
                                hpGain = (hpGain * static_cast<MilliFunds>(ovTurn)) / horizon;
                            }
                        }
                        const MilliFunds netHeal = hpGain - ss.fundsCost;
                        RelativeStockDetail::checkedAdd(total, netHeal);
                        allyHealClaimed[aU] = 1;
                    }
                    else if (ss.fundsCost > 0)
                    {
                        RelativeStockDetail::checkedSubtract(total, ss.fundsCost);
                    }
                    const MilliFunds refillSaved = priceNonDoomedRefill(allyKi, ss.refillsFuel, ss.refillsAmmo);
                    if (refillSaved > 0)
                        RelativeStockDetail::checkedAdd(total, refillSaved);
                }
                for (const auto & sa : supportAllActions)
                {
                    bool anyAdjacentAlly = false;
                    for (int uKi = 0; uKi < static_cast<int>(m_local.units.size()); ++uKi)
                    {
                        if (uKi == sa.ki)
                            continue;
                        TilePoint aPos = INVALID_TILE;
                        double aHp = 0.0;
                        int aMoveFuel = 0;
                        if (!liveAllyState(uKi, aPos, aHp, aMoveFuel))
                            continue;
                        if (manhattanDistance(sa.dest, aPos) != 1)
                            continue;
                        anyAdjacentAlly = true;
                        const MilliFunds refillSaved = priceNonDoomedRefill(uKi, sa.refillsFuel, sa.refillsAmmo);
                        if (refillSaved > 0)
                            RelativeStockDetail::checkedAdd(total, refillSaved);
                    }
                    if (anyAdjacentAlly && sa.fundsCost > 0)
                        RelativeStockDetail::checkedSubtract(total, sa.fundsCost);
                }
            }
        }
        return total;
    }

    MilliFunds UnifiedTeamEvaluator::computeZeroFactoryRepairPropertyValue(
        const ReplyPassEvaluation & eval,
        std::span<const int> vacateKills,
        std::span<const int> deterredShooters) const
    {
        if (!m_zeroFactoryRepairMode || m_properties.empty())
            return 0;
        const int horizon = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        const int capPts = std::max(1, m_stockField.capturePointsToCapture());

        struct SideUnit
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            MilliFunds cost{0};
            double hpAfter{0.0};
            int move{0};
            int capRate{0};
            TilePoint capturingTile{INVALID_TILE};
            int captureTurnsLeft{-1};
        };
        std::vector<SideUnit> ownUnits;
        std::vector<SideUnit> enemyUnits;
        std::vector<std::uint8_t> seenOwnKi(m_local.units.size(), 0);
        std::unordered_map<int, double> enemyRealAfterOwn;
        for (const auto & actor : eval.actors)
        {
            if (actor.ownShot.target >= 0)
            {
                auto [it, ins] = enemyRealAfterOwn.emplace(actor.ownShot.target, actor.ownShot.targetAfter);
                if (!ins)
                    it->second = std::min(it->second, actor.ownShot.targetAfter);
            }
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            if (ki < 0 || ki >= static_cast<int>(m_local.units.size()) ||
                ki >= static_cast<int>(m_knowledge.units().size()))
                continue;
            seenOwnKi[static_cast<std::size_t>(ki)] = 1;
            if (std::ranges::find(vacateKills, ki) != vacateKills.end())
                continue;
            double detHp = 0.0;
            const bool restored = isOnlyHitByDeterred(eval, ki, deterredShooters, detHp);
            if (!restored && actor.stepsAfterReply <= 0)
                continue;
            double hpF = restored ? detHp : static_cast<double>(actor.stepsAfterReply);
            if (!restored)
            {
                if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                    hpF = it->second;
            }
            if (hpF <= 0.0)
                continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
            const auto & known = m_knowledge.units()[static_cast<std::size_t>(ki)];
            const int afterSteps = ceilHpSteps(hpF);
            const int lostSteps = std::max(0, known.hpRounded - afterSteps);
            const int effCapRate = known.canCapture && known.captureRate > 0
                ? replyCaptureRate(known.captureRate, lostSteps, false) : 0;
            ownUnits.push_back({
                ki, cand.destination, pawn.replacementCost, hpF,
                std::max(0, pawn.movement), effCapRate,
                cand.capture.has_value() ? cand.destination : INVALID_TILE,
                cand.capture.has_value() ? std::max(0, cand.capture->turnsUntilOwned) : -1,
            });
        }
        for (const auto & obs : m_local.observedDefenders)
        {
            const int ki = obs.knowledgeIndex;
            if (ki < 0 || ki >= static_cast<int>(m_local.units.size()) ||
                ki >= static_cast<int>(m_knowledge.units().size()) ||
                seenOwnKi[static_cast<std::size_t>(ki)] != 0 ||
                std::ranges::find(vacateKills, ki) != vacateKills.end())
                continue;
            seenOwnKi[static_cast<std::size_t>(ki)] = 1;
            double detHp = 0.0;
            double hpF = obs.facts ? obs.facts->actorRealHp : UNIFIED_HP_STEPS_DOUBLE;
            if (isOnlyHitByDeterred(eval, ki, deterredShooters, detHp))
                hpF = detHp;
            else if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                hpF = it->second;
            if (hpF <= 0.0)
                continue;
            const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
            const auto & known = m_knowledge.units()[static_cast<std::size_t>(ki)];
            const int afterSteps = ceilHpSteps(hpF);
            const int effCapRate = known.canCapture && known.captureRate > 0
                ? replyCaptureRate(known.captureRate, std::max(0, known.hpRounded - afterSteps), false) : 0;
            ownUnits.push_back({ki, obs.tile, pawn.replacementCost, hpF, std::max(0, pawn.movement), effCapRate, INVALID_TILE, -1});
        }
        for (int e = 0; e < static_cast<int>(m_local.units.size()); ++e)
        {
            const auto & ep = m_local.units[static_cast<std::size_t>(e)];
            if (!ep.present || !ep.enemy || e >= static_cast<int>(m_knowledge.units().size()))
                continue;
            const auto & knownE = m_knowledge.units()[static_cast<std::size_t>(e)];
            double hpE = ep.realHp >= 0.0 ? ep.realHp : static_cast<double>(knownE.hpRounded);
            if (const auto itR = enemyRealAfterOwn.find(e); itR != enemyRealAfterOwn.end())
                hpE = std::min(hpE, std::max(0.0, itR->second));
            else if (const auto itO = eval.enemyAfterOwn.find(e); itO != eval.enemyAfterOwn.end())
                hpE = std::min(hpE, static_cast<double>(itO->second));
            const bool deterredE = std::ranges::find(deterredShooters, e) != deterredShooters.end();
            if (!deterredE)
            {
                if (const auto itRep = eval.enemyReplyHp.find(e); itRep != eval.enemyReplyHp.end())
                    hpE = itRep->second <= 0 ? 0.0 : std::min(hpE, static_cast<double>(itRep->second));
            }
            if (hpE <= 0.0)
                continue;
            const TilePoint ePos = (!deterredE && e < static_cast<int>(eval.combatLocations.size()) &&
                                    eval.combatLocations[static_cast<std::size_t>(e)] != INVALID_TILE)
                ? eval.combatLocations[static_cast<std::size_t>(e)] : ep.tile;
            const int afterSteps = ceilHpSteps(hpE);
            const int effCapRate = knownE.canCapture && knownE.captureRate > 0
                ? replyCaptureRate(knownE.captureRate, std::max(0, knownE.hpRounded - afterSteps), false) : 0;
            TilePoint capTile = INVALID_TILE;
            int capLeft = -1;
            if (knownE.capturePoints > 0 && effCapRate > 0 && ePos == ep.tile)
            {
                capTile = ep.tile;
                capLeft = static_cast<int>(widenedCaptureTurns(knownE.capturePoints, effCapRate, capPts));
            }
            enemyUnits.push_back({e, ePos, ep.replacementCost, hpE, std::max(0, ep.movement), effCapRate, capTile, capLeft});
        }

        const std::size_t propCount = m_properties.size();
        std::vector<int> ownActiveCapReady(propCount, horizon);
        std::vector<int> enemyActiveCapReady(propCount, horizon);
        for (std::size_t pi = 0; pi < propCount; ++pi)
        {
            const auto & prop = m_properties[pi];
            if (!prop.capturable)
                continue;
            const TilePoint pt{prop.x, prop.y};
            for (const auto & u : ownUnits)
            {
                if (u.capturingTile == pt)
                    ownActiveCapReady[pi] = std::min(ownActiveCapReady[pi], u.captureTurnsLeft + 1);
            }
            for (const auto & eu : enemyUnits)
            {
                if (eu.capturingTile == pt && eu.captureTurnsLeft >= 0)
                    enemyActiveCapReady[pi] = std::min(enemyActiveCapReady[pi], eu.captureTurnsLeft);
            }
        }

        // Assign free cappers greedily (at most one projected property per capper) by earliest finish turn.
        const auto computeProjectedReady = [&](const std::vector<SideUnit> & sideUnits,
                                               bool isOwnSide,
                                               const std::vector<int> & activeCapReady,
                                               const std::vector<int> & oppActiveCapReady) {
            std::vector<int> projReady(propCount, horizon);
            struct ProjPair
            {
                int readyTurn{0};
                std::size_t ui{0};
                std::size_t pi{0};
            };
            std::vector<ProjPair> pairs;
            for (std::size_t pi = 0; pi < propCount; ++pi)
            {
                const auto & prop = m_properties[pi];
                if (!prop.capturable || activeCapReady[pi] < horizon)
                    continue;
                const bool ownedBySide = isOwnSide
                    ? (prop.ownerId == m_knowledge.observerId())
                    : (prop.ownerId != NO_OWNER && m_knowledge.relation(prop.ownerId) == Relation::Enemy);
                if (ownedBySide || oppActiveCapReady[pi] < horizon)
                    continue;
                const TilePoint pt{prop.x, prop.y};
                for (std::size_t ui = 0; ui < sideUnits.size(); ++ui)
                {
                    const auto & u = sideUnits[ui];
                    if (u.capturingTile != INVALID_TILE || u.capRate <= 0 || u.move <= 0)
                        continue;
                    const int dist = gridMoveCostForUnit(u.ki, u.pos, pt);
                    if (dist >= UNIFIED_UNREACHABLE_COST)
                        continue;
                    const int arriveTurns = (dist + u.move - 1) / u.move;
                    const int capTurns = (capPts + u.capRate - 1) / u.capRate;
                    const int ready = (isOwnSide ? 1 : 0) + arriveTurns + capTurns;
                    if (ready < horizon)
                        pairs.push_back({ready, ui, pi});
                }
            }
            std::stable_sort(pairs.begin(), pairs.end(), [](const ProjPair & a, const ProjPair & b) {
                return std::tuple{a.readyTurn, a.pi, a.ui} < std::tuple{b.readyTurn, b.pi, b.ui};
            });
            std::vector<std::uint8_t> usedUnit(sideUnits.size(), 0);
            std::vector<std::uint8_t> usedProp(propCount, 0);
            for (const ProjPair & pp : pairs)
            {
                if (usedUnit[pp.ui] || usedProp[pp.pi])
                    continue;
                usedUnit[pp.ui] = 1;
                usedProp[pp.pi] = 1;
                projReady[pp.pi] = pp.readyTurn;
            }
            return projReady;
        };
        const std::vector<int> ownProjReady = computeProjectedReady(ownUnits, true, ownActiveCapReady, enemyActiveCapReady);
        const std::vector<int> enemyProjReady = computeProjectedReady(enemyUnits, false, enemyActiveCapReady, ownActiveCapReady);

        std::vector<int> ownActiveTurns(propCount, 0);
        std::vector<int> enemyActiveTurns(propCount, 0);
        for (std::size_t pi = 0; pi < propCount; ++pi)
        {
            const auto & prop = m_properties[pi];
            const bool isOwn = prop.ownerId == m_knowledge.observerId();
            const bool isEnemy = prop.ownerId != NO_OWNER && m_knowledge.relation(prop.ownerId) == Relation::Enemy;
            if (isOwn)
            {
                ownActiveTurns[pi] = std::min(horizon, enemyActiveCapReady[pi]);
                enemyActiveTurns[pi] = std::max(0, horizon - enemyActiveCapReady[pi]);
            }
            else if (isEnemy)
            {
                enemyActiveTurns[pi] = std::min(horizon, ownActiveCapReady[pi]);
                ownActiveTurns[pi] = std::max(0, horizon - ownActiveCapReady[pi]);
            }
            else
            {
                int tOwn = std::min(ownActiveCapReady[pi], ownProjReady[pi]);
                int tEnemy = std::min(enemyActiveCapReady[pi], enemyProjReady[pi]);
                if (ownActiveCapReady[pi] >= horizon && tEnemy <= tOwn)
                    tOwn = horizon;
                if (enemyActiveCapReady[pi] >= horizon && tOwn <= tEnemy)
                    tEnemy = horizon;
                ownActiveTurns[pi] = std::max(0, horizon - tOwn);
                enemyActiveTurns[pi] = std::max(0, horizon - tEnemy);
            }
        }

        const auto evalSideStock = [&](const std::vector<SideUnit> & units,
                                       const std::vector<int> & activeTurns,
                                       MilliFunds startFunds) -> MilliFunds {
            if (units.empty())
                return 0;
            struct ActivePad
            {
                std::size_t pi{0};
                TilePoint tile{INVALID_TILE};
                int turns{0};
                qint32 repairMask{0};
            };
            std::vector<ActivePad> pads;
            MilliFunds totalFunds = std::max<MilliFunds>(0, startFunds);
            for (std::size_t pi = 0; pi < propCount; ++pi)
            {
                const int turns = activeTurns[pi];
                if (turns <= 0)
                    continue;
                const auto & prop = m_properties[pi];
                const MilliFunds rawInc = toMilliFunds(std::max<qint32>(0, prop.rawIncomePerTurn));
                RelativeStockDetail::checkedAdd(totalFunds, rawInc * turns);
                if (m_local.canRepairOnTerrain || prop.repairTypeMask != 0)
                    pads.push_back({pi, {prop.x, prop.y}, turns, prop.repairTypeMask});
            }
            if (pads.empty() || totalFunds <= 0)
                return 0;

            const auto unitRepairsOnPad = [&](const SideUnit & u, const ActivePad & pad) {
                return m_local.canRepairOnTerrain
                    ? m_local.canRepairOnTerrain(u.ki, pad.tile)
                    : (pad.repairMask != 0);
            };
            MilliFunds repairableArmyCap = 0;
            std::vector<std::size_t> repairableUnits;
            for (std::size_t ui = 0; ui < units.size(); ++ui)
            {
                const auto & u = units[ui];
                if (u.cost <= 0)
                    continue;
                const bool anyPad = std::ranges::any_of(pads, [&](const ActivePad & pad) {
                    return unitRepairsOnPad(u, pad);
                });
                if (!anyPad)
                    continue;
                repairableUnits.push_back(ui);
                const MilliFunds unitCap = (u.cost * (UNIT_HP_STEPS - 1)) / UNIT_HP_STEPS;
                RelativeStockDetail::checkedAdd(repairableArmyCap, unitCap);
            }
            if (repairableArmyCap <= 0)
                return 0;

            std::stable_sort(pads.begin(), pads.end(), [](const ActivePad & a, const ActivePad & b) {
                return a.turns > b.turns;
            });
            std::stable_sort(repairableUnits.begin(), repairableUnits.end(), [&](std::size_t a, std::size_t b) {
                return units[a].cost > units[b].cost;
            });
            std::vector<std::uint8_t> matchedUnit(units.size(), 0);
            MilliFunds totalPadThroughput = 0;
            for (const ActivePad & pad : pads)
            {
                for (const std::size_t ui : repairableUnits)
                {
                    if (matchedUnit[ui] || !unitRepairsOnPad(units[ui], pad))
                        continue;
                    matchedUnit[ui] = 1;
                    const MilliFunds perTurnHeal = (units[ui].cost * UNIFIED_CITY_REPAIR_STEPS) / UNIT_HP_STEPS;
                    RelativeStockDetail::checkedAdd(totalPadThroughput, perTurnHeal * pad.turns);
                    break;
                }
            }
            return std::min({totalFunds, totalPadThroughput, repairableArmyCap});
        };

        const MilliFunds ownStock = evalSideStock(ownUnits, ownActiveTurns, m_local.observerFunds);
        const MilliFunds enemyStock = evalSideStock(enemyUnits, enemyActiveTurns, m_local.enemyFunds);
        return ownStock - enemyStock;
    }

    std::uint32_t UnifiedTeamEvaluator::nextBfsGen() const
    {
        if (++m_curBfsGen == 0)
        {
            std::fill(m_bfsGen.begin(), m_bfsGen.end(), 0);
            m_curBfsGen = 1;
        }
        return m_curBfsGen;
    }

    std::uint32_t UnifiedTeamEvaluator::nextOccFriendlyGen() const
    {
        if (m_fast)
            m_fast->friendlyReach.clear();
        if (++m_curOccFriendlyGen == 0)
        {
            std::fill(m_occFriendlyGen.begin(), m_occFriendlyGen.end(), 0);
            m_curOccFriendlyGen = 1;
        }
        return m_curOccFriendlyGen;
    }

    std::uint32_t UnifiedTeamEvaluator::nextOccEnemyGen() const
    {
        if (m_fast)
            m_fast->enemyReach.clear();
        if (++m_curOccEnemyGen == 0)
        {
            std::fill(m_occEnemyGen.begin(), m_occEnemyGen.end(), 0);
            m_curOccEnemyGen = 1;
        }
        return m_curOccEnemyGen;
    }

    bool UnifiedTeamEvaluator::hasAdjacentZoc(TilePoint cur, int moverKi, std::uint32_t occGen, TilePoint ignoredTile,
                        const std::vector<std::uint32_t> & genGrid,
                        const std::vector<int> & kiGrid) const
    {
        for (const EntryDirection dir : ENTRY_DIRECTIONS)
        {
            const StepVector step = entryStep(dir);
            const TilePoint nb{cur.x + step.dx, cur.y + step.dy};
            if (nb.x < 0 || nb.x >= m_local.width || nb.y < 0 || nb.y >= m_local.height || nb == ignoredTile)
                continue;
            const std::size_t nIdx = static_cast<std::size_t>(nb.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(nb.x);
            if (genGrid[nIdx] == occGen && kiGrid[nIdx] >= 0 && canExertZocOn(kiGrid[nIdx], moverKi))
                return true;
        }
        return false;
    }

    bool UnifiedTeamEvaluator::boundedCanReachGoalOnOcc(int moverKi, int gridId, TilePoint start, TilePoint goal, int moveBudget,
                                  std::uint32_t occGen, TilePoint ignoredTile,
                                  const std::vector<std::uint32_t> & genGrid,
                                  const std::vector<int> & kiGrid) const
    {
        if (start == goal)
            return true;
        const int effGrid = (gridId >= 0 && gridId < static_cast<int>(m_local.grids.size()))
            ? gridId : (!m_local.grids.empty() ? 0 : -1);
        if (moveBudget <= 0 || effGrid < 0 || m_cellCount == 0)
            return false;
        const auto & grid = m_local.grids[static_cast<std::size_t>(effGrid)];
        if (!grid.onGrid(start.x, start.y) || !grid.onGrid(goal.x, goal.y))
            return false;
        const bool ignoresCollision = (moverKi >= 0 && moverKi < static_cast<int>(m_local.units.size()))
            ? m_local.units[static_cast<std::size_t>(moverKi)].ignoresCollision : false;
        const auto idxOf = [&](TilePoint t) {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(t.x);
        };
        const std::size_t startIdx = idxOf(start);
        const std::size_t goalIdx = idxOf(goal);

        OccReachCache * cache = nullptr;
        if (m_fast && m_fast->bitWords > 0 && occGen != 0)
        {
            if (&genGrid == &m_occFriendlyGen && occGen == m_curOccFriendlyGen)
                cache = &m_fast->friendlyReach;
            else if (&genGrid == &m_occEnemyGen && occGen == m_curOccEnemyGen)
                cache = &m_fast->enemyReach;
        }
        if (cache != nullptr)
        {
            const std::size_t words = m_fast->bitWords;
            const auto testBit = [&](std::size_t off, std::size_t idx) -> bool {
                return ((cache->bitPool[off + (idx >> TEAM_BIT_WORD_SHIFT)] >> (idx & TEAM_BIT_WORD_MASK)) & 1ULL) != 0;
            };
            const int minStep = gridMinStepCost(effGrid);
            const int maxCost = static_cast<std::size_t>(effGrid) < m_fast->gridMaxFiniteCost.size()
                ? m_fast->gridMaxFiniteCost[static_cast<std::size_t>(effGrid)] : -1;
            const bool useDial = minStep >= 1 && maxCost >= 1 && maxCost <= MAX_DIAL_COST;
            const auto runFlood = [&](TilePoint ign, bool trackTouched) -> ReachBitEntry {
                const std::size_t reachOff = cache->bitPool.size();
                cache->bitPool.resize(reachOff + words * (trackTouched ? 2 : 1), 0ULL);
                const std::size_t touchedOff = trackTouched ? (reachOff + words) : 0;
                const std::uint32_t gen = nextBfsGen();
                if (useDial)
                {
                    const std::size_t bucketCount = static_cast<std::size_t>(maxCost) + 1;
                    auto & buckets = m_fast->floodDialBuckets;
                    for (std::size_t b = 0; b < bucketCount; ++b)
                        buckets[b].clear();
                    m_bfsGen[startIdx] = gen;
                    m_bfsDist[startIdx] = 0;
                    buckets[0].push_back(static_cast<std::uint32_t>(startIdx));
                    std::size_t remaining = 1;
                    std::int32_t curD = 0;
                    const int width = m_local.width;
                    while (remaining > 0)
                    {
                        while (buckets[static_cast<std::size_t>(curD) % bucketCount].empty())
                            ++curD;
                        auto & active = buckets[static_cast<std::size_t>(curD) % bucketCount];
                        while (!active.empty())
                        {
                            const std::size_t curIdx = active.back();
                            active.pop_back();
                            --remaining;
                            if (curD > m_bfsDist[curIdx])
                                continue;
                            cache->bitPool[reachOff + (curIdx >> TEAM_BIT_WORD_SHIFT)] |=
                                (1ULL << (curIdx & TEAM_BIT_WORD_MASK));
                            const TilePoint cur{static_cast<int>(curIdx % static_cast<std::size_t>(width)),
                                                static_cast<int>(curIdx / static_cast<std::size_t>(width))};
                            if (!ignoresCollision && curIdx != startIdx)
                            {
                                bool zocStopped = false;
                                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                                {
                                    const StepVector step = entryStep(dir);
                                    const TilePoint nb{cur.x + step.dx, cur.y + step.dy};
                                    if (nb.x < 0 || nb.x >= width || nb.y < 0 || nb.y >= m_local.height || nb == ign)
                                        continue;
                                    const std::size_t nIdx = idxOf(nb);
                                    if (genGrid[nIdx] == occGen && kiGrid[nIdx] >= 0 && canExertZocOn(kiGrid[nIdx], moverKi))
                                    {
                                        zocStopped = true;
                                        if (trackTouched)
                                            cache->bitPool[touchedOff + (nIdx >> TEAM_BIT_WORD_SHIFT)] |=
                                                (1ULL << (nIdx & TEAM_BIT_WORD_MASK));
                                        else
                                            break;
                                    }
                                }
                                if (zocStopped)
                                    continue;
                            }
                            for (const EntryDirection dir : ENTRY_DIRECTIONS)
                            {
                                const StepVector step = entryStep(dir);
                                const TilePoint next{cur.x + step.dx, cur.y + step.dy};
                                if (!grid.onGrid(next.x, next.y))
                                    continue;
                                const std::size_t nextIdx = idxOf(next);
                                if (!ignoresCollision && genGrid[nextIdx] == occGen && next != ign)
                                {
                                    if (trackTouched)
                                        cache->bitPool[touchedOff + (nextIdx >> TEAM_BIT_WORD_SHIFT)] |=
                                            (1ULL << (nextIdx & TEAM_BIT_WORD_MASK));
                                    continue;
                                }
                                const std::int32_t c = grid.cost(next.x, next.y, dir);
                                if (c == IMPASSABLE_COST)
                                    continue;
                                const std::int32_t nd = curD + c;
                                if (nd <= moveBudget && (m_bfsGen[nextIdx] != gen || nd < m_bfsDist[nextIdx]))
                                {
                                    m_bfsGen[nextIdx] = gen;
                                    m_bfsDist[nextIdx] = nd;
                                    buckets[static_cast<std::size_t>(nd) % bucketCount].push_back(
                                        static_cast<std::uint32_t>(nextIdx));
                                    ++remaining;
                                }
                            }
                        }
                        ++curD;
                    }
                    return {reachOff, touchedOff};
                }
                using Node = std::pair<std::int32_t, TilePoint>;
                const auto cmp = [](const Node & a, const Node & b) { return a.first > b.first; };
                m_bfsHeap.clear();
                m_bfsGen[startIdx] = gen;
                m_bfsDist[startIdx] = 0;
                m_bfsHeap.push_back({0, start});
                std::push_heap(m_bfsHeap.begin(), m_bfsHeap.end(), cmp);
                while (!m_bfsHeap.empty())
                {
                    std::pop_heap(m_bfsHeap.begin(), m_bfsHeap.end(), cmp);
                    const auto [d, cur] = m_bfsHeap.back();
                    m_bfsHeap.pop_back();
                    const std::size_t curIdx = idxOf(cur);
                    if (d > m_bfsDist[curIdx])
                        continue;
                    cache->bitPool[reachOff + (curIdx >> TEAM_BIT_WORD_SHIFT)] |=
                        (1ULL << (curIdx & TEAM_BIT_WORD_MASK));
                    if (!ignoresCollision && cur != start)
                    {
                        bool zocStopped = false;
                        for (const EntryDirection dir : ENTRY_DIRECTIONS)
                        {
                            const StepVector step = entryStep(dir);
                            const TilePoint nb{cur.x + step.dx, cur.y + step.dy};
                            if (nb.x < 0 || nb.x >= m_local.width || nb.y < 0 || nb.y >= m_local.height || nb == ign)
                                continue;
                            const std::size_t nIdx = idxOf(nb);
                            if (genGrid[nIdx] == occGen && kiGrid[nIdx] >= 0 && canExertZocOn(kiGrid[nIdx], moverKi))
                            {
                                zocStopped = true;
                                if (trackTouched)
                                    cache->bitPool[touchedOff + (nIdx >> TEAM_BIT_WORD_SHIFT)] |=
                                        (1ULL << (nIdx & TEAM_BIT_WORD_MASK));
                                else
                                    break;
                            }
                        }
                        if (zocStopped)
                            continue;
                    }
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        const StepVector step = entryStep(dir);
                        const TilePoint next{cur.x + step.dx, cur.y + step.dy};
                        if (!grid.onGrid(next.x, next.y))
                            continue;
                        const std::size_t nextIdx = idxOf(next);
                        if (!ignoresCollision && genGrid[nextIdx] == occGen && next != ign)
                        {
                            if (trackTouched)
                                cache->bitPool[touchedOff + (nextIdx >> TEAM_BIT_WORD_SHIFT)] |=
                                    (1ULL << (nextIdx & TEAM_BIT_WORD_MASK));
                            continue;
                        }
                        const std::int32_t c = grid.cost(next.x, next.y, dir);
                        if (c == IMPASSABLE_COST)
                            continue;
                        const std::int32_t nd = d + c;
                        if (nd <= moveBudget && (m_bfsGen[nextIdx] != gen || nd < m_bfsDist[nextIdx]))
                        {
                            m_bfsGen[nextIdx] = gen;
                            m_bfsDist[nextIdx] = nd;
                            m_bfsHeap.push_back({nd, next});
                            std::push_heap(m_bfsHeap.begin(), m_bfsHeap.end(), cmp);
                        }
                    }
                }
                return {reachOff, touchedOff};
            };

            ReachBitEntry baseEntry{};
            bool haveBase = false;
            if (moverKi >= 0 && static_cast<std::size_t>(moverKi) < cache->baseByKi.size())
            {
                const auto & slot = cache->baseByKi[static_cast<std::size_t>(moverKi)];
                if (slot.epoch == cache->epoch && slot.effGrid == effGrid &&
                    slot.startIdx == static_cast<int>(startIdx) && slot.moveBudget == moveBudget)
                {
                    baseEntry = slot.entry;
                    haveBase = true;
                }
            }
            if (!haveBase)
            {
                const ReachCacheKey baseKey{moverKi, effGrid, static_cast<int>(startIdx), moveBudget, -1};
                auto baseIt = cache->entries.find(baseKey);
                if (baseIt == cache->entries.end())
                    baseIt = cache->entries.emplace(baseKey, runFlood(INVALID_TILE, true)).first;
                baseEntry = baseIt->second;
                if (moverKi >= 0 && static_cast<std::size_t>(moverKi) < cache->baseByKi.size())
                {
                    auto & slot = cache->baseByKi[static_cast<std::size_t>(moverKi)];
                    slot.epoch = cache->epoch;
                    slot.effGrid = effGrid;
                    slot.startIdx = static_cast<int>(startIdx);
                    slot.moveBudget = moveBudget;
                    slot.entry = baseEntry;
                }
            }

            const int ignoredIdx = (ignoredTile != INVALID_TILE && grid.onGrid(ignoredTile.x, ignoredTile.y))
                ? static_cast<int>(idxOf(ignoredTile))
                : -1;
            if (ignoredIdx < 0 || ignoresCollision ||
                !testBit(baseEntry.touchedOff, static_cast<std::size_t>(ignoredIdx)))
                return testBit(baseEntry.reachOff, goalIdx);

            const ReachCacheKey ignKey{moverKi, effGrid, static_cast<int>(startIdx), moveBudget, ignoredIdx};
            auto ignIt = cache->entries.find(ignKey);
            if (ignIt == cache->entries.end())
                ignIt = cache->entries.emplace(ignKey, runFlood(ignoredTile, false)).first;
            return testBit(ignIt->second.reachOff, goalIdx);
        }

        const std::uint32_t gen = nextBfsGen();
        using Node = std::pair<std::int32_t, TilePoint>;
        const auto cmp = [](const Node & a, const Node & b) { return a.first > b.first; };
        m_bfsHeap.clear();
        m_bfsGen[startIdx] = gen;
        m_bfsDist[startIdx] = 0;
        m_bfsHeap.push_back({0, start});
        std::push_heap(m_bfsHeap.begin(), m_bfsHeap.end(), cmp);
        while (!m_bfsHeap.empty())
        {
            std::pop_heap(m_bfsHeap.begin(), m_bfsHeap.end(), cmp);
            const auto [d, cur] = m_bfsHeap.back();
            m_bfsHeap.pop_back();
            if (cur == goal)
                return true;
            if (d > m_bfsDist[idxOf(cur)])
                continue;
            if (!ignoresCollision && cur != start &&
                hasAdjacentZoc(cur, moverKi, occGen, ignoredTile, genGrid, kiGrid))
                continue;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const TilePoint next{cur.x + step.dx, cur.y + step.dy};
                if (!grid.onGrid(next.x, next.y))
                    continue;
                const std::size_t nextIdx = idxOf(next);
                if (!ignoresCollision && genGrid[nextIdx] == occGen && next != ignoredTile)
                    continue;
                const std::int32_t c = grid.cost(next.x, next.y, dir);
                if (c == IMPASSABLE_COST)
                    continue;
                const std::int32_t nd = d + c;
                if (nd <= moveBudget && (m_bfsGen[nextIdx] != gen || nd < m_bfsDist[nextIdx]))
                {
                    m_bfsGen[nextIdx] = gen;
                    m_bfsDist[nextIdx] = nd;
                    m_bfsHeap.push_back({nd, next});
                    std::push_heap(m_bfsHeap.begin(), m_bfsHeap.end(), cmp);
                }
            }
        }
        return false;
    }

    bool UnifiedTeamEvaluator::boundedCanReachGoal(int moverKi, int gridId, TilePoint start, TilePoint goal, int moveBudget,
                             std::uint32_t occFriendlyGen, TilePoint ignoredFriendly, bool allowCollision) const
    {
        (void)allowCollision;
        return boundedCanReachGoalOnOcc(moverKi, gridId, start, goal, moveBudget, occFriendlyGen, ignoredFriendly,
                                        m_occFriendlyGen, m_occFriendlyKi);
    }

    void UnifiedTeamEvaluator::collectReachableEscapeTiles(int victimKi, int gridId, TilePoint start, int moveBudget,
                                     bool ignoresCollision, std::uint32_t occEnemyGen) const
    {
        m_escapeTilesScratch.clear();
        if (gridId < 0 || gridId >= static_cast<int>(m_local.grids.size()) || moveBudget <= 0 || m_cellCount == 0)
            return;
        const auto & grid = m_local.grids[static_cast<std::size_t>(gridId)];
        if (!grid.onGrid(start.x, start.y))
            return;
        const std::uint32_t gen = nextBfsGen();
        const auto idxOf = [&](TilePoint t) {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(t.x);
        };
        using Node = std::pair<std::int32_t, TilePoint>;
        const auto cmp = [](const Node & a, const Node & b) { return a.first > b.first; };
        m_bfsHeap.clear();
        const std::size_t startIdx = idxOf(start);
        m_bfsGen[startIdx] = gen;
        m_bfsDist[startIdx] = 0;
        m_bfsHeap.push_back({0, start});
        std::push_heap(m_bfsHeap.begin(), m_bfsHeap.end(), cmp);
        while (!m_bfsHeap.empty())
        {
            std::pop_heap(m_bfsHeap.begin(), m_bfsHeap.end(), cmp);
            const auto [d, cur] = m_bfsHeap.back();
            m_bfsHeap.pop_back();
            if (d > m_bfsDist[idxOf(cur)])
                continue;
            m_escapeTilesScratch.push_back(cur);
            if (cur != start &&
                hasAdjacentZoc(cur, victimKi, occEnemyGen, INVALID_TILE, m_occEnemyGen, m_occEnemyKi))
                continue;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const TilePoint next{cur.x + step.dx, cur.y + step.dy};
                if (!grid.onGrid(next.x, next.y))
                    continue;
                const std::size_t nextIdx = idxOf(next);
                if (!ignoresCollision && m_occEnemyGen[nextIdx] == occEnemyGen)
                    continue;
                const std::int32_t c = grid.cost(next.x, next.y, dir);
                if (c == IMPASSABLE_COST)
                    continue;
                const std::int32_t nd = d + c;
                if (nd <= moveBudget && (m_bfsGen[nextIdx] != gen || nd < m_bfsDist[nextIdx]))
                {
                    m_bfsGen[nextIdx] = gen;
                    m_bfsDist[nextIdx] = nd;
                    m_bfsHeap.push_back({nd, next});
                    std::push_heap(m_bfsHeap.begin(), m_bfsHeap.end(), cmp);
                }
            }
        }
    }

    void UnifiedTeamEvaluator::collectEnemyEscapeTiles(int enemyKi, int gridId, TilePoint start, int moveBudget,
                                 bool ignoresCollision, std::uint32_t occFriendlyGen,
                                 std::uint32_t occEnemyGen) const
    {
        m_escapeTilesScratch.clear();
        if (gridId < 0 || gridId >= static_cast<int>(m_local.grids.size()) || moveBudget <= 0 || m_cellCount == 0)
            return;
        const auto & grid = m_local.grids[static_cast<std::size_t>(gridId)];
        if (!grid.onGrid(start.x, start.y))
            return;
        const std::uint32_t gen = nextBfsGen();
        const auto idxOf = [&](TilePoint t) {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(t.x);
        };
        using Node = std::pair<std::int32_t, TilePoint>;
        const auto cmp = [](const Node & a, const Node & b) { return a.first > b.first; };
        m_bfsHeap.clear();
        const std::size_t startIdx = idxOf(start);
        m_bfsGen[startIdx] = gen;
        m_bfsDist[startIdx] = 0;
        m_bfsHeap.push_back({0, start});
        std::push_heap(m_bfsHeap.begin(), m_bfsHeap.end(), cmp);
        while (!m_bfsHeap.empty())
        {
            std::pop_heap(m_bfsHeap.begin(), m_bfsHeap.end(), cmp);
            const auto [d, cur] = m_bfsHeap.back();
            m_bfsHeap.pop_back();
            const std::size_t curIdx = idxOf(cur);
            if (d > m_bfsDist[curIdx])
                continue;
            if (cur == start || m_occEnemyGen[curIdx] != occEnemyGen)
                m_escapeTilesScratch.push_back(cur);
            if (!ignoresCollision && cur != start &&
                hasAdjacentZoc(cur, enemyKi, occFriendlyGen, INVALID_TILE, m_occFriendlyGen, m_occFriendlyKi))
                continue;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const TilePoint next{cur.x + step.dx, cur.y + step.dy};
                if (!grid.onGrid(next.x, next.y))
                    continue;
                const std::size_t nextIdx = idxOf(next);
                if (!ignoresCollision && m_occFriendlyGen[nextIdx] == occFriendlyGen)
                    continue;
                const std::int32_t c = grid.cost(next.x, next.y, dir);
                if (c == IMPASSABLE_COST)
                    continue;
                const std::int32_t nd = d + c;
                if (nd <= moveBudget && (m_bfsGen[nextIdx] != gen || nd < m_bfsDist[nextIdx]))
                {
                    m_bfsGen[nextIdx] = gen;
                    m_bfsDist[nextIdx] = nd;
                    m_bfsHeap.push_back({nd, next});
                    std::push_heap(m_bfsHeap.begin(), m_bfsHeap.end(), cmp);
                }
            }
        }
    }

    void UnifiedTeamEvaluator::precomputeTransportFerry()
    {
        m_friendlyTransports.clear();
        m_ferryProperties.clear();
        m_guardedFerryProperties.clear();
        m_friendlyFerryPropEnd = 0;
        m_friendlyGuardedPropEnd = 0;
        const int baseHorizon = std::max(1, m_stockField.horizonTurns());
        m_ferryHorizon = baseHorizon;

        std::vector<int> transportKis;
        bool anyEnemyTransport = false;
        for (int ki = 0; ki < static_cast<int>(m_local.units.size()); ++ki)
        {
            const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
            if (pawn.present && pawn.transportCapacity && pawn.loadingPlace > 0)
            {
                transportKis.push_back(ki);
                if (pawn.enemy)
                    anyEnemyTransport = true;
            }
        }
        if (transportKis.empty() || m_local.width <= 0 || m_local.height <= 0)
            return;

        static constexpr int FERRY_DEFAULT_CAP_TURNS = 2;
        static constexpr std::size_t MAX_FERRY_DROP_OPTIONS = 24;
        static constexpr std::size_t MAX_FERRY_EMBARK_OPTIONS = 16;
        static constexpr int FERRY_HORIZON_SLACK = 2;
        const int capPts = m_stockField.capturePointsToCapture() > 0
            ? m_stockField.capturePointsToCapture() : (UNIT_HP_STEPS * 2);

        const auto canStrikeTileWithinTurns = [&](int uKi, TilePoint target, int maxTurns) -> bool {
            const auto & up = m_local.units[static_cast<std::size_t>(uKi)];
            if (up.tile == target)
                return true;
            if (!up.hasNativeWeapon)
                return false;
            const auto [minR, maxR] = unitAttackRange(uKi);
            const int mv = std::max(1, up.movement);
            const bool canMoveFire = unitCanMoveAndFire(uKi);
            if (!canMoveFire || minR > 1)
            {
                const int mDist = manhattanDistance(up.tile, target);
                if (mDist >= minR && mDist <= maxR)
                    return maxTurns >= 1;
                if (!canMoveFire && maxTurns <= 1)
                    return false;
                const int ringCost = attackRingPathCost(uKi, up.tile, target, minR, maxR);
                if (ringCost >= UNIFIED_UNREACHABLE_COST)
                    return false;
                const int moveTurns = ringCost == 0 ? 0 : (ringCost + mv - 1) / mv;
                return canMoveFire ? (moveTurns <= maxTurns) : (moveTurns < maxTurns);
            }
            const int adjCost = gridTileDistance(pawnTravelGrid(up), up.tile, target, true);
            if (adjCost >= UNIFIED_UNREACHABLE_COST)
                return false;
            const int turns = adjCost == 0 ? 1 : (adjCost + mv - 1) / mv;
            return turns <= maxTurns;
        };

        struct GuardedPropInfo
        {
            bool guarded{false};
            MilliFunds enemyGuardCap{0};
            std::vector<int> guardEnemyKis;
        };
        const auto inspectGuardFerryProp = [&](TilePoint pt, Relation rel, bool forEnemy) -> GuardedPropInfo {
            GuardedPropInfo out;
            (void)rel;
            for (int aKi = 0; aKi < static_cast<int>(m_local.units.size()); ++aKi)
            {
                const auto & ap = m_local.units[static_cast<std::size_t>(aKi)];
                if (ap.present && (ap.enemy == forEnemy) && ap.tile == pt &&
                    aKi < static_cast<int>(m_knowledge.units().size()) &&
                    m_knowledge.units()[static_cast<std::size_t>(aKi)].capturePoints > 0)
                {
                    return out;
                }
            }
            const int guardWindow = FERRY_DEFAULT_CAP_TURNS;
            int sampleAttackerCapper = forEnemy ? NO_UNIT : m_sampleCapperKi;
            if (forEnemy)
            {
                for (int ki = 0; ki < static_cast<int>(m_local.units.size()); ++ki)
                {
                    const auto & up = m_local.units[static_cast<std::size_t>(ki)];
                    if (up.present && up.enemy && up.capper)
                    {
                        sampleAttackerCapper = ki;
                        break;
                    }
                }
            }
            bool defenderOccupied = false;
            for (int dKi = 0; dKi < static_cast<int>(m_local.units.size()); ++dKi)
            {
                const auto & dp = m_local.units[static_cast<std::size_t>(dKi)];
                if (!dp.present || (dp.enemy == forEnemy) || dp.tile == INVALID_TILE)
                    continue;
                if (dp.tile == pt)
                {
                    defenderOccupied = true;
                    out.enemyGuardCap += std::max<MilliFunds>(1, dp.replacementCost);
                    out.guardEnemyKis.push_back(dKi);
                    continue;
                }
                if (!dp.hasNativeWeapon)
                    continue;
                if (sampleAttackerCapper != NO_UNIT && (m_local.weapon || m_local.weaponSlots))
                {
                    const auto [minR, maxR] = unitAttackRange(dKi);
                    (void)maxR;
                    if (maxWeaponBaseDamage(dKi, sampleAttackerCapper, minR) <= 0.0)
                        continue;
                }
                if (canStrikeTileWithinTurns(dKi, pt, guardWindow))
                {
                    out.enemyGuardCap += std::max<MilliFunds>(1, dp.replacementCost);
                    out.guardEnemyKis.push_back(dKi);
                }
            }
            // Any open defender production site on the same landmass can spawn a combat responder before capture finishes.
            const auto & defenderFactories = forEnemy ? m_friendlyFactories : m_enemyFactories;
            if (!defenderFactories.empty())
            {
                int capGrid = (sampleAttackerCapper >= 0 && sampleAttackerCapper < static_cast<int>(m_local.units.size()))
                    ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(sampleAttackerCapper)]) : -1;
                if (capGrid < 0)
                {
                    for (const auto & up : m_local.units)
                    {
                        if ((up.enemy == forEnemy) && up.capper)
                        {
                            capGrid = pawnTravelGrid(up);
                            if (capGrid >= 0) break;
                        }
                    }
                }
                const int factoryWindow = FERRY_DEFAULT_CAP_TURNS + 1;
                MilliFunds bestSpawnThreat = 0;
                for (const TilePoint df : defenderFactories)
                {
                    bool blockedByAttacker = false;
                    for (const auto & up : m_local.units)
                    {
                        if (up.present && (up.enemy == forEnemy) && up.tile == df)
                        {
                            blockedByAttacker = true;
                            break;
                        }
                    }
                    if (blockedByAttacker)
                        continue;
                    MilliFunds siteThreat = 0;
                    bool matchedProdSite = false;
                    if (m_productionModel != nullptr && m_productionModel->valid())
                    {
                        const auto & prodIn = m_productionModel->input();
                        const OwnerSign defOwner = forEnemy ? OwnerSign::Ours : OwnerSign::Enemy;
                        for (const auto & site : prodIn.sites)
                        {
                            if (site.tile != df || site.owner != defOwner)
                                continue;
                            matchedProdSite = true;
                            const MilliFunds defBudget = forEnemy
                                ? std::max(site.ownerAvailableFunds + site.ownerIncome,
                                           prodIn.currentFunds + prodIn.nextTurnIncome)
                                : (site.ownerAvailableFunds + site.ownerIncome);
                            if (defBudget > 0)
                            {
                                MilliFunds minReachCost = std::numeric_limits<MilliFunds>::max();
                                for (const int tIdx : site.buildableTemplateIndices)
                                {
                                    if (tIdx < 0 || static_cast<std::size_t>(tIdx) >= prodIn.templates.size())
                                        continue;
                                    const auto & tmpl = prodIn.templates[static_cast<std::size_t>(tIdx)];
                                    if (!tmpl.hasWeapons || tmpl.cost <= 0 || tmpl.cost > defBudget || tmpl.movementPoints <= 0)
                                        continue;
                                    const int mappedGrid = (tmpl.gridId >= 0 && !m_prodGridToLocalGrid.empty())
                                        ? (static_cast<std::size_t>(tmpl.gridId) < m_prodGridToLocalGrid.size()
                                               ? m_prodGridToLocalGrid[static_cast<std::size_t>(tmpl.gridId)] : -1)
                                        : tmpl.gridId;
                                    const int tGrid = (mappedGrid >= 0 && static_cast<std::size_t>(mappedGrid) < m_local.grids.size())
                                        ? mappedGrid : capGrid;
                                    if (tGrid < 0 || static_cast<std::size_t>(tGrid) >= m_local.grids.size())
                                        continue;
                                    const int td = gridTileDistance(tGrid, df, pt, true);
                                    if (td < UNIFIED_UNREACHABLE_COST && td <= tmpl.movementPoints * factoryWindow)
                                        minReachCost = std::min(minReachCost, tmpl.cost);
                                }
                                if (minReachCost < std::numeric_limits<MilliFunds>::max())
                                    siteThreat = std::min(minReachCost, defBudget);
                            }
                            break;
                        }
                    }
                    if (!matchedProdSite && capGrid >= 0 && static_cast<std::size_t>(capGrid) < m_local.grids.size())
                    {
                        const int fd = gridTileDistance(capGrid, df, pt, false);
                        if (fd < UNIFIED_UNREACHABLE_COST && fd <= MAP_HORIZON_CAPPER_SPEED * FERRY_DEFAULT_CAP_TURNS)
                            siteThreat = UNIFIED_NEUTRAL_PROPERTY_INCOME;
                    }
                    if (siteThreat > bestSpawnThreat)
                        bestSpawnThreat = siteThreat;
                }
                if (bestSpawnThreat > 0)
                    out.enemyGuardCap += bestSpawnThreat;
            }
            if (out.enemyGuardCap <= 0)
                return out;
            MilliFunds attackerEscortCap = 0;
            for (int aKi = 0; aKi < static_cast<int>(m_local.units.size()); ++aKi)
            {
                const auto & ap = m_local.units[static_cast<std::size_t>(aKi)];
                if (!ap.present || (ap.enemy != forEnemy) || ap.capper || !ap.hasNativeWeapon || ap.tile == INVALID_TILE)
                    continue;
                // Distant indirects cannot occupy the landing tile or prevent E0 melee strikes on an unloaded capper.
                const auto [aMinR, aMaxR] = unitAttackRange(aKi);
                (void)aMaxR;
                if (aMinR > 1)
                    continue;
                if (!out.guardEnemyKis.empty() && (m_local.weapon || m_local.weaponSlots))
                {
                    bool canHurtAnyGuard = false;
                    for (const int gKi : out.guardEnemyKis)
                    {
                        if (maxWeaponBaseDamage(aKi, gKi, aMinR) > 0.0)
                        {
                            canHurtAnyGuard = true;
                            break;
                        }
                    }
                    if (!canHurtAnyGuard)
                        continue;
                }
                if (canStrikeTileWithinTurns(aKi, pt, FERRY_DEFAULT_CAP_TURNS))
                    attackerEscortCap += std::max<MilliFunds>(1, ap.replacementCost);
            }
            out.guarded = defenderOccupied || (out.enemyGuardCap > attackerEscortCap);
            return out;
        };

        struct ThreatenedOwnInfo
        {
            bool threatened{false};
            int threatCapTurn{UNIFIED_UNREACHABLE_COST};
            MilliFunds threatCap{0};
            std::vector<int> threatKis;
        };
        const auto inspectThreatenedOwnProp = [&](TilePoint pt, bool forEnemy) -> ThreatenedOwnInfo {
            ThreatenedOwnInfo out;
            for (int oKi = 0; oKi < static_cast<int>(m_local.units.size()); ++oKi)
            {
                const auto & op = m_local.units[static_cast<std::size_t>(oKi)];
                if (!op.present || (op.enemy == forEnemy) || op.tile == INVALID_TILE)
                    continue;
                if (op.capper)
                {
                    if (op.tile == pt && oKi < static_cast<int>(m_knowledge.units().size()) &&
                        m_knowledge.units()[static_cast<std::size_t>(oKi)].capturePoints > 0)
                    {
                        const auto & ku = m_knowledge.units()[static_cast<std::size_t>(oKi)];
                        const int rate = std::max(1, ku.captureRate > 0 ? ku.captureRate : UNIT_HP_STEPS);
                        const int remTurns = std::max(1, (capPts - ku.capturePoints + rate - 1) / rate);
                        out.threatCapTurn = std::min(out.threatCapTurn, remTurns);
                        out.threatCap += std::max<MilliFunds>(1, op.replacementCost);
                        out.threatKis.push_back(oKi);
                        continue;
                    }
                    const int oGrid = pawnTravelGrid(op);
                    if (oGrid >= 0 && static_cast<std::size_t>(oGrid) < m_local.grids.size())
                    {
                        const int d = gridTileDistance(oGrid, op.tile, pt, false);
                        if (d < UNIFIED_UNREACHABLE_COST)
                        {
                            const int mv = std::max(1, op.movement);
                            const int walkT = d <= mv ? 0 : (d - 1) / mv;
                            if (walkT <= FERRY_DEFENSE_THREAT_WALK_TURNS)
                            {
                                out.threatCapTurn = std::min(out.threatCapTurn, walkT + FERRY_DEFAULT_CAP_TURNS);
                                out.threatCap += std::max<MilliFunds>(1, op.replacementCost);
                                out.threatKis.push_back(oKi);
                            }
                        }
                    }
                }
                else if (op.transportCapacity && op.loadedUnitCount > 0)
                {
                    const int trGrid = pawnTravelGrid(op);
                    if (trGrid >= 0 && static_cast<std::size_t>(trGrid) < m_local.grids.size())
                    {
                        const int d = gridTileDistance(trGrid, op.tile, pt, true);
                        if (d < UNIFIED_UNREACHABLE_COST && d <= std::max(1, op.movement))
                        {
                            for (const int cKi : op.loadedCargoKis)
                            {
                                if (cKi < 0 || static_cast<std::size_t>(cKi) >= m_local.units.size())
                                    continue;
                                const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
                                if (!cp.capper)
                                    continue;
                                const int unloadDelay = m_local.transporterRefresh ? 0 : 1;
                                out.threatCapTurn = std::min(out.threatCapTurn, 1 + unloadDelay + FERRY_DEFAULT_CAP_TURNS);
                                out.threatCap += std::max<MilliFunds>(1, cp.replacementCost);
                                out.threatKis.push_back(cKi);
                            }
                        }
                    }
                }
            }
            if (out.threatKis.empty())
                return out;
            // Include opposing combat escorts guarding the threatened landing zone.
            for (int oKi = 0; oKi < static_cast<int>(m_local.units.size()); ++oKi)
            {
                const auto & op = m_local.units[static_cast<std::size_t>(oKi)];
                if (!op.present || (op.enemy == forEnemy) || op.capper || !op.hasNativeWeapon || op.tile == INVALID_TILE)
                    continue;
                if (canStrikeTileWithinTurns(oKi, pt, FERRY_DEFAULT_CAP_TURNS))
                {
                    out.threatCap += std::max<MilliFunds>(1, op.replacementCost);
                    out.threatKis.push_back(oKi);
                }
            }
            MilliFunds localDefenseCap = 0;
            for (int aKi = 0; aKi < static_cast<int>(m_local.units.size()); ++aKi)
            {
                const auto & ap = m_local.units[static_cast<std::size_t>(aKi)];
                if (!ap.present || (ap.enemy != forEnemy) || !ap.hasNativeWeapon || ap.tile == INVALID_TILE)
                    continue;
                if (!canStrikeTileWithinTurns(aKi, pt, FERRY_DEFAULT_CAP_TURNS))
                    continue;
                if (m_local.weapon || m_local.weaponSlots)
                {
                    const auto [aMinR, aMaxR] = unitAttackRange(aKi);
                    (void)aMaxR;
                    bool canHurtAny = false;
                    for (const int tKi : out.threatKis)
                    {
                        if (maxWeaponBaseDamage(aKi, tKi, aMinR) > 0.0)
                        {
                            canHurtAny = true;
                            break;
                        }
                    }
                    if (!canHurtAny)
                        continue;
                }
                localDefenseCap += std::max<MilliFunds>(1, ap.replacementCost);
            }
            out.threatened = out.threatCap > localDefenseCap;
            return out;
        };

        // Collect all unowned capturable properties and threatened own properties for friendly transports [0, friendlyPropEnd).
        for (const auto & prop : m_properties)
        {
            if (!prop.capturable)
                continue;
            const Relation rel = m_knowledge.relation(prop.ownerId);
            const TilePoint pt{prop.x, prop.y};
            const MilliFunds swing = propertyOneTurnSwingAt(pt);
            MilliFunds stratBonus = 0;
            if (m_productionModel != nullptr && m_productionModel->valid())
            {
                if (prop.canProduce)
                    stratBonus += m_productionModel->siteCaptureProductionSurplus(pt, 0, baseHorizon);
                stratBonus += m_productionModel->combatBonusCaptureValue(pt, 0, baseHorizon);
            }
            if (prop.objective == ObjectiveKind::Headquarters)
                stratBonus += UNIFIED_NEUTRAL_PROPERTY_INCOME * baseHorizon;
            if (swing <= 0 && stratBonus <= 0)
                continue;
            if (rel == Relation::Own || rel == Relation::Allied)
            {
                ThreatenedOwnInfo defInfo = inspectThreatenedOwnProp(pt, false);
                if (defInfo.threatened && !defInfo.threatKis.empty())
                {
                    m_guardedFerryProperties.push_back(GuardedFerryPropertyEntry{
                        pt, swing, stratBonus, UNIFIED_UNREACHABLE_COST, defInfo.threatCap,
                        std::move(defInfo.threatKis), true, defInfo.threatCapTurn, UNIFIED_UNREACHABLE_COST});
                }
                continue;
            }
            GuardedPropInfo guardInfo = inspectGuardFerryProp(pt, rel, false);
            int bestWalkTurn = UNIFIED_UNREACHABLE_COST;
            int bestWalkerKi = NO_UNIT;
            int secondBestWalkTurn = UNIFIED_UNREACHABLE_COST;
            for (int cKi = 0; cKi < static_cast<int>(m_local.units.size()); ++cKi)
            {
                const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
                if (!cp.present || cp.enemy || !cp.capper || cp.tile == INVALID_TILE)
                    continue;
                int candTurn = UNIFIED_UNREACHABLE_COST;
                if (cp.tile == pt && cKi < static_cast<int>(m_knowledge.units().size()) &&
                    m_knowledge.units()[static_cast<std::size_t>(cKi)].capturePoints > 0)
                {
                    const auto & ku = m_knowledge.units()[static_cast<std::size_t>(cKi)];
                    const int rate = std::max(1, ku.captureRate > 0 ? ku.captureRate : UNIT_HP_STEPS);
                    candTurn = std::max(0, (capPts - ku.capturePoints + rate - 1) / rate);
                }
                else
                {
                    const int cGrid = pawnTravelGrid(cp);
                    if (cGrid < 0 || cGrid >= static_cast<int>(m_local.grids.size()))
                        continue;
                    const int d = gridTileDistance(cGrid, cp.tile, pt, false);
                    if (d >= UNIFIED_UNREACHABLE_COST)
                        continue;
                    const int mv = std::max(1, cp.movement);
                    // A capper within 1 move walks onto the property and starts capturing on the same turn.
                    const int walkT = d <= mv ? 0 : (d - 1) / mv;
                    candTurn = walkT + FERRY_DEFAULT_CAP_TURNS;
                }
                if (candTurn < bestWalkTurn)
                {
                    secondBestWalkTurn = bestWalkTurn;
                    bestWalkTurn = candTurn;
                    bestWalkerKi = cKi;
                }
                else if (candTurn < secondBestWalkTurn)
                {
                    secondBestWalkTurn = candTurn;
                }
            }
            if (guardInfo.guarded)
            {
                if (!guardInfo.guardEnemyKis.empty())
                {
                    m_guardedFerryProperties.push_back(GuardedFerryPropertyEntry{
                        pt, swing, stratBonus, bestWalkTurn, guardInfo.enemyGuardCap,
                        std::move(guardInfo.guardEnemyKis), false, UNIFIED_UNREACHABLE_COST, UNIFIED_UNREACHABLE_COST});
                }
                continue;
            }
            m_ferryProperties.push_back({pt, swing, stratBonus, bestWalkTurn, bestWalkerKi, secondBestWalkTurn});
        }
        const std::size_t friendlyPropEnd = m_ferryProperties.size();
        m_friendlyFerryPropEnd = friendlyPropEnd;
        const std::size_t friendlyGuardedEnd = m_guardedFerryProperties.size();
        m_friendlyGuardedPropEnd = friendlyGuardedEnd;

        // Symmetrically collect enemy-targetable properties [friendlyPropEnd, end) and friendly units for enemy transports.
        std::vector<int> friendlyTargetKis;
        if (anyEnemyTransport)
        {
            for (const auto & prop : m_properties)
            {
                if (!prop.capturable)
                    continue;
                const Relation rel = m_knowledge.relation(prop.ownerId);
                const TilePoint pt{prop.x, prop.y};
                const MilliFunds swing = propertyOneTurnSwingAt(pt);
                MilliFunds stratBonus = 0;
                if (m_productionModel != nullptr && m_productionModel->valid())
                {
                    if (prop.canProduce)
                        stratBonus += m_productionModel->siteCaptureProductionSurplus(pt, 0, baseHorizon);
                    stratBonus += m_productionModel->combatBonusCaptureValue(pt, 0, baseHorizon);
                }
                if (prop.objective == ObjectiveKind::Headquarters &&
                    (rel == Relation::Own || rel == Relation::Allied || rel == Relation::Enemy))
                    stratBonus += UNIFIED_NEUTRAL_PROPERTY_INCOME * baseHorizon;
                if (swing <= 0 && stratBonus <= 0)
                    continue;
                if (rel == Relation::Enemy)
                {
                    ThreatenedOwnInfo defInfo = inspectThreatenedOwnProp(pt, true);
                    if (defInfo.threatened && !defInfo.threatKis.empty())
                    {
                        m_guardedFerryProperties.push_back(GuardedFerryPropertyEntry{
                            pt, swing, stratBonus, UNIFIED_UNREACHABLE_COST, defInfo.threatCap,
                            std::move(defInfo.threatKis), true, defInfo.threatCapTurn, UNIFIED_UNREACHABLE_COST});
                    }
                    continue;
                }
                GuardedPropInfo guardInfo = inspectGuardFerryProp(pt, rel, true);
                int bestEnemyWalkTurn = UNIFIED_UNREACHABLE_COST;
                int bestEnemyWalkerKi = NO_UNIT;
                int secondBestEnemyWalkTurn = UNIFIED_UNREACHABLE_COST;
                for (int cKi = 0; cKi < static_cast<int>(m_local.units.size()); ++cKi)
                {
                    const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
                    if (!cp.present || !cp.enemy || !cp.capper || cp.tile == INVALID_TILE)
                        continue;
                    const int cGrid = pawnTravelGrid(cp);
                    if (cGrid < 0 || cGrid >= static_cast<int>(m_local.grids.size()))
                        continue;
                    const int d = gridTileDistance(cGrid, cp.tile, pt, false);
                    if (d >= UNIFIED_UNREACHABLE_COST)
                        continue;
                    const int mv = std::max(1, cp.movement);
                    const int walkT = d <= mv ? 0 : (d - 1) / mv;
                    const int candTurn = walkT + FERRY_DEFAULT_CAP_TURNS;
                    if (candTurn < bestEnemyWalkTurn)
                    {
                        secondBestEnemyWalkTurn = bestEnemyWalkTurn;
                        bestEnemyWalkTurn = candTurn;
                        bestEnemyWalkerKi = cKi;
                    }
                    else if (candTurn < secondBestEnemyWalkTurn)
                    {
                        secondBestEnemyWalkTurn = candTurn;
                    }
                }
                if (guardInfo.guarded)
                {
                    if (!guardInfo.guardEnemyKis.empty())
                    {
                        m_guardedFerryProperties.push_back(GuardedFerryPropertyEntry{
                            pt, swing, stratBonus, bestEnemyWalkTurn, guardInfo.enemyGuardCap,
                            std::move(guardInfo.guardEnemyKis), false, UNIFIED_UNREACHABLE_COST, UNIFIED_UNREACHABLE_COST});
                    }
                    continue;
                }
                m_ferryProperties.push_back({pt, swing, stratBonus, bestEnemyWalkTurn, bestEnemyWalkerKi, secondBestEnemyWalkTurn});
            }
            for (int fKi = 0; fKi < static_cast<int>(m_local.units.size()); ++fKi)
            {
                const auto & up = m_local.units[static_cast<std::size_t>(fKi)];
                if (!up.present || up.enemy || up.tile == INVALID_TILE)
                    continue;
                friendlyTargetKis.push_back(fKi);
            }
        }

        // Precompute reverse distance tables from each ferry property and target front per unique passenger grid.
        std::map<int, std::vector<const std::vector<std::int32_t> *>> propDistByPGrid;
        std::map<int, std::vector<const std::vector<std::int32_t> *>> guardedPropDistByPGrid;
        std::map<int, std::vector<const std::vector<std::int32_t> *>> enemyAdjDistByPGrid;
        std::map<int, std::vector<const std::vector<std::int32_t> *>> friendlyAdjDistByPGrid;
        const auto ensurePassengerGridDists = [&](int pGridId, bool forCapper, bool isEnemyTr) {
            if (pGridId < 0 || pGridId >= static_cast<int>(m_local.grids.size()))
                return;
            if (forCapper && !propDistByPGrid.contains(pGridId))
            {
                auto & vec = propDistByPGrid[pGridId];
                vec.resize(m_ferryProperties.size(), nullptr);
                for (std::size_t pi = 0; pi < m_ferryProperties.size(); ++pi)
                {
                    const TilePoint pt = m_ferryProperties[pi].tile;
                    if (pt.x >= 0 && pt.x < m_local.width && pt.y >= 0 && pt.y < m_local.height)
                        vec[pi] = reverseTileDistField(pGridId, pt, false);
                }
            }
            if (!forCapper && !guardedPropDistByPGrid.contains(pGridId))
            {
                auto & gVec = guardedPropDistByPGrid[pGridId];
                gVec.resize(m_guardedFerryProperties.size(), nullptr);
                for (std::size_t gpi = 0; gpi < m_guardedFerryProperties.size(); ++gpi)
                {
                    const TilePoint pt = m_guardedFerryProperties[gpi].tile;
                    if (pt.x >= 0 && pt.x < m_local.width && pt.y >= 0 && pt.y < m_local.height)
                        gVec[gpi] = reverseTileDistField(pGridId, pt, false);
                }
            }
            if (!forCapper && !isEnemyTr && !enemyAdjDistByPGrid.contains(pGridId))
            {
                auto & eVec = enemyAdjDistByPGrid[pGridId];
                eVec.resize(m_forwardEnemies.size(), nullptr);
                for (std::size_t fi = 0; fi < m_forwardEnemies.size(); ++fi)
                {
                    const TilePoint et = m_forwardEnemies[fi].initialTile;
                    if (et.x >= 0 && et.x < m_local.width && et.y >= 0 && et.y < m_local.height)
                        eVec[fi] = reverseTileDistField(pGridId, et, true);
                }
            }
            if (!forCapper && isEnemyTr && !friendlyAdjDistByPGrid.contains(pGridId))
            {
                auto & fVec = friendlyAdjDistByPGrid[pGridId];
                fVec.resize(friendlyTargetKis.size(), nullptr);
                for (std::size_t fi = 0; fi < friendlyTargetKis.size(); ++fi)
                {
                    const TilePoint ft = m_local.units[static_cast<std::size_t>(friendlyTargetKis[fi])].tile;
                    if (ft.x >= 0 && ft.x < m_local.width && ft.y >= 0 && ft.y < m_local.height)
                        fVec[fi] = reverseTileDistField(pGridId, ft, true);
                }
            }
        };

        int minIslandFerryEta = UNIFIED_UNREACHABLE_COST;
        const auto cellIdxOf = [&](TilePoint t) -> std::size_t {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_local.width) +
                   static_cast<std::size_t>(t.x);
        };
        std::vector<std::uint8_t> passReach(m_cellCount, 0);
        std::vector<std::uint32_t> passBfsQueue;
        passBfsQueue.reserve(m_cellCount);
        std::vector<std::uint8_t> uCacheState;
        std::vector<MilliFunds> uRankCache;
        std::vector<std::vector<std::pair<int, int>>> uPropsCache;
        std::vector<std::vector<std::pair<int, int>>> uEnemiesCache;
        std::vector<std::vector<std::pair<int, int>>> uGuardedCache;
        std::vector<int> uMinEnemyCache;
        std::vector<MilliFunds> uMaxEnemyCapCache;

        for (const int trKi : transportKis)
        {
            const auto & trPawn = m_local.units[static_cast<std::size_t>(trKi)];
            const int trGridId = pawnTravelGrid(trPawn);
            if (trGridId < 0 || trGridId >= static_cast<int>(m_local.grids.size()))
                continue;
            const auto & trGrid = m_local.grids[static_cast<std::size_t>(trGridId)];
            const int trMove = std::max(1, trPawn.movement);

            FriendlyTransportPlanInfo info;
            info.trKi = trKi;
            info.trGridId = trGridId;
            info.trMove = trMove;
            info.loadingPlace = trPawn.loadingPlace;

            const auto loadMaskIt = m_local.transportLoadTerrainMask.find(trKi);
            const auto unloadMaskIt = m_local.transportUnloadTerrainMask.find(trKi);
            const auto canLoadAt = [&](TilePoint t) -> bool {
                if (!tileEnterable(trGrid, t))
                    return false;
                if (loadMaskIt != m_local.transportLoadTerrainMask.end())
                {
                    const std::size_t idx = cellIdxOf(t);
                    if (idx < loadMaskIt->second.size() && loadMaskIt->second[idx] == 0)
                        return false;
                }
                return true;
            };
            const auto canUnloadAt = [&](TilePoint t) -> bool {
                if (!tileEnterable(trGrid, t))
                    return false;
                if (unloadMaskIt != m_local.transportUnloadTerrainMask.end())
                {
                    const std::size_t idx = cellIdxOf(t);
                    if (idx < unloadMaskIt->second.size() && unloadMaskIt->second[idx] == 0)
                        return false;
                }
                return true;
            };

            // Collect unique (passengerGridId, isCapper) pairs across loaded cargo and compatible passengers.
            std::vector<std::pair<int, bool>> passengerSpecs;
            const auto addSpecPair = [&](int pGrid, bool capFlag) {
                if (pGrid < 0 || pGrid >= static_cast<int>(m_local.grids.size()))
                    return;
                const std::pair<int, bool> spec{pGrid, capFlag};
                if (std::ranges::find(passengerSpecs, spec) == passengerSpecs.end())
                    passengerSpecs.push_back(spec);
            };
            const auto addSpec = [&](int pKi) {
                if (pKi < 0 || pKi >= static_cast<int>(m_local.units.size()))
                    return;
                const auto & p = m_local.units[static_cast<std::size_t>(pKi)];
                const int pGrid = pawnTravelGrid(p);
                addSpecPair(pGrid, p.capper);
                if (p.transportCapacity && p.loadingPlace > 0)
                {
                    addSpecPair(pGrid, true);
                    addSpecPair(pGrid, false);
                }
            };
            for (const int cKi : trPawn.loadedCargoKis)
                addSpec(cKi);
            for (const int pKi : trPawn.compatiblePassengerKis)
                addSpec(pKi);

            const bool isEnemyTr = trPawn.enemy;
            // Virtual factory-buildable passengers (generic capability match via production templates; zero hardcoded unit IDs).
            if (m_productionModel != nullptr && m_productionModel->valid() &&
                trKi >= 0 && trKi < static_cast<int>(m_knowledge.units().size()))
            {
                const auto & prodIn = m_productionModel->input();
                const QString & trUnitId = m_knowledge.units()[static_cast<std::size_t>(trKi)].unitId;
                const ProductionUnitTemplate * trTmpl = nullptr;
                for (const auto & tmpl : prodIn.templates)
                {
                    if (tmpl.unitId == trUnitId && !tmpl.transportableTemplateIndices.empty())
                    {
                        trTmpl = &tmpl;
                        break;
                    }
                }
                if (trTmpl != nullptr)
                {
                    for (const auto & site : prodIn.sites)
                    {
                        const OwnerSign wantOwner = isEnemyTr ? OwnerSign::Enemy : OwnerSign::Ours;
                        if (site.owner != wantOwner)
                            continue;
                        if (site.tile.x < 0 || site.tile.x >= m_local.width ||
                            site.tile.y < 0 || site.tile.y >= m_local.height)
                            continue;
                        bool oppOccupied = false;
                        for (const auto & up : m_local.units)
                        {
                            if (up.present && up.enemy != isEnemyTr && up.tile == site.tile)
                            {
                                oppOccupied = true;
                                break;
                            }
                        }
                        if (oppOccupied)
                            continue;
                        const MilliFunds siteFunds = isEnemyTr ? site.ownerAvailableFunds : prodIn.currentFunds;
                        int bestCapIdx = -1;
                        MilliFunds bestCapCost = std::numeric_limits<MilliFunds>::max();
                        int bestCombatIdx = -1;
                        MilliFunds bestCombatCost = 0;
                        for (const int tIdx : site.buildableTemplateIndices)
                        {
                            if (tIdx < 0 || static_cast<std::size_t>(tIdx) >= prodIn.templates.size())
                                continue;
                            if (std::ranges::find(trTmpl->transportableTemplateIndices, tIdx) ==
                                trTmpl->transportableTemplateIndices.end())
                                continue;
                            const auto & pt = prodIn.templates[static_cast<std::size_t>(tIdx)];
                            const int mappedGrid = (pt.gridId >= 0 && !m_prodGridToLocalGrid.empty())
                                ? (static_cast<std::size_t>(pt.gridId) < m_prodGridToLocalGrid.size()
                                       ? m_prodGridToLocalGrid[static_cast<std::size_t>(pt.gridId)] : -1)
                                : pt.gridId;
                            if (mappedGrid < 0 || static_cast<std::size_t>(mappedGrid) >= m_local.grids.size() ||
                                pt.movementPoints <= 0 || pt.cost <= 0 || pt.cost > siteFunds)
                                continue;
                            if (pt.canCapture)
                            {
                                if (pt.cost < bestCapCost)
                                {
                                    bestCapCost = pt.cost;
                                    bestCapIdx = tIdx;
                                }
                            }
                            else if (pt.hasWeapons)
                            {
                                if (pt.cost > bestCombatCost)
                                {
                                    bestCombatCost = pt.cost;
                                    bestCombatIdx = tIdx;
                                }
                            }
                        }
                        const auto pushVirtual = [&](int tIdx, bool asCapper) {
                            if (tIdx < 0)
                                return;
                            const auto & pt = prodIn.templates[static_cast<std::size_t>(tIdx)];
                            const int vGrid = (pt.gridId >= 0 && !m_prodGridToLocalGrid.empty())
                                ? (static_cast<std::size_t>(pt.gridId) < m_prodGridToLocalGrid.size()
                                       ? m_prodGridToLocalGrid[static_cast<std::size_t>(pt.gridId)] : -1)
                                : pt.gridId;
                            if (vGrid < 0 || static_cast<std::size_t>(vGrid) >= m_local.grids.size())
                                return;
                            const int effRate = std::max(1, pt.captureRate > 0 ? pt.captureRate : UNIT_HP_STEPS);
                            const int vCapTurns = asCapper ? ((capPts + effRate - 1) / effRate) : FERRY_DEFAULT_CAP_TURNS;
                            info.virtualPassengers.push_back(VirtualFactoryPassenger{
                                .siteTile = site.tile,
                                .templateIdx = tIdx,
                                .gridId = vGrid,
                                .movement = std::max(1, pt.movementPoints),
                                .capTurns = vCapTurns,
                                .isCapper = asCapper,
                                .isCombat = !asCapper,
                                .cost = pt.cost,
                                .enemy = isEnemyTr,
                            });
                            addSpecPair(vGrid, asCapper);
                        };
                        pushVirtual(bestCapIdx, true);
                        pushVirtual(bestCombatIdx, false);
                    }
                }
            }
            if (passengerSpecs.empty())
                continue;

            std::vector<std::int32_t> trOriginFwdFallback;
            const std::vector<std::int32_t> * trOriginFwdPtr = nullptr;
            if (trPawn.tile.x >= 0 && trPawn.tile.x < m_local.width &&
                trPawn.tile.y >= 0 && trPawn.tile.y < m_local.height)
            {
                trOriginFwdPtr = reverseTileDistField(trGridId, trPawn.tile, false);
            }
            else
            {
                const std::array<TilePoint, 1> trOriginArr{trPawn.tile};
                trOriginFwdFallback = buildReversePathDistances(trGridId, trOriginArr);
                trOriginFwdPtr = &trOriginFwdFallback;
            }
            const auto & trOriginFwd = *trOriginFwdPtr;
            const std::size_t propBegin = isEnemyTr ? friendlyPropEnd : 0;
            const std::size_t propEnd = isEnemyTr ? m_ferryProperties.size() : friendlyPropEnd;

            for (const auto & [pGridId, isCapper] : passengerSpecs)
            {
                ensurePassengerGridDists(pGridId, isCapper, isEnemyTr);
                const auto & pGrid = m_local.grids[static_cast<std::size_t>(pGridId)];
                int maxCapMoveForGrid = MAP_HORIZON_CAPPER_SPEED;
                if (isCapper)
                {
                    for (const int cKi : trPawn.loadedCargoKis)
                        if (cKi >= 0 && cKi < static_cast<int>(m_local.units.size()) &&
                            pawnTravelGrid(m_local.units[static_cast<std::size_t>(cKi)]) == pGridId)
                            maxCapMoveForGrid = std::max(maxCapMoveForGrid, m_local.units[static_cast<std::size_t>(cKi)].movement);
                    for (const int pKi : trPawn.compatiblePassengerKis)
                        if (pKi >= 0 && pKi < static_cast<int>(m_local.units.size()) &&
                            pawnTravelGrid(m_local.units[static_cast<std::size_t>(pKi)]) == pGridId)
                            maxCapMoveForGrid = std::max(maxCapMoveForGrid, m_local.units[static_cast<std::size_t>(pKi)].movement);
                }
                const int minDropActTurn = (trPawn.loadedUnitCount > 0)
                    ? (m_local.transporterRefresh ? 0 : 1)
                    : (m_local.transporterRefresh ? 1 : 2);

                struct CandidateDrop
                {
                    TilePoint dropTile{INVALID_TILE};
                    TilePoint unloadTile{INVALID_TILE};
                    MilliFunds rankValue{0};
                    int trOriginDist{UNIFIED_UNREACHABLE_COST};
                    std::vector<std::pair<int, int>> propWalkCosts;
                    std::vector<std::pair<int, int>> reachableEnemies;
                    std::vector<std::pair<int, int>> guardedPropWalkCosts;
                    int minEnemyWalkCost{UNIFIED_UNREACHABLE_COST};
                    MilliFunds maxEnemyCapAtDrop{0};
                };
                std::vector<CandidateDrop> rawDrops;
                if (isCapper)
                {
                    uCacheState.assign(m_cellCount, 0);
                    uRankCache.assign(m_cellCount, 0);
                    uPropsCache.resize(m_cellCount);
                }
                else
                {
                    uCacheState.assign(m_cellCount, 0);
                    uRankCache.assign(m_cellCount, 0);
                    uEnemiesCache.resize(m_cellCount);
                    uGuardedCache.resize(m_cellCount);
                    uMinEnemyCache.assign(m_cellCount, UNIFIED_UNREACHABLE_COST);
                    uMaxEnemyCapCache.assign(m_cellCount, 0);
                }
                for (int y = 0; y < m_local.height; ++y)
                {
                    for (int x = 0; x < m_local.width; ++x)
                    {
                        const TilePoint d{x, y};
                        if (!canUnloadAt(d) || !tileEnterable(pGrid, d))
                            continue;
                        const std::size_t dIdx = cellIdxOf(d);
                        const int trOriginDist = dIdx < trOriginFwd.size() &&
                            trOriginFwd[dIdx] < std::numeric_limits<std::int32_t>::max()
                            ? trOriginFwd[dIdx] : UNIFIED_UNREACHABLE_COST;
                        if (trOriginDist >= UNIFIED_UNREACHABLE_COST)
                            continue;
                        for (const EntryDirection dir : ENTRY_DIRECTIONS)
                        {
                            const StepVector step = entryStep(dir);
                            const TilePoint u{x + step.dx, y + step.dy};
                            if (u.x < 0 || u.x >= m_local.width || u.y < 0 || u.y >= m_local.height)
                                continue;
                            if (!tileEnterable(pGrid, u))
                                continue;
                            const std::size_t uIdx = cellIdxOf(u);
                            CandidateDrop cd;
                            cd.dropTile = d;
                            cd.unloadTile = u;
                            cd.trOriginDist = trOriginDist;
                            if (isCapper)
                            {
                                if (uCacheState[uIdx] == 0)
                                {
                                    auto & cachedProps = uPropsCache[uIdx];
                                    cachedProps.clear();
                                    MilliFunds uRank = 0;
                                    const auto & pDists = propDistByPGrid[pGridId];
                                    for (std::size_t pi = propBegin; pi < propEnd; ++pi)
                                    {
                                        const auto * distVec = pDists[pi];
                                        if (distVec == nullptr || uIdx >= distVec->size() ||
                                            (*distVec)[uIdx] >= std::numeric_limits<std::int32_t>::max())
                                            continue;
                                        const int cost = (*distVec)[uIdx];
                                        const auto & fp = m_ferryProperties[pi];
                                        // Exact dominance prune against secondBestWalkTurn so a loading best-walker still sees its island drops.
                                        const int minWalkT = cost <= maxCapMoveForGrid ? 0 : (cost - 1) / maxCapMoveForGrid;
                                        const int minOwnT = minDropActTurn + minWalkT + FERRY_DEFAULT_CAP_TURNS;
                                        if (fp.secondBestWalkTurn >= UNIFIED_UNREACHABLE_COST || minOwnT < fp.secondBestWalkTurn)
                                        {
                                            cachedProps.emplace_back(static_cast<int>(pi), cost);
                                            const MilliFunds propScore =
                                                fp.oneTurnSwing * baseHorizon + fp.strategicBonus;
                                            uRank += propScore / std::max(1, 1 + cost);
                                        }
                                    }
                                    if (cachedProps.empty())
                                    {
                                        uCacheState[uIdx] = 1;
                                    }
                                    else
                                    {
                                        std::ranges::sort(cachedProps, [](const auto & a, const auto & b) {
                                            return a.second < b.second;
                                        });
                                        uRankCache[uIdx] = uRank;
                                        uCacheState[uIdx] = 2;
                                    }
                                }
                                if (uCacheState[uIdx] == 1)
                                    continue;
                                cd.propWalkCosts = uPropsCache[uIdx];
                                cd.rankValue = uRankCache[uIdx];
                                if (cd.propWalkCosts.front().second < UNIFIED_UNREACHABLE_COST &&
                                    m_ferryProperties[static_cast<std::size_t>(cd.propWalkCosts.front().first)].walkClaimTurn >=
                                        UNIFIED_UNREACHABLE_COST)
                                {
                                    const int sailT = std::max(1, (trOriginDist + trMove - 1) / trMove);
                                    const int firstCost = cd.propWalkCosts.front().second;
                                    const int walkT = firstCost <= MAP_HORIZON_CAPPER_SPEED
                                        ? 0 : (firstCost - 1) / MAP_HORIZON_CAPPER_SPEED;
                                    minIslandFerryEta = std::min(minIslandFerryEta, sailT + walkT);
                                }
                            }
                            else
                            {
                                if (uCacheState[uIdx] == 0)
                                {
                                    auto & cEnemies = uEnemiesCache[uIdx];
                                    auto & cGuarded = uGuardedCache[uIdx];
                                    cEnemies.clear();
                                    cGuarded.clear();
                                    int minECost = UNIFIED_UNREACHABLE_COST;
                                    MilliFunds maxECap = 0;
                                    MilliFunds uRank = 0;
                                    if (!isEnemyTr)
                                    {
                                        const auto & eDists = enemyAdjDistByPGrid[pGridId];
                                        for (std::size_t fi = 0; fi < m_forwardEnemies.size(); ++fi)
                                        {
                                            const auto * distVec = eDists[fi];
                                            if (distVec == nullptr || uIdx >= distVec->size() ||
                                                (*distVec)[uIdx] >= std::numeric_limits<std::int32_t>::max())
                                                continue;
                                            const int cost = (*distVec)[uIdx];
                                            const auto & fe = m_forwardEnemies[fi];
                                            cEnemies.emplace_back(fe.ki, cost);
                                            if (cost < minECost)
                                                minECost = cost;
                                            if (fe.cost > maxECap)
                                                maxECap = fe.cost;
                                            uRank += fe.cost / std::max(1, 1 + cost);
                                        }
                                    }
                                    else
                                    {
                                        const auto & fDists = friendlyAdjDistByPGrid[pGridId];
                                        for (std::size_t fi = 0; fi < friendlyTargetKis.size(); ++fi)
                                        {
                                            const auto * distVec = fDists[fi];
                                            if (distVec == nullptr || uIdx >= distVec->size() ||
                                                (*distVec)[uIdx] >= std::numeric_limits<std::int32_t>::max())
                                                continue;
                                            const int cost = (*distVec)[uIdx];
                                            const int fKi = friendlyTargetKis[fi];
                                            const MilliFunds fCost = m_local.units[static_cast<std::size_t>(fKi)].replacementCost;
                                            cEnemies.emplace_back(fKi, cost);
                                            if (cost < minECost)
                                                minECost = cost;
                                            if (fCost > maxECap)
                                                maxECap = fCost;
                                            uRank += fCost / std::max(1, 1 + cost);
                                        }
                                    }
                                    const std::size_t gBegin = isEnemyTr ? friendlyGuardedEnd : 0;
                                    const std::size_t gEnd = isEnemyTr ? m_guardedFerryProperties.size() : friendlyGuardedEnd;
                                    const auto & gDists = guardedPropDistByPGrid[pGridId];
                                    for (std::size_t gpi = gBegin; gpi < gEnd; ++gpi)
                                    {
                                        const auto * distVec = gDists[gpi];
                                        if (distVec == nullptr || uIdx >= distVec->size() ||
                                            (*distVec)[uIdx] >= std::numeric_limits<std::int32_t>::max())
                                            continue;
                                        const int cost = (*distVec)[uIdx];
                                        const auto & gp = m_guardedFerryProperties[gpi];
                                        cGuarded.emplace_back(static_cast<int>(gpi), cost);
                                        const MilliFunds propScore =
                                            gp.oneTurnSwing * baseHorizon + gp.strategicBonus;
                                        uRank += propScore / std::max(1, 1 + cost);
                                    }
                                    if (cEnemies.empty() && cGuarded.empty())
                                    {
                                        uCacheState[uIdx] = 1;
                                    }
                                    else
                                    {
                                        std::ranges::sort(cEnemies, [](const auto & a, const auto & b) {
                                            return a.second < b.second;
                                        });
                                        std::ranges::sort(cGuarded, [](const auto & a, const auto & b) {
                                            return a.second < b.second;
                                        });
                                        uMinEnemyCache[uIdx] = minECost;
                                        uMaxEnemyCapCache[uIdx] = maxECap;
                                        uRankCache[uIdx] = uRank;
                                        uCacheState[uIdx] = 2;
                                    }
                                }
                                if (uCacheState[uIdx] == 1)
                                    continue;
                                cd.reachableEnemies = uEnemiesCache[uIdx];
                                cd.guardedPropWalkCosts = uGuardedCache[uIdx];
                                cd.minEnemyWalkCost = uMinEnemyCache[uIdx];
                                cd.maxEnemyCapAtDrop = uMaxEnemyCapCache[uIdx];
                                cd.rankValue = uRankCache[uIdx];
                                if (!cd.guardedPropWalkCosts.empty() &&
                                    m_guardedFerryProperties[static_cast<std::size_t>(cd.guardedPropWalkCosts.front().first)].walkClaimTurn >=
                                        UNIFIED_UNREACHABLE_COST)
                                {
                                    const int sailT = std::max(1, (trOriginDist + trMove - 1) / trMove);
                                    const int firstCost = cd.guardedPropWalkCosts.front().second;
                                    const int walkT = firstCost <= MAP_HORIZON_CAPPER_SPEED
                                        ? 0 : (firstCost - 1) / MAP_HORIZON_CAPPER_SPEED;
                                    minIslandFerryEta = std::min(minIslandFerryEta, sailT + walkT);
                                }
                            }
                            if (cd.rankValue > 0)
                                rawDrops.push_back(std::move(cd));
                        }
                    }
                }
                std::stable_sort(rawDrops.begin(), rawDrops.end(), [](const CandidateDrop & a, const CandidateDrop & b) {
                    if (a.rankValue != b.rankValue) return a.rankValue > b.rankValue;
                    return a.trOriginDist < b.trOriginDist;
                });
                // Keep best drop per distinct primary target property first, then fill unique dropTiles up to MAX_FERRY_DROP_OPTIONS.
                std::vector<TilePoint> seenDropTiles;
                std::set<int> seenPrimaryProps;
                std::vector<std::uint8_t> rawUsed(rawDrops.size(), 0);
                const std::size_t dropStartIdx = info.drops.size();
                const auto appendDrop = [&](std::size_t ri) {
                    auto & cd = rawDrops[ri];
                    rawUsed[ri] = 1;
                    seenDropTiles.push_back(cd.dropTile);
                    FerryDropOption opt;
                    opt.dropTile = cd.dropTile;
                    opt.unloadTile = cd.unloadTile;
                    opt.passengerGridId = pGridId;
                    opt.forCapper = isCapper;
                    opt.propWalkCosts = std::move(cd.propWalkCosts);
                    opt.reachableEnemies = std::move(cd.reachableEnemies);
                    opt.guardedPropWalkCosts = std::move(cd.guardedPropWalkCosts);
                    opt.minEnemyWalkCost = cd.minEnemyWalkCost;
                    opt.maxEnemyCapAtDrop = cd.maxEnemyCapAtDrop;
                    if (const auto * distPtr = reverseTileDistField(trGridId, cd.dropTile, false))
                        opt.trDistToDrop = *distPtr;
                    else
                    {
                        const std::array<TilePoint, 1> dArr{cd.dropTile};
                        opt.trDistToDrop = buildReversePathDistances(trGridId, dArr);
                    }
                    info.drops.push_back(std::move(opt));
                };
                if (isCapper)
                {
                    for (std::size_t ri = 0; ri < rawDrops.size(); ++ri)
                    {
                        if (info.drops.size() - dropStartIdx >= MAX_FERRY_DROP_OPTIONS)
                            break;
                        const auto & cd = rawDrops[ri];
                        if (cd.propWalkCosts.empty())
                            continue;
                        const int primaryPi = cd.propWalkCosts.front().first;
                        if (seenPrimaryProps.contains(primaryPi) ||
                            std::ranges::find(seenDropTiles, cd.dropTile) != seenDropTiles.end())
                            continue;
                        seenPrimaryProps.insert(primaryPi);
                        appendDrop(ri);
                    }
                }
                for (std::size_t ri = 0; ri < rawDrops.size(); ++ri)
                {
                    if (info.drops.size() - dropStartIdx >= MAX_FERRY_DROP_OPTIONS)
                        break;
                    if (rawUsed[ri] != 0)
                        continue;
                    if (std::ranges::find(seenDropTiles, rawDrops[ri].dropTile) != seenDropTiles.end())
                        continue;
                    appendDrop(ri);
                }

                // Precompute top embark tiles reachable by both transport and compatible live/virtual passengers.
                if (info.drops.size() > dropStartIdx)
                {
                    // Single multi-source forward BFS on pGrid from all live compatible and virtual factory passenger origins.
                    std::fill(passReach.begin(), passReach.end(), 0);
                    passBfsQueue.clear();
                    std::vector<std::pair<TilePoint, int>> embarkSeeds;
                    const auto addEmbarkSeed = [&](TilePoint sTile, int sMove) {
                        if (sTile == INVALID_TILE || !pGrid.onGrid(sTile.x, sTile.y))
                            return;
                        embarkSeeds.emplace_back(sTile, std::max(1, sMove));
                        const std::size_t sIdx = cellIdxOf(sTile);
                        if (passReach[sIdx] == 0)
                        {
                            passReach[sIdx] = 1;
                            passBfsQueue.push_back(static_cast<std::uint32_t>(sIdx));
                        }
                    };
                    for (const int pKi : trPawn.compatiblePassengerKis)
                    {
                        const auto & pp = m_local.units[static_cast<std::size_t>(pKi)];
                        if (pawnTravelGrid(pp) == pGridId)
                            addEmbarkSeed(pp.tile, pp.movement);
                    }
                    for (const auto & vp : info.virtualPassengers)
                    {
                        if (vp.gridId == pGridId && vp.isCapper == isCapper)
                            addEmbarkSeed(vp.siteTile, vp.movement);
                    }
                    for (std::size_t qh = 0; qh < passBfsQueue.size(); ++qh)
                    {
                        const std::size_t cIdx = passBfsQueue[qh];
                        const int cx = static_cast<int>(cIdx % static_cast<std::size_t>(m_local.width));
                        const int cy = static_cast<int>(cIdx / static_cast<std::size_t>(m_local.width));
                        for (const EntryDirection dir : ENTRY_DIRECTIONS)
                        {
                            const StepVector step = entryStep(dir);
                            const int nx = cx + step.dx;
                            const int ny = cy + step.dy;
                            if (!pGrid.onGrid(nx, ny))
                                continue;
                            if (pGrid.cost(nx, ny, dir) == IMPASSABLE_COST)
                                continue;
                            const std::size_t nIdx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(m_local.width) +
                                static_cast<std::size_t>(nx);
                            if (passReach[nIdx] == 0)
                            {
                                passReach[nIdx] = 1;
                                passBfsQueue.push_back(static_cast<std::uint32_t>(nIdx));
                            }
                        }
                    }

                    struct CandidateEmbark
                    {
                        TilePoint tile{INVALID_TILE};
                        int bestDropIdx{-1};
                        int sailCost{UNIFIED_UNREACHABLE_COST};
                        int trOriginDist{UNIFIED_UNREACHABLE_COST};
                        bool onOwnSite{false};
                    };
                    std::vector<CandidateEmbark> rawEmbarks;
                    if (!passBfsQueue.empty())
                    {
                        for (int y = 0; y < m_local.height; ++y)
                        {
                            for (int x = 0; x < m_local.width; ++x)
                            {
                                const TilePoint e{x, y};
                                const std::size_t eIdx = cellIdxOf(e);
                                if (passReach[eIdx] == 0)
                                    continue;
                                if (!canLoadAt(e) || !tileEnterable(pGrid, e))
                                    continue;
                                const bool onOwnSite = !isEnemyTr
                                    ? (m_fast
                                           ? (m_fast->friendlyFactoryIdxByCell[eIdx] >= 0)
                                           : (std::ranges::find(m_friendlyFactories, e) != m_friendlyFactories.end()))
                                    : (m_fast
                                           ? (m_fast->enemyFactoryIdxByCell[eIdx] >= 0)
                                           : (std::ranges::find(m_enemyFactories, e) != m_enemyFactories.end()));
                                const int trOriginDist = eIdx < trOriginFwd.size() &&
                                    trOriginFwd[eIdx] < std::numeric_limits<std::int32_t>::max()
                                    ? trOriginFwd[eIdx] : UNIFIED_UNREACHABLE_COST;
                                if (trOriginDist >= UNIFIED_UNREACHABLE_COST)
                                    continue;
                                // Prefer cross-landmass drops over same-island drops so invaded islands still evacuate/redeploy.
                                int bestOffIslandDIdx = -1;
                                int bestOffIslandSail = UNIFIED_UNREACHABLE_COST;
                                int bestSameIslandDIdx = -1;
                                int bestSameIslandSail = UNIFIED_UNREACHABLE_COST;
                                for (std::size_t di = dropStartIdx; di < info.drops.size(); ++di)
                                {
                                    const auto & drop = info.drops[di];
                                    if (eIdx >= drop.trDistToDrop.size() ||
                                        drop.trDistToDrop[eIdx] >= std::numeric_limits<std::int32_t>::max())
                                        continue;
                                    const int sCost = drop.trDistToDrop[eIdx];
                                    const bool sameLandmass = drop.unloadTile != INVALID_TILE &&
                                        gridTileDistance(pGridId, e, drop.unloadTile, false) < UNIFIED_UNREACHABLE_COST;
                                    if (!sameLandmass)
                                    {
                                        if (sCost < bestOffIslandSail)
                                        {
                                            bestOffIslandSail = sCost;
                                            bestOffIslandDIdx = static_cast<int>(di);
                                        }
                                    }
                                    else if (sCost < bestSameIslandSail)
                                    {
                                        bestSameIslandSail = sCost;
                                        bestSameIslandDIdx = static_cast<int>(di);
                                    }
                                }
                                const int bestDIdx = bestOffIslandDIdx >= 0 ? bestOffIslandDIdx : bestSameIslandDIdx;
                                const int bestSail = bestOffIslandDIdx >= 0 ? bestOffIslandSail : bestSameIslandSail;
                                if (bestDIdx >= 0 && bestSail < UNIFIED_UNREACHABLE_COST)
                                    rawEmbarks.push_back({e, bestDIdx, bestSail, trOriginDist, onOwnSite});
                            }
                        }
                    }
                    // Prefer open non-site tiles, shortest total path, and smallest sailCost (furthest forward toward drop).
                    std::stable_sort(rawEmbarks.begin(), rawEmbarks.end(),
                                     [](const CandidateEmbark & a, const CandidateEmbark & b) {
                        if (a.onOwnSite != b.onOwnSite) return !a.onOwnSite;
                        const int totA = a.trOriginDist + a.sailCost;
                        const int totB = b.trOriginDist + b.sailCost;
                        if (totA != totB) return totA < totB;
                        if (a.sailCost != b.sailCost) return a.sailCost < b.sailCost;
                        return a.trOriginDist < b.trOriginDist;
                    });
                    std::vector<std::uint8_t> rawEmbUsed(rawEmbarks.size(), 0);
                    const std::size_t embStartIdx = info.embarks.size();
                    const auto appendEmbark = [&](std::size_t ei) {
                        rawEmbUsed[ei] = 1;
                        const auto & ce = rawEmbarks[ei];
                        FerryEmbarkOption eOpt;
                        eOpt.embarkTile = ce.tile;
                        eOpt.passengerGridId = pGridId;
                        eOpt.bestDropIdx = ce.bestDropIdx;
                        eOpt.sailCostToBestDrop = ce.sailCost;
                        if (const auto * trD = reverseTileDistField(trGridId, ce.tile, false))
                            eOpt.trDistToEmbark = *trD;
                        else
                        {
                            const std::array<TilePoint, 1> eArr{ce.tile};
                            eOpt.trDistToEmbark = buildReversePathDistances(trGridId, eArr);
                        }
                        if (const auto * pD = reverseTileDistField(pGridId, ce.tile, false))
                            eOpt.pDistToEmbark = *pD;
                        else
                        {
                            const std::array<TilePoint, 1> eArr{ce.tile};
                            eOpt.pDistToEmbark = buildReversePathDistances(pGridId, eArr);
                        }
                        info.embarks.push_back(std::move(eOpt));
                    };
                    // Reserve the furthest-forward 1-move open embark tile for each passenger/factory seed.
                    if (!rawEmbarks.empty())
                    {
                        std::vector<int> rawIdxByCell(m_cellCount, -1);
                        for (std::size_t ei = 0; ei < rawEmbarks.size(); ++ei)
                            rawIdxByCell[cellIdxOf(rawEmbarks[ei].tile)] = static_cast<int>(ei);
                        std::vector<std::pair<int, TilePoint>> seedHeap;
                        const auto seedCmp = [](const std::pair<int, TilePoint> & a, const std::pair<int, TilePoint> & b) {
                            return a.first > b.first;
                        };
                        for (const auto & [sTile, sMove] : embarkSeeds)
                        {
                            if (info.embarks.size() - embStartIdx >= MAX_FERRY_EMBARK_OPTIONS)
                                break;
                            if (++m_curBfsGen == 0)
                            {
                                std::fill(m_bfsGen.begin(), m_bfsGen.end(), 0);
                                m_curBfsGen = 1;
                            }
                            seedHeap.clear();
                            const std::size_t sIdx = cellIdxOf(sTile);
                            m_bfsGen[sIdx] = m_curBfsGen;
                            m_bfsDist[sIdx] = 0;
                            seedHeap.emplace_back(0, sTile);
                            int bestSeedEmbIdx = -1;
                            int bestSeedSail = UNIFIED_UNREACHABLE_COST;
                            while (!seedHeap.empty())
                            {
                                std::pop_heap(seedHeap.begin(), seedHeap.end(), seedCmp);
                                const auto [curCost, curT] = seedHeap.back();
                                seedHeap.pop_back();
                                const std::size_t cIdx = cellIdxOf(curT);
                                if (curCost > m_bfsDist[cIdx])
                                    continue;
                                const int rIdx = rawIdxByCell[cIdx];
                                if (rIdx >= 0 && !rawEmbarks[static_cast<std::size_t>(rIdx)].onOwnSite &&
                                    rawEmbarks[static_cast<std::size_t>(rIdx)].sailCost < bestSeedSail)
                                {
                                    bestSeedSail = rawEmbarks[static_cast<std::size_t>(rIdx)].sailCost;
                                    bestSeedEmbIdx = rIdx;
                                }
                                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                                {
                                    const StepVector step = entryStep(dir);
                                    const int nx = curT.x + step.dx;
                                    const int ny = curT.y + step.dy;
                                    if (!pGrid.onGrid(nx, ny))
                                        continue;
                                    const int stepC = pGrid.cost(nx, ny, dir);
                                    if (stepC == IMPASSABLE_COST)
                                        continue;
                                    const int nCost = curCost + stepC;
                                    if (nCost > sMove)
                                        continue;
                                    const std::size_t nIdx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(m_local.width) +
                                        static_cast<std::size_t>(nx);
                                    if (m_bfsGen[nIdx] != m_curBfsGen || nCost < m_bfsDist[nIdx])
                                    {
                                        m_bfsGen[nIdx] = m_curBfsGen;
                                        m_bfsDist[nIdx] = nCost;
                                        seedHeap.emplace_back(nCost, TilePoint{nx, ny});
                                        std::push_heap(seedHeap.begin(), seedHeap.end(), seedCmp);
                                    }
                                }
                            }
                            if (bestSeedEmbIdx >= 0 && rawEmbUsed[static_cast<std::size_t>(bestSeedEmbIdx)] == 0)
                                appendEmbark(static_cast<std::size_t>(bestSeedEmbIdx));
                        }
                    }
                    for (std::size_t ei = 0; ei < rawEmbarks.size() &&
                         (info.embarks.size() - embStartIdx) < MAX_FERRY_EMBARK_OPTIONS; ++ei)
                    {
                        if (rawEmbUsed[ei] != 0)
                            continue;
                        appendEmbark(ei);
                    }
                }
            }

            if (!info.drops.empty())
                m_friendlyTransports.push_back(std::move(info));
        }

        // Order outer transports (able to carry another friendly transport) before inner ones for nested conservation.
        std::stable_sort(m_friendlyTransports.begin(), m_friendlyTransports.end(),
                         [&](const FriendlyTransportPlanInfo & a, const FriendlyTransportPlanInfo & b) {
            const auto & pa = m_local.units[static_cast<std::size_t>(a.trKi)];
            const auto & pb = m_local.units[static_cast<std::size_t>(b.trKi)];
            const bool aCarriesB = std::ranges::find(pa.compatiblePassengerKis, b.trKi) != pa.compatiblePassengerKis.end();
            const bool bCarriesA = std::ranges::find(pb.compatiblePassengerKis, a.trKi) != pb.compatiblePassengerKis.end();
            return aCarriesB && !bCarriesA;
        });

        // Precompute earliest reachable capper arrival turn per guarded property (live walker or same-side capper ferry).
        if (!m_guardedFerryProperties.empty())
        {
            const auto collectNestedCappers = [&](auto && self, int carrierKi, int depth,
                                                  std::vector<int> & outKis) -> void {
                if (depth >= UNIFIED_MAX_NESTED_TRANSPORT_DEPTH ||
                    carrierKi < 0 || static_cast<std::size_t>(carrierKi) >= m_local.units.size())
                    return;
                for (const int cKi : m_local.units[static_cast<std::size_t>(carrierKi)].loadedCargoKis)
                {
                    if (cKi < 0 || static_cast<std::size_t>(cKi) >= m_local.units.size())
                        continue;
                    if (m_local.units[static_cast<std::size_t>(cKi)].capper)
                        outKis.push_back(cKi);
                    self(self, cKi, depth + 1, outKis);
                }
            };
            struct CapperSourceSpec
            {
                TilePoint sourceTile{INVALID_TILE};
                int gridId{-1};
                int move{1};
                bool isLoaded{false};
                bool isVirtual{false};
            };
            std::vector<std::vector<CapperSourceSpec>> trCapperSources(m_friendlyTransports.size());
            std::vector<int> nestedBuf;
            for (std::size_t ti = 0; ti < m_friendlyTransports.size(); ++ti)
            {
                const auto & info = m_friendlyTransports[ti];
                const auto & trP = m_local.units[static_cast<std::size_t>(info.trKi)];
                auto & srcs = trCapperSources[ti];
                nestedBuf.clear();
                collectNestedCappers(collectNestedCappers, info.trKi, 0, nestedBuf);
                for (const int cKi : nestedBuf)
                {
                    const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
                    const int cGrid = pawnTravelGrid(cp);
                    if (cGrid >= 0 && static_cast<std::size_t>(cGrid) < m_local.grids.size())
                        srcs.push_back({trP.tile, cGrid, std::max(1, cp.movement), true, false});
                }
                for (const int pKi : trP.compatiblePassengerKis)
                {
                    if (pKi < 0 || static_cast<std::size_t>(pKi) >= m_local.units.size())
                        continue;
                    const auto & pp = m_local.units[static_cast<std::size_t>(pKi)];
                    if (!pp.present || !pp.capper || pp.tile == INVALID_TILE)
                        continue;
                    const int pGrid = pawnTravelGrid(pp);
                    if (pGrid >= 0 && static_cast<std::size_t>(pGrid) < m_local.grids.size())
                        srcs.push_back({pp.tile, pGrid, std::max(1, pp.movement), false, false});
                }
                for (const auto & vp : info.virtualPassengers)
                {
                    if (!vp.isCapper || vp.gridId < 0 || static_cast<std::size_t>(vp.gridId) >= m_local.grids.size())
                        continue;
                    srcs.push_back({vp.siteTile, vp.gridId, std::max(1, vp.movement), false, true});
                }
            }
            const int unloadDelay = m_local.transporterRefresh ? 0 : 1;
            for (std::size_t gpi = 0; gpi < m_guardedFerryProperties.size(); ++gpi)
            {
                auto & gp = m_guardedFerryProperties[gpi];
                const bool gpForEnemy = gpi >= m_friendlyGuardedPropEnd;
                int bestEta = gp.walkClaimTurn < UNIFIED_UNREACHABLE_COST
                    ? std::max(0, gp.walkClaimTurn - FERRY_DEFAULT_CAP_TURNS)
                    : UNIFIED_UNREACHABLE_COST;
                for (std::size_t ti = 0; ti < m_friendlyTransports.size(); ++ti)
                {
                    const auto & srcs = trCapperSources[ti];
                    if (srcs.empty())
                        continue;
                    const auto & info = m_friendlyTransports[ti];
                    const auto & trP = m_local.units[static_cast<std::size_t>(info.trKi)];
                    if (trP.enemy != gpForEnemy || trP.tile == INVALID_TILE)
                        continue;
                    const std::size_t trOrigIdx = cellIdxOf(trP.tile);
                    for (const auto & drop : info.drops)
                    {
                        bool dropReachesGp = false;
                        if (!drop.forCapper)
                        {
                            for (const auto & [dgpi, dc] : drop.guardedPropWalkCosts)
                            {
                                (void)dc;
                                if (dgpi == static_cast<int>(gpi))
                                {
                                    dropReachesGp = true;
                                    break;
                                }
                            }
                        }
                        else if (drop.passengerGridId >= 0 &&
                                 static_cast<std::size_t>(drop.passengerGridId) < m_local.grids.size() &&
                                 gridTileDistance(drop.passengerGridId, drop.unloadTile, gp.tile, false) < UNIFIED_UNREACHABLE_COST)
                        {
                            dropReachesGp = true;
                        }
                        if (!dropReachesGp)
                            continue;
                        for (const auto & src : srcs)
                        {
                            const auto & cGridObj = m_local.grids[static_cast<std::size_t>(src.gridId)];
                            if (!tileEnterable(cGridObj, drop.dropTile) || !tileEnterable(cGridObj, drop.unloadTile))
                                continue;
                            const int capWalkDist = gridTileDistance(src.gridId, drop.unloadTile, gp.tile, false);
                            if (capWalkDist >= UNIFIED_UNREACHABLE_COST)
                                continue;
                            const int capWalkT = capWalkDist <= src.move ? 0 : (capWalkDist - 1) / src.move;
                            int dropActTurn = UNIFIED_UNREACHABLE_COST;
                            if (src.isLoaded)
                            {
                                if (trOrigIdx < drop.trDistToDrop.size() &&
                                    drop.trDistToDrop[trOrigIdx] < std::numeric_limits<std::int32_t>::max())
                                {
                                    const int dCost = drop.trDistToDrop[trOrigIdx];
                                    const int sailT = dCost == 0 ? 0 : (dCost + info.trMove - 1) / info.trMove;
                                    dropActTurn = sailT + unloadDelay;
                                }
                            }
                            else
                            {
                                const std::size_t srcIdx = cellIdxOf(src.sourceTile);
                                bool matchedEmbark = false;
                                for (const auto & emb : info.embarks)
                                {
                                    if (emb.passengerGridId != src.gridId)
                                        continue;
                                    if (trOrigIdx >= emb.trDistToEmbark.size() || srcIdx >= emb.pDistToEmbark.size() ||
                                        emb.trDistToEmbark[trOrigIdx] >= std::numeric_limits<std::int32_t>::max() ||
                                        emb.pDistToEmbark[srcIdx] >= std::numeric_limits<std::int32_t>::max())
                                        continue;
                                    const std::size_t embCell = cellIdxOf(emb.embarkTile);
                                    if (embCell >= drop.trDistToDrop.size() ||
                                        drop.trDistToDrop[embCell] >= std::numeric_limits<std::int32_t>::max())
                                        continue;
                                    matchedEmbark = true;
                                    const int trMeetT = emb.trDistToEmbark[trOrigIdx] == 0 ? 0
                                        : (emb.trDistToEmbark[trOrigIdx] + info.trMove - 1) / info.trMove;
                                    const int pCost = emb.pDistToEmbark[srcIdx];
                                    const int pMeetT = src.isVirtual
                                        ? (1 + (pCost <= src.move ? 0 : (pCost - 1) / src.move))
                                        : (pCost == 0 ? 0 : (pCost + src.move - 1) / src.move);
                                    const int tLoad = src.isVirtual
                                        ? std::max(trMeetT == 0 ? 1 : trMeetT + 1, pMeetT)
                                        : (std::max(trMeetT, pMeetT) + 1);
                                    const int sailT = std::max(1, (drop.trDistToDrop[embCell] + info.trMove - 1) / info.trMove);
                                    dropActTurn = std::min(dropActTurn, tLoad + sailT + unloadDelay);
                                }
                                if (!matchedEmbark)
                                {
                                    // Island with only guarded properties may lack capper embarks; check direct coastal reach.
                                    const int trToSrc = gridTileDistance(info.trGridId, trP.tile, src.sourceTile, true);
                                    if (trToSrc < UNIFIED_UNREACHABLE_COST)
                                    {
                                        int bestSailFromSrc = std::numeric_limits<std::int32_t>::max();
                                        if (srcIdx < drop.trDistToDrop.size())
                                            bestSailFromSrc = std::min(bestSailFromSrc, drop.trDistToDrop[srcIdx]);
                                        for (const EntryDirection dir : ENTRY_DIRECTIONS)
                                        {
                                            const StepVector step = entryStep(dir);
                                            const TilePoint adj{src.sourceTile.x + step.dx, src.sourceTile.y + step.dy};
                                            if (adj.x < 0 || adj.x >= m_local.width || adj.y < 0 || adj.y >= m_local.height)
                                                continue;
                                            const std::size_t aIdx = cellIdxOf(adj);
                                            if (aIdx < drop.trDistToDrop.size())
                                                bestSailFromSrc = std::min(bestSailFromSrc, drop.trDistToDrop[aIdx]);
                                        }
                                        if (bestSailFromSrc < std::numeric_limits<std::int32_t>::max())
                                        {
                                            const int trMeetT = trToSrc == 0 ? 0 : (trToSrc + info.trMove - 1) / info.trMove;
                                            const int tLoad = src.isVirtual ? std::max(1, trMeetT + 1) : (trMeetT + 1);
                                            const int sailT = std::max(1, (bestSailFromSrc + info.trMove - 1) / info.trMove);
                                            dropActTurn = tLoad + sailT + unloadDelay;
                                        }
                                    }
                                }
                            }
                            if (dropActTurn < UNIFIED_UNREACHABLE_COST)
                                bestEta = std::min(bestEta, dropActTurn + capWalkT);
                        }
                    }
                }
                gp.minCapperArriveTurn = bestEta;
            }
        }

        if (minIslandFerryEta < UNIFIED_UNREACHABLE_COST)
        {
            const int needed = minIslandFerryEta + FERRY_DEFAULT_CAP_TURNS + FERRY_HORIZON_SLACK;
            m_ferryHorizon = std::clamp(std::max(baseHorizon, needed), baseHorizon, MAX_MAP_REACH_HORIZON);
        }

        if (m_fast && !m_friendlyTransports.empty())
        {
            const int H = std::max(1, m_ferryHorizon);
            const auto propValueAtTurn = [&](std::size_t pi, int ownTurn) -> MilliFunds {
                if (pi >= m_ferryProperties.size() || ownTurn >= H)
                    return 0;
                const auto & fp = m_ferryProperties[pi];
                const MilliFunds rawStream = fp.oneTurnSwing * static_cast<MilliFunds>(std::max(0, H - ownTurn));
                const MilliFunds scaledStream = scalePaybackToRelevanceHorizon(rawStream, H);
                const MilliFunds scaledStrat = fp.strategicBonus > 0
                    ? (fp.strategicBonus * static_cast<MilliFunds>(std::max(0, H - ownTurn))) / H
                    : 0;
                return scaledStream + scaledStrat;
            };
            m_fast->ferryPropMarginalTable.assign(m_ferryProperties.size() * static_cast<std::size_t>(H), 0);
            m_fast->ferryPropSecondMarginalTable.assign(m_ferryProperties.size() * static_cast<std::size_t>(H), 0);
            for (std::size_t pi = 0; pi < m_ferryProperties.size(); ++pi)
            {
                const MilliFunds vOld = propValueAtTurn(pi, m_ferryProperties[pi].walkClaimTurn);
                const MilliFunds vOldSecond = propValueAtTurn(pi, m_ferryProperties[pi].secondBestWalkTurn);
                for (int t = 0; t < H; ++t)
                {
                    const MilliFunds vNew = propValueAtTurn(pi, t);
                    const std::size_t tblIdx = pi * static_cast<std::size_t>(H) + static_cast<std::size_t>(t);
                    m_fast->ferryPropMarginalTable[tblIdx] = std::max<MilliFunds>(0, vNew - vOld);
                    m_fast->ferryPropSecondMarginalTable[tblIdx] = std::max<MilliFunds>(0, vNew - vOldSecond);
                }
            }
            const auto guardedPropValueAtTurn = [&](std::size_t gpi, int ownTurn) -> MilliFunds {
                if (gpi >= m_guardedFerryProperties.size() || ownTurn >= H)
                    return 0;
                const auto & gp = m_guardedFerryProperties[gpi];
                const MilliFunds rawStream = gp.oneTurnSwing * static_cast<MilliFunds>(std::max(0, H - ownTurn));
                const MilliFunds scaledStream = scalePaybackToRelevanceHorizon(rawStream, H);
                const MilliFunds scaledStrat = gp.strategicBonus > 0
                    ? (gp.strategicBonus * static_cast<MilliFunds>(std::max(0, H - ownTurn))) / H
                    : 0;
                return scaledStream + scaledStrat;
            };
            m_fast->ferryGuardedMarginalTable.assign(m_guardedFerryProperties.size() * static_cast<std::size_t>(H), 0);
            for (std::size_t gpi = 0; gpi < m_guardedFerryProperties.size(); ++gpi)
            {
                const MilliFunds vOld = guardedPropValueAtTurn(gpi, m_guardedFerryProperties[gpi].walkClaimTurn);
                for (int t = 0; t < H; ++t)
                {
                    const MilliFunds vNew = guardedPropValueAtTurn(gpi, t);
                    m_fast->ferryGuardedMarginalTable[gpi * static_cast<std::size_t>(H) + static_cast<std::size_t>(t)] =
                        std::max<MilliFunds>(0, vNew - vOld);
                }
            }
            m_fast->trGuardedSupportCache.resize(m_guardedFerryProperties.size());
            for (auto & entry : m_fast->trGuardedSupportCache)
                entry.gen = 0;
            m_fast->ferryPropEnemyOccKi.assign(m_friendlyFerryPropEnd, NO_UNIT);
            m_fast->anyFriendlyFerryPropEnemyOcc = false;
            for (std::size_t pi = 0; pi < m_friendlyFerryPropEnd; ++pi)
            {
                for (int eKi = 0; eKi < static_cast<int>(m_local.units.size()); ++eKi)
                {
                    const auto & ep = m_local.units[static_cast<std::size_t>(eKi)];
                    if (ep.present && ep.enemy && ep.tile == m_ferryProperties[pi].tile)
                    {
                        m_fast->ferryPropEnemyOccKi[pi] = eKi;
                        m_fast->anyFriendlyFerryPropEnemyOcc = true;
                        break;
                    }
                }
            }
            m_fast->transportRelevantKi.assign(m_unitCount, 0);
            m_fast->transportRelevantKiList.clear();
            const auto markRelevant = [&](auto && self, int uKi, int depth) -> void {
                if (uKi < 0 || static_cast<std::size_t>(uKi) >= m_unitCount || depth > UNIFIED_MAX_NESTED_TRANSPORT_DEPTH)
                    return;
                if (m_fast->transportRelevantKi[static_cast<std::size_t>(uKi)] == 0)
                {
                    m_fast->transportRelevantKi[static_cast<std::size_t>(uKi)] = 1;
                    m_fast->transportRelevantKiList.push_back(uKi);
                }
                const auto & up = m_local.units[static_cast<std::size_t>(uKi)];
                for (const int cKi : up.loadedCargoKis)
                    self(self, cKi, depth + 1);
                for (const int pKi : up.compatiblePassengerKis)
                    self(self, pKi, depth + 1);
            };
            m_fast->anyEnemyTransport = false;
            m_fast->anyFriendlyVirtualPass = false;
            m_fast->enemyTransportDropCells.clear();
            for (const auto & info : m_friendlyTransports)
            {
                markRelevant(markRelevant, info.trKi, 0);
                if (!m_local.units[static_cast<std::size_t>(info.trKi)].enemy && !info.virtualPassengers.empty())
                    m_fast->anyFriendlyVirtualPass = true;
                if (m_local.units[static_cast<std::size_t>(info.trKi)].enemy)
                {
                    m_fast->anyEnemyTransport = true;
                    for (const auto & drop : info.drops)
                    {
                        if (drop.dropTile.x >= 0 && drop.dropTile.x < m_local.width &&
                            drop.dropTile.y >= 0 && drop.dropTile.y < m_local.height)
                            m_fast->enemyTransportDropCells.push_back(cellIdxOf(drop.dropTile));
                        if (drop.unloadTile.x >= 0 && drop.unloadTile.x < m_local.width &&
                            drop.unloadTile.y >= 0 && drop.unloadTile.y < m_local.height)
                            m_fast->enemyTransportDropCells.push_back(cellIdxOf(drop.unloadTile));
                    }
                }
            }
            if (m_fast->anyEnemyTransport)
            {
                for (std::size_t pi = m_friendlyFerryPropEnd; pi < m_ferryProperties.size(); ++pi)
                {
                    const TilePoint pt = m_ferryProperties[pi].tile;
                    if (pt.x >= 0 && pt.x < m_local.width && pt.y >= 0 && pt.y < m_local.height)
                        m_fast->enemyTransportDropCells.push_back(cellIdxOf(pt));
                }
            }
            std::sort(m_fast->enemyTransportDropCells.begin(), m_fast->enemyTransportDropCells.end());
            m_fast->enemyTransportDropCells.erase(
                std::unique(m_fast->enemyTransportDropCells.begin(), m_fast->enemyTransportDropCells.end()),
                m_fast->enemyTransportDropCells.end());
            std::sort(m_fast->transportRelevantKiList.begin(), m_fast->transportRelevantKiList.end());
            m_fast->hasTrLast = false;
            m_fast->trLastWinGen = 0;
            m_fast->unloadExactDropCache.clear();
            m_fast->unloadExactDropCache.reserve(TEAM_UNLOAD_DROP_CACHE_BUCKETS);
        }
    }

    TilePoint UnifiedTeamEvaluator::transportWinningTarget(int ki, bool assumeLoaded) const
    {
        if (m_friendlyTransports.empty() || ki < 0 || ki >= static_cast<int>(m_local.units.size()))
            return INVALID_TILE;
        const std::size_t u = static_cast<std::size_t>(ki);
        const auto & pawn = m_local.units[u];
        if (!pawn.transportCapacity || pawn.loadingPlace <= 0)
            return INVALID_TILE;
        const bool wantLoaded = assumeLoaded || pawn.loadedUnitCount > 0;
        if (m_fast && m_fast->hasTrLast && m_fast->trLastWinGen != 0 &&
            u < m_fast->trWinTargetGen.size() &&
            m_fast->trWinTargetGen[u] == m_fast->trLastWinGen &&
            (m_fast->trWinTargetLoaded[u] != 0) == wantLoaded &&
            m_fast->trWinTarget[u] != INVALID_TILE)
        {
            return m_fast->trWinTarget[u];
        }
        for (const auto & info : m_friendlyTransports)
        {
            if (info.trKi != ki)
                continue;
            if (wantLoaded)
            {
                if (!pawn.loadedCargoKis.empty())
                {
                    const int cKi = pawn.loadedCargoKis.front();
                    if (cKi >= 0 && static_cast<std::size_t>(cKi) < m_local.units.size())
                    {
                        const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
                        const int cGrid = pawnTravelGrid(cp);
                        for (const auto & drop : info.drops)
                        {
                            if (drop.passengerGridId == cGrid && drop.forCapper == cp.capper &&
                                drop.dropTile != INVALID_TILE)
                                return drop.dropTile;
                        }
                    }
                }
                if (!info.drops.empty())
                    return info.drops.front().dropTile;
            }
            else if (!info.embarks.empty())
            {
                return info.embarks.front().embarkTile;
            }
            return INVALID_TILE;
        }
        return INVALID_TILE;
    }

    std::vector<TilePoint> UnifiedTeamEvaluator::transportTopTargets(
        int ki, bool assumeLoaded, std::size_t maxCount) const
    {
        std::vector<TilePoint> out;
        if (maxCount == 0 || m_friendlyTransports.empty() ||
            ki < 0 || ki >= static_cast<int>(m_local.units.size()))
            return out;
        const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
        if (!pawn.transportCapacity || pawn.loadingPlace <= 0)
            return out;
        const auto addUnique = [&](TilePoint t) {
            if (t == INVALID_TILE || out.size() >= maxCount)
                return;
            if (std::ranges::find(out, t) == out.end())
                out.push_back(t);
        };
        addUnique(transportWinningTarget(ki, assumeLoaded));
        const bool wantLoaded = assumeLoaded || pawn.loadedUnitCount > 0;
        for (const auto & info : m_friendlyTransports)
        {
            if (info.trKi != ki)
                continue;
            if (wantLoaded)
            {
                for (const auto & drop : info.drops)
                {
                    addUnique(drop.dropTile);
                    if (out.size() >= maxCount)
                        break;
                }
            }
            else
            {
                for (const auto & emb : info.embarks)
                {
                    addUnique(emb.embarkTile);
                    if (out.size() >= maxCount)
                        break;
                }
            }
            break;
        }
        return out;
    }

    int UnifiedTeamEvaluator::transportPathDistanceToTarget(int ki, TilePoint dest, TilePoint targetTile) const
    {
        if (ki < 0 || ki >= static_cast<int>(m_local.units.size()) || targetTile == INVALID_TILE ||
            dest.x < 0 || dest.x >= m_local.width || dest.y < 0 || dest.y >= m_local.height)
            return UNIFIED_UNREACHABLE_COST;
        if (dest == targetTile)
            return 0;
        const std::size_t cIdx = static_cast<std::size_t>(dest.y) * static_cast<std::size_t>(m_local.width) +
                                 static_cast<std::size_t>(dest.x);
        for (const auto & info : m_friendlyTransports)
        {
            if (info.trKi != ki)
                continue;
            for (const auto & drop : info.drops)
            {
                if (drop.dropTile == targetTile && cIdx < drop.trDistToDrop.size())
                    return drop.trDistToDrop[cIdx] < std::numeric_limits<std::int32_t>::max()
                        ? drop.trDistToDrop[cIdx] : UNIFIED_UNREACHABLE_COST;
            }
            for (const auto & emb : info.embarks)
            {
                if (emb.embarkTile == targetTile && cIdx < emb.trDistToEmbark.size())
                    return emb.trDistToEmbark[cIdx] < std::numeric_limits<std::int32_t>::max()
                        ? emb.trDistToEmbark[cIdx] : UNIFIED_UNREACHABLE_COST;
            }
            break;
        }
        return tilePathDistance(ki, dest, targetTile, false);
    }

    int UnifiedTeamEvaluator::transportObjectivePathDistance(int ki, TilePoint dest, bool assumeLoaded) const
    {
        if (m_friendlyTransports.empty() || ki < 0 || ki >= static_cast<int>(m_local.units.size()) ||
            dest.x < 0 || dest.x >= m_local.width || dest.y < 0 || dest.y >= m_local.height)
            return UNIFIED_UNREACHABLE_COST;
        const std::size_t cIdx = static_cast<std::size_t>(dest.y) * static_cast<std::size_t>(m_local.width) +
                                 static_cast<std::size_t>(dest.x);
        const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
        if (pawn.transportCapacity && pawn.loadingPlace > 0)
        {
            const TilePoint winTarget = transportWinningTarget(ki, assumeLoaded);
            if (winTarget != INVALID_TILE)
                return transportPathDistanceToTarget(ki, dest, winTarget);
            for (const auto & info : m_friendlyTransports)
            {
                if (info.trKi != ki)
                    continue;
                int best = UNIFIED_UNREACHABLE_COST;
                if (assumeLoaded || pawn.loadedUnitCount > 0)
                {
                    for (const auto & drop : info.drops)
                    {
                        if (cIdx < drop.trDistToDrop.size() && drop.trDistToDrop[cIdx] < best)
                            best = drop.trDistToDrop[cIdx];
                    }
                }
                else
                {
                    for (const auto & emb : info.embarks)
                    {
                        if (cIdx < emb.trDistToEmbark.size() && emb.trDistToEmbark[cIdx] < best)
                            best = emb.trDistToEmbark[cIdx];
                    }
                }
                return best;
            }
            return UNIFIED_UNREACHABLE_COST;
        }
        const int pGridId = pawnTravelGrid(pawn);
        int best = UNIFIED_UNREACHABLE_COST;
        for (const auto & info : m_friendlyTransports)
        {
            if (m_local.units[static_cast<std::size_t>(info.trKi)].enemy)
                continue;
            for (const auto & emb : info.embarks)
            {
                if (emb.passengerGridId == pGridId && cIdx < emb.pDistToEmbark.size() &&
                    emb.pDistToEmbark[cIdx] < best)
                {
                    best = emb.pDistToEmbark[cIdx];
                }
            }
        }
        return best;
    }

    MilliFunds UnifiedTeamEvaluator::computeTransportContinuationValue(
        const ReplyPassEvaluation & eval,
        std::span<const int> vacateKills,
        std::span<const int> deterredShooters) const
    {
        if (m_friendlyTransports.empty())
            return 0;

        const int H = std::max(1, m_ferryHorizon);
        const int capPts = m_stockField.capturePointsToCapture() > 0
            ? m_stockField.capturePointsToCapture() : (UNIT_HP_STEPS * 2);
        static constexpr int FERRY_CAP_TURNS = 2;
        static constexpr std::uint32_t TR_KEY_SHIFT_HI = 32;
        static constexpr std::uint32_t TR_KEY_BIT_ALIVE = 31;
        static constexpr std::uint32_t TR_KEY_BIT_CAPTURE = 30;
        static constexpr std::uint32_t TR_KEY_BIT_LOAD = 29;
        static constexpr std::uint32_t TR_KEY_BIT_UNLOAD = 28;
        static constexpr std::uint32_t TR_KEY_SHIFT_CAP = 14;
        static constexpr int TR_KEY_CAP_MASK = 16383;
        static constexpr double TR_KEY_HP_SCALE = 100.0;
        static constexpr int TR_KEY_HP_MAX = 16383;
        static constexpr std::uint64_t TR_KEY_SENTINEL = std::numeric_limits<std::uint64_t>::max();
        static constexpr std::size_t TR_KEY_ENEMY_SLOT_BITS = 16;
        static constexpr std::uint64_t TR_KEY_ENEMY_DETERRED_BIT = 32768ULL;
        static constexpr std::uint64_t TR_KEY_ENEMY_HP_MASK = 16383ULL;
        static constexpr std::uint32_t TR_KEY_F_SHIFT_X = 32;
        static constexpr std::uint32_t TR_KEY_F_SHIFT_Y = 16;
        const auto cellIdxOf = [&](TilePoint t) -> std::size_t {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_local.width) +
                   static_cast<std::size_t>(t.x);
        };
        const auto propValueAtTurn = [&](std::size_t pi, int ownTurn) -> MilliFunds {
            if (pi >= m_ferryProperties.size() || ownTurn >= H)
                return 0;
            const auto & fp = m_ferryProperties[pi];
            const MilliFunds rawStream = fp.oneTurnSwing * static_cast<MilliFunds>(std::max(0, H - ownTurn));
            const MilliFunds scaledStream = scalePaybackToRelevanceHorizon(rawStream, H);
            const MilliFunds scaledStrat = fp.strategicBonus > 0
                ? (fp.strategicBonus * static_cast<MilliFunds>(std::max(0, H - ownTurn))) / H
                : 0;
            return scaledStream + scaledStrat;
        };
        const bool hasMarginalTable = m_fast &&
            m_fast->ferryPropMarginalTable.size() == m_ferryProperties.size() * static_cast<std::size_t>(H);
        const auto propMarginalAtTurn = [&](std::size_t pi, int ownTurn) -> MilliFunds {
            if (pi >= m_ferryProperties.size() || ownTurn >= H)
                return 0;
            if (hasMarginalTable && ownTurn >= 0)
                return m_fast->ferryPropMarginalTable[pi * static_cast<std::size_t>(H) + static_cast<std::size_t>(ownTurn)];
            const MilliFunds vNew = propValueAtTurn(pi, ownTurn);
            const MilliFunds vOld = propValueAtTurn(pi, m_ferryProperties[pi].walkClaimTurn);
            return std::max<MilliFunds>(0, vNew - vOld);
        };
        const bool hasSecondMarginalTable = m_fast &&
            m_fast->ferryPropSecondMarginalTable.size() == m_ferryProperties.size() * static_cast<std::size_t>(H);
        const auto propSecondMarginalAtTurn = [&](std::size_t pi, int ownTurn) -> MilliFunds {
            if (pi >= m_ferryProperties.size() || ownTurn >= H)
                return 0;
            if (hasSecondMarginalTable && ownTurn >= 0)
                return m_fast->ferryPropSecondMarginalTable[pi * static_cast<std::size_t>(H) + static_cast<std::size_t>(ownTurn)];
            const MilliFunds vNew = propValueAtTurn(pi, ownTurn);
            const MilliFunds vOld = propValueAtTurn(pi, m_ferryProperties[pi].secondBestWalkTurn);
            return std::max<MilliFunds>(0, vNew - vOld);
        };
        const bool hasGuardedMarginalTable = m_fast &&
            m_fast->ferryGuardedMarginalTable.size() == m_guardedFerryProperties.size() * static_cast<std::size_t>(H);
        const auto guardedPropMarginalAtTurn = [&](std::size_t gpi, int ownTurn) -> MilliFunds {
            if (gpi >= m_guardedFerryProperties.size() || ownTurn >= H)
                return 0;
            if (hasGuardedMarginalTable && ownTurn >= 0)
                return m_fast->ferryGuardedMarginalTable[gpi * static_cast<std::size_t>(H) + static_cast<std::size_t>(ownTurn)];
            const auto & gp = m_guardedFerryProperties[gpi];
            const auto gVal = [&](int t) -> MilliFunds {
                if (t >= H)
                    return 0;
                const MilliFunds rawS = gp.oneTurnSwing * static_cast<MilliFunds>(std::max(0, H - t));
                const MilliFunds sStream = scalePaybackToRelevanceHorizon(rawS, H);
                const MilliFunds sStrat = gp.strategicBonus > 0
                    ? (gp.strategicBonus * static_cast<MilliFunds>(std::max(0, H - t))) / H : 0;
                return sStream + sStrat;
            };
            return std::max<MilliFunds>(0, gVal(ownTurn) - gVal(gp.walkClaimTurn));
        };

        auto & fc = *m_fast;
        if (++fc.curTrEvalGen == 0)
        {
            std::fill(fc.trActorDestGen.begin(), fc.trActorDestGen.end(), 0);
            std::fill(fc.trActorAliveGen.begin(), fc.trActorAliveGen.end(), 0);
            std::fill(fc.trLoadingPassGen.begin(), fc.trLoadingPassGen.end(), 0);
            std::fill(fc.trCapturingGen.begin(), fc.trCapturingGen.end(), 0);
            std::fill(fc.trUnloadingGen.begin(), fc.trUnloadingGen.end(), 0);
            std::fill(fc.trLoadingIntoGen.begin(), fc.trLoadingIntoGen.end(), 0);
            std::fill(fc.trUsedWaitGen.begin(), fc.trUsedWaitGen.end(), 0);
            std::fill(fc.trClaimedNestedGen.begin(), fc.trClaimedNestedGen.end(), 0);
            std::fill(fc.trUsedEnemyWaitGen.begin(), fc.trUsedEnemyWaitGen.end(), 0);
            std::fill(fc.trClaimedEnemyNestedGen.begin(), fc.trClaimedEnemyNestedGen.end(), 0);
            std::fill(fc.trKilledEnemyGen.begin(), fc.trKilledEnemyGen.end(), 0);
            std::fill(fc.trFriendlyFinalGen.begin(), fc.trFriendlyFinalGen.end(), 0);
            std::fill(fc.trWinTargetGen.begin(), fc.trWinTargetGen.end(), 0);
            std::fill(fc.trUsedVirtualSiteGen.begin(), fc.trUsedVirtualSiteGen.end(), 0);
            std::fill(fc.trUsedEnemyVirtualSiteGen.begin(), fc.trUsedEnemyVirtualSiteGen.end(), 0);
            for (auto & entry : fc.trGuardedSupportCache)
                entry.gen = 0;
            fc.trLastWinGen = 0;
            fc.curTrEvalGen = 1;
        }
        const std::uint32_t trGen = fc.curTrEvalGen;
        fc.trCapturingList.clear();
        fc.trLoadingIntoLinks.clear();
        fc.trCurKey.clear();
        fc.trCurKey.push_back(0ULL);
        bool anyUnload = false;

        // Map actor post-action destinations, survival, load, and unload actions into flat scratch arrays.
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            if (ki < 0 || static_cast<std::size_t>(ki) >= m_unitCount)
                continue;
            const std::size_t u = static_cast<std::size_t>(ki);
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            double detHp = 0.0;
            const bool restored = isOnlyHitByDeterred(eval, ki, deterredShooters, detHp);
            const bool dead = (!restored && actor.stepsAfterReply <= 0) ||
                              std::ranges::find(vacateKills, ki) != vacateKills.end();
            double actorHp = dead ? 0.0 : (restored ? detHp : static_cast<double>(actor.stepsAfterReply));
            if (!dead && !restored)
            {
                if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                    actorHp = std::max(0.0, it->second);
            }
            fc.trActorDestGen[u] = trGen;
            fc.trActorDestVal[u] = cand.destination;
            fc.trActorAliveGen[u] = trGen;
            fc.trActorAliveVal[u] = dead ? 0 : 1;
            fc.trActorHpVal[u] = actorHp;
            const bool hasCap = cand.capture.has_value();
            int capRem = 0;
            if (hasCap)
            {
                capRem = std::max(0, cand.capture->turnsUntilOwned);
                if (fc.trCapturingGen[u] != trGen)
                    fc.trCapturingList.push_back(ki);
                fc.trCapturingGen[u] = trGen;
                fc.trCapturingRemTurns[u] = capRem;
            }
            bool isLoad = false;
            bool isUnload = false;
            int loadPartner = NO_UNIT;
            int unloadCargo = NO_UNIT;
            TilePoint unloadTile = INVALID_TILE;
            if (const auto * comp = singleComponentOf(cand.source.bundle);
                comp != nullptr && comp->kind == ComponentKind::Service)
            {
                if (comp->service.serviceKind == ServiceActionKind::Load)
                {
                    isLoad = true;
                    loadPartner = comp->service.partnerUnitId;
                    if (loadPartner >= 0 && static_cast<std::size_t>(loadPartner) < m_unitCount)
                    {
                        fc.trLoadingIntoGen[static_cast<std::size_t>(loadPartner)] = trGen;
                        fc.trLoadingIntoLinks.emplace_back(loadPartner, ki);
                    }
                    fc.trLoadingPassGen[u] = trGen;
                }
                else if (comp->service.serviceKind == ServiceActionKind::Unload)
                {
                    isUnload = true;
                    anyUnload = true;
                    unloadCargo = comp->service.cargoKnowledgeIndex;
                    unloadTile = comp->service.unloadTile;
                    fc.trUnloadingGen[u] = trGen;
                    fc.trUnloadCargoKi[u] = unloadCargo;
                    fc.trUnloadTile[u] = unloadTile;
                }
            }
            if ((u < fc.transportRelevantKi.size() && fc.transportRelevantKi[u] != 0) ||
                hasCap || isLoad || isUnload)
            {
                const int hpCode = std::clamp(
                    static_cast<int>(std::llround(actorHp * TR_KEY_HP_SCALE)), 0, TR_KEY_HP_MAX);
                const std::uint64_t hdr =
                    (static_cast<std::uint64_t>(static_cast<std::uint32_t>(ki)) << TR_KEY_SHIFT_HI) |
                    (static_cast<std::uint64_t>(dead ? 0u : 1u) << TR_KEY_BIT_ALIVE) |
                    (static_cast<std::uint64_t>(hasCap ? 1u : 0u) << TR_KEY_BIT_CAPTURE) |
                    (static_cast<std::uint64_t>(isLoad ? 1u : 0u) << TR_KEY_BIT_LOAD) |
                    (static_cast<std::uint64_t>(isUnload ? 1u : 0u) << TR_KEY_BIT_UNLOAD) |
                    (static_cast<std::uint64_t>(std::clamp(capRem, 0, TR_KEY_CAP_MASK)) << TR_KEY_SHIFT_CAP) |
                    static_cast<std::uint64_t>(hpCode);
                fc.trCurKey.push_back(hdr);
                fc.trCurKey.push_back(
                    (static_cast<std::uint64_t>(static_cast<std::uint32_t>(cand.destination.x)) << TR_KEY_SHIFT_HI) |
                    static_cast<std::uint64_t>(static_cast<std::uint32_t>(cand.destination.y)));
                if (isLoad)
                    fc.trCurKey.push_back(static_cast<std::uint64_t>(static_cast<std::uint32_t>(loadPartner)));
                if (isUnload)
                {
                    fc.trCurKey.push_back(static_cast<std::uint64_t>(static_cast<std::uint32_t>(unloadCargo)));
                    fc.trCurKey.push_back(
                        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(unloadTile.x)) << TR_KEY_SHIFT_HI) |
                        static_cast<std::uint64_t>(static_cast<std::uint32_t>(unloadTile.y)));
                }
            }
        }
        fc.trCurKey[0] = anyUnload ? 1ULL : 0ULL;
        fc.trCurKey.push_back(TR_KEY_SENTINEL);

        const bool hasSnap = fc.evalSnap.activeEval == &eval;
        const std::uint32_t snapGen = hasSnap ? fc.evalSnap.gen : 0;
        if (!hasSnap)
        {
            for (const auto & [eKi, eHp] : eval.enemyAfterOwn)
            {
                if (eHp <= 0 && eKi >= 0 && static_cast<std::size_t>(eKi) < m_unitCount)
                    fc.trKilledEnemyGen[static_cast<std::size_t>(eKi)] = trGen;
            }
        }
        const auto isEnemyKilled = [&](int eKi) -> bool {
            if (eKi < 0 || static_cast<std::size_t>(eKi) >= m_unitCount)
                return false;
            const std::size_t u = static_cast<std::size_t>(eKi);
            if (hasSnap)
                return fc.evalSnap.enemyAfterOwnGen[u] == snapGen && fc.evalSnap.enemyAfterOwnVal[u] <= 0;
            return fc.trKilledEnemyGen[u] == trGen;
        };
        const auto enemyHpAfterOwn = [&](int eKi) -> double {
            if (eKi < 0 || static_cast<std::size_t>(eKi) >= m_unitCount)
                return 0.0;
            const std::size_t u = static_cast<std::size_t>(eKi);
            if (hasSnap)
            {
                if (fc.evalSnap.enemyRealAfterOwnGen[u] == snapGen)
                    return std::max(0.0, fc.evalSnap.enemyRealAfterOwnVal[u]);
                if (fc.evalSnap.enemyAfterOwnGen[u] == snapGen)
                    return std::max(0.0, static_cast<double>(fc.evalSnap.enemyAfterOwnVal[u]));
            }
            else if (const auto it = eval.enemyAfterOwn.find(eKi); it != eval.enemyAfterOwn.end())
            {
                return std::max(0.0, static_cast<double>(it->second));
            }
            const auto & ep = m_local.units[u];
            return ep.realHp > 0.0 ? ep.realHp : static_cast<double>(UNIT_HP_STEPS);
        };
        const auto friendlyHpAfterReply = [&](int fKi) -> double {
            if (fKi < 0 || static_cast<std::size_t>(fKi) >= m_unitCount)
                return 0.0;
            const std::size_t u = static_cast<std::size_t>(fKi);
            if (fc.trLoadingPassGen[u] == trGen)
                return 0.0;
            if (fc.trActorAliveGen[u] == trGen)
                return fc.trActorAliveVal[u] != 0 ? fc.trActorHpVal[u] : 0.0;
            const auto & fp = m_local.units[u];
            if (!fp.present || fp.enemy)
                return 0.0;
            return fp.realHp > 0.0 ? fp.realHp : static_cast<double>(UNIT_HP_STEPS);
        };

        const bool needFriendlyOcc = fc.anyEnemyTransport || anyUnload || fc.anyFriendlyVirtualPass;
        if (needFriendlyOcc)
        {
            for (int uKi = 0; uKi < static_cast<int>(m_local.units.size()); ++uKi)
            {
                const std::size_t u = static_cast<std::size_t>(uKi);
                const auto & up = m_local.units[u];
                if (!up.present || up.enemy || fc.trLoadingPassGen[u] == trGen)
                    continue;
                if (fc.trActorAliveGen[u] == trGen && fc.trActorAliveVal[u] == 0)
                    continue;
                const TilePoint dest = fc.trActorDestGen[u] == trGen ? fc.trActorDestVal[u] : up.tile;
                if (dest.x >= 0 && dest.x < m_local.width && dest.y >= 0 && dest.y < m_local.height)
                    fc.trFriendlyFinalGen[cellIdxOf(dest)] = trGen;
            }
        }
        if (fc.anyEnemyTransport)
        {
            std::uint64_t occWord = 0;
            std::size_t bitPos = 0;
            for (const std::size_t cell : fc.enemyTransportDropCells)
            {
                if (cell < fc.trFriendlyFinalGen.size() && fc.trFriendlyFinalGen[cell] == trGen)
                    occWord |= (1ULL << bitPos);
                if (++bitPos == TEAM_BITS_PER_WORD)
                {
                    fc.trCurKey.push_back(occWord);
                    occWord = 0;
                    bitPos = 0;
                }
            }
            if (bitPos > 0)
                fc.trCurKey.push_back(occWord);
            std::uint64_t killWord = 0;
            bitPos = 0;
            for (const int rKi : fc.transportRelevantKiList)
            {
                if (!m_local.units[static_cast<std::size_t>(rKi)].enemy)
                    continue;
                if (isEnemyKilled(rKi))
                    killWord |= (1ULL << bitPos);
                if (++bitPos == TEAM_BITS_PER_WORD)
                {
                    fc.trCurKey.push_back(killWord);
                    killWord = 0;
                    bitPos = 0;
                }
            }
            if (bitPos > 0)
                fc.trCurKey.push_back(killWord);
        }
        if (fc.anyEnemyTransport || m_friendlyGuardedPropEnd > 0 || fc.anyFriendlyVirtualPass)
        {
            // Include live friendly positions and HP so enemy shore defense, combined-arms guarded unlocks, and virtual staging never stale-hit.
            for (int fKi = 0; fKi < static_cast<int>(m_local.units.size()); ++fKi)
            {
                const auto & fp = m_local.units[static_cast<std::size_t>(fKi)];
                if (!fp.present || fp.enemy)
                    continue;
                const std::size_t fU = static_cast<std::size_t>(fKi);
                const double fHp = friendlyHpAfterReply(fKi);
                const TilePoint fDest = fc.trActorDestGen[fU] == trGen ? fc.trActorDestVal[fU] : fp.tile;
                const std::uint64_t hpCode = static_cast<std::uint64_t>(
                    std::clamp(static_cast<int>(std::llround(fHp * TR_KEY_HP_SCALE)), 0, TR_KEY_HP_MAX));
                const std::uint64_t packed =
                    (static_cast<std::uint64_t>(static_cast<std::uint16_t>(fDest.x)) << TR_KEY_F_SHIFT_X) |
                    (static_cast<std::uint64_t>(static_cast<std::uint16_t>(fDest.y)) << TR_KEY_F_SHIFT_Y) |
                    hpCode;
                fc.trCurKey.push_back(packed);
            }
        }
        if (!m_forwardEnemies.empty())
        {
            std::uint64_t feWord = 0;
            std::size_t bitPos = 0;
            for (const auto & fe : m_forwardEnemies)
            {
                const int hpCode = std::clamp(
                    static_cast<int>(std::llround(enemyHpAfterOwn(fe.ki) * TR_KEY_HP_SCALE)), 0, TR_KEY_HP_MAX);
                const std::uint64_t detBit =
                    (std::ranges::find(deterredShooters, fe.ki) != deterredShooters.end())
                    ? TR_KEY_ENEMY_DETERRED_BIT : 0ULL;
                const std::uint64_t code = (static_cast<std::uint64_t>(hpCode) & TR_KEY_ENEMY_HP_MASK) | detBit;
                feWord |= (code << bitPos);
                bitPos += TR_KEY_ENEMY_SLOT_BITS;
                if (bitPos >= TEAM_BITS_PER_WORD)
                {
                    fc.trCurKey.push_back(feWord);
                    feWord = 0;
                    bitPos = 0;
                }
            }
            if (bitPos > 0)
                fc.trCurKey.push_back(feWord);
        }
        if (anyUnload)
        {
            std::uint64_t adjWord = 0;
            std::size_t adjShift = 0;
            for (const auto & info : m_friendlyTransports)
            {
                const std::size_t trU = static_cast<std::size_t>(info.trKi);
                if (fc.trUnloadingGen[trU] != trGen)
                    continue;
                const TilePoint uTile = fc.trUnloadTile[trU];
                std::uint64_t mask = 0;
                for (std::size_t d = 0; d < ENTRY_DIRECTIONS.size(); ++d)
                {
                    const StepVector step = entryStep(ENTRY_DIRECTIONS[d]);
                    const TilePoint adj{uTile.x + step.dx, uTile.y + step.dy};
                    if (adj.x >= 0 && adj.x < m_local.width && adj.y >= 0 && adj.y < m_local.height &&
                        fc.trFriendlyFinalGen[cellIdxOf(adj)] == trGen)
                    {
                        mask |= (1ULL << d);
                    }
                }
                adjWord |= (mask << adjShift);
                adjShift += ENTRY_DIRECTIONS.size();
                if (adjShift >= TEAM_BITS_PER_WORD)
                {
                    fc.trCurKey.push_back(adjWord);
                    adjWord = 0;
                    adjShift = 0;
                }
            }
            if (adjShift > 0)
                fc.trCurKey.push_back(adjWord);
        }
        if (fc.overmatch.evalGen != 0)
        {
            for (int uKi = 0; uKi < static_cast<int>(m_unitCount); ++uKi)
            {
                const std::size_t u = static_cast<std::size_t>(uKi);
                const bool fConc = u < fc.overmatch.friendlyConcededMask.size() &&
                    fc.overmatch.friendlyConcededMask[u] != 0;
                const bool eConc = u < fc.overmatch.enemyConcededMask.size() &&
                    fc.overmatch.enemyConcededMask[u] != 0;
                if (!fConc && !eConc)
                    continue;
                const MilliFunds loss = fConc ? fc.overmatch.friendlyOvermatchLoss[u] : fc.overmatch.enemyOvermatchLoss[u];
                const int ovT = fConc ? fc.overmatch.friendlyOvermatchTurn[u] : fc.overmatch.enemyOvermatchTurn[u];
                fc.trCurKey.push_back(
                    (static_cast<std::uint64_t>(static_cast<std::uint32_t>(uKi)) << TR_KEY_SHIFT_HI) |
                    (static_cast<std::uint64_t>(fConc ? 1u : 0u) << TR_KEY_BIT_ALIVE) |
                    static_cast<std::uint64_t>(std::clamp(ovT, 0, TR_KEY_CAP_MASK)));
                fc.trCurKey.push_back(static_cast<std::uint64_t>(loss));
            }
        }
        if (fc.hasTrLast && fc.trCurKey == fc.trLastKey)
            return fc.trLastVal;

        const auto forEachEffectiveCargo = [&](int carrierKi, auto && fn) {
            if (carrierKi < 0 || static_cast<std::size_t>(carrierKi) >= m_local.units.size())
                return;
            const std::size_t u = static_cast<std::size_t>(carrierKi);
            const int skipKi = fc.trUnloadingGen[u] == trGen ? fc.trUnloadCargoKi[u] : NO_UNIT;
            for (const int cKi : m_local.units[u].loadedCargoKis)
            {
                if (cKi != skipKi)
                    fn(cKi);
            }
            if (fc.trLoadingIntoGen[u] == trGen)
            {
                for (const auto & [partnerKi, pKi] : fc.trLoadingIntoLinks)
                {
                    if (partnerKi == carrierKi && pKi != skipKi)
                        fn(pKi);
                }
            }
        };
        const auto recursiveCargoLossOnly = [&](auto && self, int carrierKi, int depth) -> MilliFunds {
            if (depth >= UNIFIED_MAX_NESTED_TRANSPORT_DEPTH)
                return 0;
            MilliFunds loss = 0;
            forEachEffectiveCargo(carrierKi, [&](int cKi) {
                if (cKi < 0 || cKi >= static_cast<int>(m_local.units.size()))
                    return;
                const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
                const double cHp = cp.realHp > 0.0 ? cp.realHp : static_cast<double>(UNIT_HP_STEPS);
                RelativeStockDetail::checkedAdd(loss, combatCapitalLoss(cp.replacementCost, cHp, 0.0));
                RelativeStockDetail::checkedAdd(loss, self(self, cKi, depth + 1));
            });
            return loss;
        };
        const auto hasNestedCapper = [&](auto && self, int uKi, int depth) -> bool {
            if (depth >= UNIFIED_MAX_NESTED_TRANSPORT_DEPTH || uKi < 0 || uKi >= static_cast<int>(m_local.units.size()))
                return false;
            if (m_local.units[static_cast<std::size_t>(uKi)].capper)
                return true;
            bool found = false;
            forEachEffectiveCargo(uKi, [&](int cKi) {
                if (!found && self(self, cKi, depth + 1))
                    found = true;
            });
            return found;
        };
        const auto hasNestedCombat = [&](auto && self, int uKi, int depth) -> bool {
            if (depth >= UNIFIED_MAX_NESTED_TRANSPORT_DEPTH || uKi < 0 || uKi >= static_cast<int>(m_local.units.size()))
                return false;
            if (m_local.units[static_cast<std::size_t>(uKi)].hasNativeWeapon)
                return true;
            bool found = false;
            forEachEffectiveCargo(uKi, [&](int cKi) {
                if (!found && self(self, cKi, depth + 1))
                    found = true;
            });
            return found;
        };

        const auto isPropLiveOccupiedByDefender = [&](std::size_t pi, bool enemySide) -> bool {
            if (!enemySide)
            {
                if (pi < fc.ferryPropEnemyOccKi.size())
                {
                    const int occKi = fc.ferryPropEnemyOccKi[pi];
                    if (occKi != NO_UNIT && enemyHpAfterOwn(occKi) > 0.0)
                        return true;
                }
                return false;
            }
            const TilePoint pt = m_ferryProperties[pi].tile;
            return pt.x >= 0 && pt.x < m_local.width && pt.y >= 0 && pt.y < m_local.height &&
                   fc.trFriendlyFinalGen[cellIdxOf(pt)] == trGen;
        };

        const auto capTurnsForUnitAtHp = [&](int uKi, double hpVal) -> int {
            const int effSteps = ceilHpSteps(hpVal);
            if (effSteps <= 0)
                return H;
            const auto & up = m_local.units[static_cast<std::size_t>(uKi)];
            const double origHp = up.realHp > 0.0 ? up.realHp : static_cast<double>(UNIT_HP_STEPS);
            const int origSteps = std::max(1, ceilHpSteps(origHp));
            const int baseRate = (uKi >= 0 && uKi < static_cast<int>(m_knowledge.units().size()) &&
                                  m_knowledge.units()[static_cast<std::size_t>(uKi)].captureRate > 0)
                ? m_knowledge.units()[static_cast<std::size_t>(uKi)].captureRate
                : origSteps;
            const int lostSteps = std::max(0, origSteps - effSteps);
            const int effRate = replyCaptureRate(baseRate, lostSteps, false);
            if (effRate <= 0)
                return H;
            return (capPts + effRate - 1) / effRate;
        };

        // Combat ferry value: weapon-matched engagement speedup plus contested-island guarded-property capture unlock.
        const auto combatDropValueFor = [&](int uKi, double uHp, int driveMove, int baseActTurn,
                                            const FerryDropOption & drop, bool forEnemy, bool isNestedUnit,
                                            std::vector<std::uint8_t> & localClaimedGuarded,
                                            std::vector<int> * usedGuardedOut) -> MilliFunds {
            if (uKi < 0 || uKi >= static_cast<int>(m_local.units.size()) || uHp <= 0.0 || baseActTurn >= H)
                return 0;
            const auto & up = m_local.units[static_cast<std::size_t>(uKi)];
            if (!up.hasNativeWeapon || up.replacementCost <= 0)
                return 0;
            const MilliFunds uCap = static_cast<MilliFunds>(
                std::llround(static_cast<double>(up.replacementCost) * (uHp / UNIFIED_HP_STEPS_DOUBLE)));
            if (uCap <= 0)
                return 0;
            const int uMove = std::max(1, up.movement);
            const int uGridId = pawnTravelGrid(up);
            const auto [uMinR, uMaxR] = unitAttackRange(uKi);
            (void)uMaxR;
            const std::size_t uIdx = static_cast<std::size_t>(uKi);
            const bool uConceded = !forEnemy
                ? ((fc.overmatch.evalGen != 0 && uIdx < fc.overmatch.friendlyConcededMask.size() &&
                    fc.overmatch.friendlyConcededMask[uIdx] != 0) ||
                   (uIdx < m_unitOriginConceded.size() && m_unitOriginConceded[uIdx] != 0))
                : ((fc.overmatch.evalGen != 0 && uIdx < fc.overmatch.enemyConcededMask.size() &&
                    fc.overmatch.enemyConcededMask[uIdx] != 0) ||
                   (uIdx < m_unitOriginConceded.size() && m_unitOriginConceded[uIdx] != 0));
            const bool uEvacuatingOtherLandmass = uConceded &&
                (!up.present || up.tile == INVALID_TILE ||
                 gridTileDistance(uGridId, up.tile, drop.unloadTile, false) >= UNIFIED_UNREACHABLE_COST);

            MilliFunds combatGain = 0;

            int bestMatchWalkCost = UNIFIED_UNREACHABLE_COST;
            MilliFunds maxMatchTargetCap = 0;
            for (const auto & [targetKi, rawWalkCost] : drop.reachableEnemies)
            {
                if (targetKi < 0 || static_cast<std::size_t>(targetKi) >= m_local.units.size())
                    continue;
                const double tHp = !forEnemy ? enemyHpAfterOwn(targetKi) : friendlyHpAfterReply(targetKi);
                if (tHp <= 0.0)
                    continue;
                if (maxWeaponBaseDamage(uKi, targetKi, uMinR) <= 0.0)
                    continue;
                const auto & tp = m_local.units[static_cast<std::size_t>(targetKi)];
                if (tp.replacementCost <= 0)
                    continue;
                int effWalkCost = rawWalkCost;
                if (forEnemy)
                {
                    const std::size_t tU = static_cast<std::size_t>(targetKi);
                    if (fc.trActorDestGen[tU] == trGen && fc.trActorDestVal[tU] != tp.tile)
                    {
                        effWalkCost = gridTileDistance(drop.passengerGridId, drop.unloadTile, fc.trActorDestVal[tU], true);
                        if (effWalkCost >= UNIFIED_UNREACHABLE_COST)
                            continue;
                    }
                }
                const MilliFunds tCap = static_cast<MilliFunds>(
                    std::llround(static_cast<double>(tp.replacementCost) * (tHp / UNIFIED_HP_STEPS_DOUBLE)));
                if (tCap <= 0)
                    continue;
                if (effWalkCost < bestMatchWalkCost)
                    bestMatchWalkCost = effWalkCost;
                if (tCap > maxMatchTargetCap)
                    maxMatchTargetCap = tCap;
            }
            if (bestMatchWalkCost < UNIFIED_UNREACHABLE_COST && maxMatchTargetCap > 0)
            {
                const int eTurns = bestMatchWalkCost == 0 ? 0 : (bestMatchWalkCost + driveMove - 1) / driveMove;
                const int arriveTurn = baseActTurn + eTurns;
                int walkArriveTurn = H;
                if (!uEvacuatingOtherLandmass && !isNestedUnit && up.present && up.tile != INVALID_TILE)
                {
                    if (!forEnemy)
                    {
                        const int walkCost = enemyPathDistance(uKi, up.tile);
                        if (walkCost < UNIFIED_UNREACHABLE_COST)
                            walkArriveTurn = walkCost == 0 ? 0 : (walkCost + uMove - 1) / uMove;
                    }
                    else
                    {
                        int bestLandWalk = UNIFIED_UNREACHABLE_COST;
                        for (int fKi = 0; fKi < static_cast<int>(m_local.units.size()); ++fKi)
                        {
                            const auto & fp = m_local.units[static_cast<std::size_t>(fKi)];
                            if (!fp.present || fp.enemy || friendlyHpAfterReply(fKi) <= 0.0)
                                continue;
                            if (maxWeaponBaseDamage(uKi, fKi, uMinR) <= 0.0)
                                continue;
                            const std::size_t fU = static_cast<std::size_t>(fKi);
                            const TilePoint fPos = fc.trActorDestGen[fU] == trGen ? fc.trActorDestVal[fU] : fp.tile;
                            const int d = gridTileDistance(uGridId, up.tile, fPos, true);
                            if (d < bestLandWalk)
                                bestLandWalk = d;
                        }
                        if (bestLandWalk < UNIFIED_UNREACHABLE_COST)
                            walkArriveTurn = bestLandWalk == 0 ? 0 : (bestLandWalk + uMove - 1) / uMove;
                    }
                }
                if (arriveTurn < H && arriveTurn < walkArriveTurn)
                {
                    const MilliFunds stake = std::min(uCap, maxMatchTargetCap);
                    const MilliFunds ferryVal = (stake * static_cast<MilliFunds>(H - arriveTurn)) / H;
                    const MilliFunds walkVal = walkArriveTurn < H
                        ? (stake * static_cast<MilliFunds>(H - walkArriveTurn)) / H
                        : 0;
                    combatGain += std::max<MilliFunds>(0, ferryVal - walkVal);
                }
            }

            bool hasMeleeScreenAtDrop = (uMinR <= 1);
            if (!hasMeleeScreenAtDrop && !drop.guardedPropWalkCosts.empty())
            {
                for (int sKi = 0; sKi < static_cast<int>(m_local.units.size()); ++sKi)
                {
                    if (sKi == uKi)
                        continue;
                    const auto & sp = m_local.units[static_cast<std::size_t>(sKi)];
                    if (!sp.present || (sp.enemy != forEnemy) || !sp.hasNativeWeapon)
                        continue;
                    const double sHp = !forEnemy ? friendlyHpAfterReply(sKi) : enemyHpAfterOwn(sKi);
                    if (sHp <= 0.0)
                        continue;
                    const auto [sMinR, sMaxR] = unitAttackRange(sKi);
                    (void)sMaxR;
                    if (sMinR > 1)
                        continue;
                    const std::size_t sU = static_cast<std::size_t>(sKi);
                    const TilePoint sPos = (!forEnemy && fc.trActorDestGen[sU] == trGen)
                        ? fc.trActorDestVal[sU] : sp.tile;
                    if (gridTileDistance(pawnTravelGrid(sp), sPos, drop.unloadTile, true) < UNIFIED_UNREACHABLE_COST)
                    {
                        hasMeleeScreenAtDrop = true;
                        break;
                    }
                }
                if (!hasMeleeScreenAtDrop && !up.present && up.carrierKnowledgeIndex != NO_UNIT)
                {
                    forEachEffectiveCargo(up.carrierKnowledgeIndex, [&](int cKi) {
                        if (hasMeleeScreenAtDrop || cKi == uKi || cKi < 0 ||
                            static_cast<std::size_t>(cKi) >= m_local.units.size())
                            return;
                        const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
                        if (!cp.hasNativeWeapon)
                            return;
                        const auto [cMinR, cMaxR] = unitAttackRange(cKi);
                        (void)cMaxR;
                        const int cGrid = pawnTravelGrid(cp);
                        if (cMinR <= 1 && cGrid >= 0 && static_cast<std::size_t>(cGrid) < m_local.grids.size() &&
                            tileEnterable(m_local.grids[static_cast<std::size_t>(cGrid)], drop.unloadTile))
                            hasMeleeScreenAtDrop = true;
                    });
                }
            }

            if (fc.trGuardedSupportCache.size() < m_guardedFerryProperties.size())
                fc.trGuardedSupportCache.resize(m_guardedFerryProperties.size());

            int curGPropTurn = baseActTurn;
            TilePoint curGPropTile = drop.unloadTile;
            bool hasPrevGProp = false;
            for (const auto & [gpi, firstPropWalkCost] : drop.guardedPropWalkCosts)
            {
                if (gpi < 0 || static_cast<std::size_t>(gpi) >= m_guardedFerryProperties.size() ||
                    static_cast<std::size_t>(gpi) >= localClaimedGuarded.size() ||
                    localClaimedGuarded[static_cast<std::size_t>(gpi)] != 0)
                    continue;
                const auto & gp = m_guardedFerryProperties[static_cast<std::size_t>(gpi)];
                auto & gCache = fc.trGuardedSupportCache[static_cast<std::size_t>(gpi)];
                if (gCache.gen != trGen || gCache.forEnemy != forEnemy)
                {
                    gCache.gen = trGen;
                    gCache.forEnemy = forEnemy;
                    gCache.liveGuardCap = 0;
                    gCache.onMapSupportCap = 0;
                    gCache.onMapSupportMaxArriveTurn = 0;
                    gCache.convoySupportCap = 0;
                    gCache.convoySupportMaxArriveTurn = 0;
                    gCache.liveGuardKis.clear();
                    gCache.liveGuardHp.clear();
                    gCache.liveGuardTile.clear();
                    gCache.liveGuardDef.clear();
                    gCache.liveGuardOnMapDpt.clear();
                    gCache.liveGuardConvoyDpt.clear();
                    gCache.supportKis.clear();
                    gCache.supportIsConvoy.clear();
                    gCache.supportUnitCap.clear();
                    gCache.supportUnitTurns.clear();
                    gCache.supportUnitShotByGuard.clear();
                    gCache.convoyMeleeScreeners.clear();
                    for (const int gKi : gp.guardEnemyKis)
                    {
                        if (gKi < 0 || static_cast<std::size_t>(gKi) >= m_local.units.size())
                            continue;
                        const auto & gPawn = m_local.units[static_cast<std::size_t>(gKi)];
                        double gHp = 0.0;
                        TilePoint gTile = gp.tile;
                        if (gPawn.present)
                        {
                            gHp = !forEnemy ? enemyHpAfterOwn(gKi) : friendlyHpAfterReply(gKi);
                            const std::size_t gU = static_cast<std::size_t>(gKi);
                            gTile = (!forEnemy || fc.trActorDestGen[gU] != trGen)
                                ? gPawn.tile : fc.trActorDestVal[gU];
                        }
                        else if (gPawn.carrierKnowledgeIndex != NO_UNIT)
                        {
                            const double cHp = !forEnemy
                                ? enemyHpAfterOwn(gPawn.carrierKnowledgeIndex)
                                : friendlyHpAfterReply(gPawn.carrierKnowledgeIndex);
                            if (cHp > 0.0)
                                gHp = gPawn.realHp > 0.0 ? gPawn.realHp : static_cast<double>(UNIT_HP_STEPS);
                        }
                        if (gHp <= 0.0)
                            continue;
                        const MilliFunds gCap = static_cast<MilliFunds>(
                            std::llround(static_cast<double>(gPawn.replacementCost) * (gHp / UNIFIED_HP_STEPS_DOUBLE)));
                        if (gCap > 0)
                            gCache.liveGuardCap += gCap;
                        gCache.liveGuardKis.push_back(gKi);
                        gCache.liveGuardHp.push_back(gHp);
                        gCache.liveGuardTile.push_back(gTile);
                        gCache.liveGuardDef.push_back(
                            m_local.defense ? m_local.defense(gKi, gTile) : TerrainDefenseRule{});
                    }
                    const std::size_t nGuards = gCache.liveGuardKis.size();
                    if (nGuards > 0 && gCache.liveGuardCap > 0)
                    {
                        gCache.liveGuardOnMapDpt.assign(nGuards, 0.0);
                        gCache.liveGuardConvoyDpt.assign(nGuards, 0.0);
                        // S_map: on-map non-loading same-side combat support across all domains.
                        for (int sKi = 0; sKi < static_cast<int>(m_local.units.size()); ++sKi)
                        {
                            const std::size_t sU = static_cast<std::size_t>(sKi);
                            const auto & sp = m_local.units[sU];
                            if (!sp.present || (sp.enemy != forEnemy) || !sp.hasNativeWeapon || sp.replacementCost <= 0)
                                continue;
                            if (!forEnemy && fc.trLoadingPassGen[sU] == trGen)
                                continue;
                            const double sHp = !forEnemy ? friendlyHpAfterReply(sKi) : enemyHpAfterOwn(sKi);
                            if (sHp <= 0.0)
                                continue;
                            const auto [sMinR, sMaxR] = unitAttackRange(sKi);
                            const TilePoint sPos = (!forEnemy && fc.trActorDestGen[sU] == trGen)
                                ? fc.trActorDestVal[sU] : sp.tile;
                            const int sMove = std::max(1, sp.movement);
                            const int sGrid = pawnTravelGrid(sp);
                            bool contributed = false;
                            int unitMinTurns = H;
                            const std::size_t shotBase = gCache.supportUnitShotByGuard.size();
                            for (std::size_t gi = 0; gi < nGuards; ++gi)
                            {
                                const int gKi = gCache.liveGuardKis[gi];
                                const double sDmg = maxWeaponBaseDamage(sKi, gKi, sMinR);
                                if (sDmg <= 0.0)
                                    continue;
                                const int sDist = (sMinR > 1 || !unitCanMoveAndFire(sKi))
                                    ? attackRingPathCost(sKi, sPos, gCache.liveGuardTile[gi], sMinR, sMaxR)
                                    : gridTileDistance(sGrid, sPos, gCache.liveGuardTile[gi], true);
                                if (sDist >= UNIFIED_UNREACHABLE_COST)
                                    continue;
                                const int sTurns = sDist == 0 ? 0 : (sDist + sMove - 1) / sMove;
                                if (sTurns >= H)
                                    continue;
                                const double sShot = engineShotDamage(
                                    terrainReducedDamage(gCache.liveGuardDef[gi], sDmg, sHp, ceilHpSteps(gCache.liveGuardHp[gi])));
                                if (sShot <= 0.0)
                                    continue;
                                if (!contributed)
                                {
                                    contributed = true;
                                    gCache.supportUnitShotByGuard.resize(shotBase + nGuards, 0.0);
                                }
                                gCache.supportUnitShotByGuard[shotBase + gi] = sShot;
                                gCache.liveGuardOnMapDpt[gi] += sShot;
                                unitMinTurns = std::min(unitMinTurns, sTurns);
                            }
                            if (contributed)
                            {
                                const MilliFunds sCap = static_cast<MilliFunds>(
                                    std::llround(static_cast<double>(sp.replacementCost) * (sHp / UNIFIED_HP_STEPS_DOUBLE)));
                                gCache.supportKis.push_back(sKi);
                                gCache.supportIsConvoy.push_back(0);
                                gCache.supportUnitCap.push_back(std::max<MilliFunds>(0, sCap));
                                gCache.supportUnitTurns.push_back(unitMinTurns);
                                if (sCap > 0)
                                {
                                    gCache.onMapSupportCap += sCap;
                                    gCache.onMapSupportMaxArriveTurn = std::max(gCache.onMapSupportMaxArriveTurn, unitMinTurns);
                                }
                            }
                        }
                        // S_convoy: symmetric multi-transport combat cargo and melee screen pooling (no transport cap).
                        const auto addConvoyUnit = [&](int cKi, double cHp, int cArriveT) {
                            if (cKi < 0 || static_cast<std::size_t>(cKi) >= m_local.units.size() ||
                                cHp <= 0.0 || cArriveT >= H)
                                return;
                            const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
                            if (!cp.hasNativeWeapon || cp.replacementCost <= 0)
                                return;
                            if (std::ranges::find(gCache.supportKis, cKi) != gCache.supportKis.end())
                                return;
                            const auto [cMinR, cMaxR] = unitAttackRange(cKi);
                            (void)cMaxR;
                            if (cMinR <= 1)
                                gCache.convoyMeleeScreeners.emplace_back(cKi, cArriveT);
                            bool contributed = false;
                            const std::size_t shotBase = gCache.supportUnitShotByGuard.size();
                            for (std::size_t gi = 0; gi < nGuards; ++gi)
                            {
                                const int gKi = gCache.liveGuardKis[gi];
                                const double cDmg = maxWeaponBaseDamage(cKi, gKi, cMinR);
                                if (cDmg <= 0.0)
                                    continue;
                                const double cShot = engineShotDamage(
                                    terrainReducedDamage(gCache.liveGuardDef[gi], cDmg, cHp, ceilHpSteps(gCache.liveGuardHp[gi])));
                                if (cShot <= 0.0)
                                    continue;
                                if (!contributed)
                                {
                                    contributed = true;
                                    gCache.supportUnitShotByGuard.resize(shotBase + nGuards, 0.0);
                                }
                                gCache.supportUnitShotByGuard[shotBase + gi] = cShot;
                                gCache.liveGuardConvoyDpt[gi] += cShot;
                            }
                            if (contributed)
                            {
                                const MilliFunds cCap = static_cast<MilliFunds>(
                                    std::llround(static_cast<double>(cp.replacementCost) * (cHp / UNIFIED_HP_STEPS_DOUBLE)));
                                gCache.supportKis.push_back(cKi);
                                gCache.supportIsConvoy.push_back(1);
                                gCache.supportUnitCap.push_back(std::max<MilliFunds>(0, cCap));
                                gCache.supportUnitTurns.push_back(cArriveT);
                                if (cCap > 0)
                                {
                                    gCache.convoySupportCap += cCap;
                                    gCache.convoySupportMaxArriveTurn = std::max(gCache.convoySupportMaxArriveTurn, cArriveT);
                                }
                            }
                        };
                        for (const auto & tInfo : m_friendlyTransports)
                        {
                            const std::size_t tU = static_cast<std::size_t>(tInfo.trKi);
                            const auto & tPawn = m_local.units[tU];
                            if (tPawn.enemy != forEnemy)
                                continue;
                            if (forEnemy)
                            {
                                if (isEnemyKilled(tInfo.trKi) || fc.trClaimedEnemyNestedGen[tU] == trGen)
                                    continue;
                            }
                            else
                            {
                                if ((fc.trActorAliveGen[tU] == trGen && fc.trActorAliveVal[tU] == 0) ||
                                    fc.trLoadingPassGen[tU] == trGen || fc.trClaimedNestedGen[tU] == trGen)
                                    continue;
                            }
                            const bool tHasActorDest = !forEnemy && fc.trActorDestGen[tU] == trGen;
                            const TilePoint tDest = tHasActorDest ? fc.trActorDestVal[tU] : tPawn.tile;
                            if (tDest.x < 0 || tDest.x >= m_local.width || tDest.y < 0 || tDest.y >= m_local.height)
                                continue;
                            const std::size_t tDestIdx = cellIdxOf(tDest);
                            if (!forEnemy && fc.trUnloadingGen[tU] == trGen)
                            {
                                const int ucKi = fc.trUnloadCargoKi[tU];
                                const TilePoint ucTile = fc.trUnloadTile[tU];
                                if (ucKi >= 0 && static_cast<std::size_t>(ucKi) < m_local.units.size() &&
                                    ucTile != INVALID_TILE)
                                {
                                    const auto & ucp = m_local.units[static_cast<std::size_t>(ucKi)];
                                    if (ucp.hasNativeWeapon && ucp.replacementCost > 0)
                                    {
                                        const int stepC = gridTileDistance(pawnTravelGrid(ucp), ucTile, gp.tile, true);
                                        if (stepC < UNIFIED_UNREACHABLE_COST)
                                        {
                                            const bool ucNewly = fc.trLoadingPassGen[static_cast<std::size_t>(ucKi)] == trGen;
                                            const int ucActT = (m_local.transporterRefresh && !ucp.cargoHasMoved && !ucNewly) ? 0 : 1;
                                            const int ucMv = std::max(1, ucp.movement);
                                            const int ucStepT = stepC == 0 ? 0 : (stepC + ucMv - 1) / ucMv;
                                            const double ucHp = ucp.realHp > 0.0 ? ucp.realHp : static_cast<double>(UNIT_HP_STEPS);
                                            addConvoyUnit(ucKi, ucHp, ucActT + ucStepT);
                                        }
                                    }
                                }
                            }
                            const auto scoreAboardCargo = [&](int cKi) {
                                if (cKi < 0 || static_cast<std::size_t>(cKi) >= m_local.units.size())
                                    return;
                                const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
                                if (!cp.hasNativeWeapon || cp.replacementCost <= 0)
                                    return;
                                const int cGrid = pawnTravelGrid(cp);
                                const int cMv = std::max(1, cp.movement);
                                const double cHp = cp.realHp > 0.0 ? cp.realHp : static_cast<double>(UNIT_HP_STEPS);
                                int bestArrT = H;
                                for (const auto & dOpt : tInfo.drops)
                                {
                                    if (dOpt.passengerGridId != cGrid || dOpt.forCapper)
                                        continue;
                                    if (tDestIdx >= dOpt.trDistToDrop.size() ||
                                        dOpt.trDistToDrop[tDestIdx] >= std::numeric_limits<std::int32_t>::max())
                                        continue;
                                    int gStepCost = UNIFIED_UNREACHABLE_COST;
                                    for (const auto & [dgpi, dc] : dOpt.guardedPropWalkCosts)
                                    {
                                        if (dgpi == gpi)
                                        {
                                            gStepCost = dc;
                                            break;
                                        }
                                    }
                                    if (gStepCost >= UNIFIED_UNREACHABLE_COST)
                                        continue;
                                    const int sCost = dOpt.trDistToDrop[tDestIdx];
                                    const int spentD = (!forEnemy && !tHasActorDest) ? 1 : 0;
                                    const int rawSailT = spentD + (sCost == 0 ? 0 : (sCost + tInfo.trMove - 1) / tInfo.trMove);
                                    const int unloadT = forEnemy ? rawSailT : std::max(1, rawSailT);
                                    const bool cNewly = !forEnemy && fc.trLoadingPassGen[static_cast<std::size_t>(cKi)] == trGen;
                                    const bool canActSame = m_local.transporterRefresh && !(unloadT == 0 && (cNewly || cp.cargoHasMoved));
                                    const int cActT = unloadT + (canActSame ? 0 : 1);
                                    const int cStepT = gStepCost == 0 ? 0 : (gStepCost + cMv - 1) / cMv;
                                    bestArrT = std::min(bestArrT, cActT + cStepT);
                                }
                                if (bestArrT < H)
                                    addConvoyUnit(cKi, cHp, bestArrT);
                            };
                            if (forEnemy)
                            {
                                for (const int cKi : tPawn.loadedCargoKis)
                                    scoreAboardCargo(cKi);
                            }
                            else
                            {
                                forEachEffectiveCargo(tInfo.trKi, scoreAboardCargo);
                            }
                        }
                    }
                }
                const std::size_t nGuards = gCache.liveGuardKis.size();
                if (nGuards == 0 || gCache.liveGuardCap <= 0)
                    continue;
                int uSuppIdx = -1;
                for (std::size_t si = 0; si < gCache.supportKis.size(); ++si)
                {
                    if (gCache.supportKis[si] == uKi)
                    {
                        uSuppIdx = static_cast<int>(si);
                        break;
                    }
                }
                const bool uInOnMap = uSuppIdx >= 0 && gCache.supportIsConvoy[static_cast<std::size_t>(uSuppIdx)] == 0;
                const bool uInConvoy = uSuppIdx >= 0 && gCache.supportIsConvoy[static_cast<std::size_t>(uSuppIdx)] != 0;
                MilliFunds effOnMapCap = gCache.onMapSupportCap;
                int effOnMapMaxArriveT = gCache.onMapSupportMaxArriveTurn;
                if (uInOnMap)
                {
                    const std::size_t uSi = static_cast<std::size_t>(uSuppIdx);
                    effOnMapCap = std::max<MilliFunds>(0, gCache.onMapSupportCap - gCache.supportUnitCap[uSi]);
                    effOnMapMaxArriveT = 0;
                    for (std::size_t si = 0; si < gCache.supportKis.size(); ++si)
                    {
                        if (si != uSi && gCache.supportIsConvoy[si] == 0 && gCache.supportUnitCap[si] > 0)
                            effOnMapMaxArriveT = std::max(effOnMapMaxArriveT, gCache.supportUnitTurns[si]);
                    }
                }
                MilliFunds effConvoyCap = gCache.convoySupportCap;
                int effConvoyMaxArriveT = gCache.convoySupportMaxArriveTurn;
                if (uInConvoy)
                {
                    const std::size_t uSi = static_cast<std::size_t>(uSuppIdx);
                    effConvoyCap = std::max<MilliFunds>(0, gCache.convoySupportCap - gCache.supportUnitCap[uSi]);
                    effConvoyMaxArriveT = 0;
                    for (std::size_t si = 0; si < gCache.supportKis.size(); ++si)
                    {
                        if (si != uSi && gCache.supportIsConvoy[si] != 0 && gCache.supportUnitCap[si] > 0)
                            effConvoyMaxArriveT = std::max(effConvoyMaxArriveT, gCache.supportUnitTurns[si]);
                    }
                }
                const int stepCost = !hasPrevGProp
                    ? firstPropWalkCost
                    : gridTileDistance(uGridId, curGPropTile, gp.tile, true);
                if (stepCost >= UNIFIED_UNREACHABLE_COST)
                    continue;
                const int stepTurns = stepCost == 0 ? 0 : (stepCost + driveMove - 1) / driveMove;
                const int uArriveTurn = (!hasPrevGProp ? baseActTurn : curGPropTurn) + stepTurns;
                bool hasMeleeScreenForProp = hasMeleeScreenAtDrop;
                if (!hasMeleeScreenForProp)
                {
                    for (const auto & [sKi, sArr] : gCache.convoyMeleeScreeners)
                    {
                        if (sKi != uKi && sArr <= uArriveTurn)
                        {
                            hasMeleeScreenForProp = true;
                            break;
                        }
                    }
                }
                bool anyDamageableGuard = false;
                bool soloCanClearAll = true;
                bool onMapCanClearAll = effOnMapCap > 0;
                bool withOnMapCanClearAll = true;
                bool convoyCanClearAll = effConvoyCap > 0;
                int soloClearTurns = 0;
                int onMapOnlyClearTurns = 0;
                int withOnMapClearTurns = 0;
                int convoyClearTurns = 0;
                int minEnemyMeleeArriveT = UNIFIED_UNREACHABLE_COST;
                for (std::size_t gi = 0; gi < nGuards; ++gi)
                {
                    const int gKi = gCache.liveGuardKis[gi];
                    const double gHp = gCache.liveGuardHp[gi];
                    const double bDmg = maxWeaponBaseDamage(uKi, gKi, uMinR);
                    const double uShot = bDmg > 0.0
                        ? engineShotDamage(terrainReducedDamage(gCache.liveGuardDef[gi], bDmg, uHp, ceilHpSteps(gHp)))
                        : 0.0;
                    if (uShot > 0.0)
                    {
                        anyDamageableGuard = true;
                        soloClearTurns += std::max(1, static_cast<int>(std::ceil(gHp / uShot)));
                    }
                    else
                    {
                        soloCanClearAll = false;
                    }
                    double effOnMapDpt = gCache.liveGuardOnMapDpt[gi];
                    if (uInOnMap)
                    {
                        effOnMapDpt = std::max(
                            0.0,
                            effOnMapDpt - gCache.supportUnitShotByGuard[static_cast<std::size_t>(uSuppIdx) * nGuards + gi]);
                    }
                    double effConvoyDpt = gCache.liveGuardConvoyDpt[gi];
                    if (uInConvoy)
                    {
                        effConvoyDpt = std::max(
                            0.0,
                            effConvoyDpt - gCache.supportUnitShotByGuard[static_cast<std::size_t>(uSuppIdx) * nGuards + gi]);
                    }
                    if (onMapCanClearAll)
                    {
                        if (effOnMapDpt > 0.0)
                            onMapOnlyClearTurns += std::max(1, static_cast<int>(std::ceil(gHp / effOnMapDpt)));
                        else
                            onMapCanClearAll = false;
                    }
                    const double withOnMapDpt = uShot + effOnMapDpt;
                    if (withOnMapDpt > 0.0)
                        withOnMapClearTurns += std::max(1, static_cast<int>(std::ceil(gHp / withOnMapDpt)));
                    else
                        withOnMapCanClearAll = false;
                    if (convoyCanClearAll)
                    {
                        const double fullConvoyDpt = uShot + effOnMapDpt + effConvoyDpt;
                        if (fullConvoyDpt > 0.0)
                            convoyClearTurns += std::max(1, static_cast<int>(std::ceil(gHp / fullConvoyDpt)));
                        else
                            convoyCanClearAll = false;
                    }
                    if (!hasMeleeScreenForProp)
                    {
                        const auto & gPawn = m_local.units[static_cast<std::size_t>(gKi)];
                        if (gPawn.present && gPawn.hasNativeWeapon)
                        {
                            const auto [gMinR, gMaxR] = unitAttackRange(gKi);
                            (void)gMaxR;
                            if (gMinR <= 1 && maxWeaponBaseDamage(gKi, uKi, 1) > 0.0)
                            {
                                const int gDist = gridTileDistance(pawnTravelGrid(gPawn), gCache.liveGuardTile[gi], drop.unloadTile, true);
                                if (gDist < UNIFIED_UNREACHABLE_COST)
                                {
                                    const int gMv = std::max(1, gPawn.movement);
                                    const int gArriveT = gDist == 0 ? 1 : (gDist + gMv - 1) / gMv;
                                    minEnemyMeleeArriveT = std::min(minEnemyMeleeArriveT, gArriveT);
                                }
                            }
                        }
                    }
                }
                if (!anyDamageableGuard)
                    continue;
                soloClearTurns = std::clamp(soloClearTurns, 1, H);
                onMapOnlyClearTurns = std::clamp(onMapOnlyClearTurns, 1, H);
                withOnMapClearTurns = std::clamp(withOnMapClearTurns, 1, H);
                convoyClearTurns = std::clamp(convoyClearTurns, 1, H);
                int capperEta = gp.minCapperArriveTurn;
                if (up.capper)
                    capperEta = std::min(capperEta, uArriveTurn);
                if (!up.present && up.carrierKnowledgeIndex != NO_UNIT)
                {
                    forEachEffectiveCargo(up.carrierKnowledgeIndex, [&](int cKi) {
                        if (cKi == uKi || cKi < 0 || static_cast<std::size_t>(cKi) >= m_local.units.size())
                            return;
                        const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
                        if (!cp.capper)
                            return;
                        const int cGrid = pawnTravelGrid(cp);
                        if (cGrid < 0 || static_cast<std::size_t>(cGrid) >= m_local.grids.size())
                            return;
                        const int cDist = gridTileDistance(cGrid, drop.unloadTile, gp.tile, false);
                        if (cDist >= UNIFIED_UNREACHABLE_COST)
                            return;
                        const int cMv = std::max(1, cp.movement);
                        const int cWalkT = cDist <= cMv ? 0 : (cDist - 1) / cMv;
                        capperEta = std::min(capperEta, baseActTurn + cWalkT);
                    });
                }
                const auto evalUnlockCredit = [&](int engageTurn, int clearT, MilliFunds forceCap) -> MilliFunds {
                    if (forceCap <= 0)
                        return 0;
                    const int clearDoneTurn = engageTurn + clearT;
                    MilliFunds rawMarg = 0;
                    if (gp.isOwnDefense && clearDoneTurn <= gp.threatCapTurn)
                    {
                        if (gp.threatCapTurn >= H)
                            return 0;
                        rawMarg = guardedPropMarginalAtTurn(static_cast<std::size_t>(gpi), gp.threatCapTurn);
                    }
                    else
                    {
                        if (capperEta >= H)
                            return 0;
                        const int ownT = std::max(clearDoneTurn, capperEta) + FERRY_CAP_TURNS;
                        if (ownT >= H)
                            return 0;
                        rawMarg = guardedPropMarginalAtTurn(static_cast<std::size_t>(gpi), ownT);
                    }
                    if (!uEvacuatingOtherLandmass && !isNestedUnit && up.present && up.tile != INVALID_TILE && rawMarg > 0)
                    {
                        const int landWalkToProp = gridTileDistance(uGridId, up.tile, gp.tile, true);
                        if (landWalkToProp < UNIFIED_UNREACHABLE_COST)
                        {
                            const int landWalkT = landWalkToProp == 0 ? 0 : (landWalkToProp + uMove - 1) / uMove;
                            const int landDoneT = landWalkT + clearT;
                            MilliFunds landMarg = 0;
                            if (gp.isOwnDefense && landDoneT <= gp.threatCapTurn)
                                landMarg = guardedPropMarginalAtTurn(static_cast<std::size_t>(gpi), gp.threatCapTurn);
                            else if (capperEta < H)
                                landMarg = guardedPropMarginalAtTurn(
                                    static_cast<std::size_t>(gpi), std::max(landDoneT, capperEta) + FERRY_CAP_TURNS);
                            rawMarg = std::max<MilliFunds>(0, rawMarg - landMarg);
                        }
                    }
                    if (rawMarg <= 0)
                        return 0;
                    if (forceCap >= gCache.liveGuardCap)
                        return rawMarg;
                    return static_cast<MilliFunds>(
                        (static_cast<__int128>(rawMarg) * static_cast<__int128>(forceCap)) /
                        static_cast<__int128>(gCache.liveGuardCap));
                };
                // Exact telescoping convoy credit: evalUnlockCredit(S_map + S_convoy) - evalUnlockCredit(S_map).
                const MilliFunds baseOnMapCredit = (effOnMapCap > 0 && onMapCanClearAll)
                    ? evalUnlockCredit(effOnMapMaxArriveT, onMapOnlyClearTurns, effOnMapCap)
                    : 0;
                const bool soloIndirectBlocked = !hasMeleeScreenForProp && soloClearTurns > 1 && minEnemyMeleeArriveT < soloClearTurns;
                const MilliFunds soloCredit = (soloCanClearAll && !soloIndirectBlocked)
                    ? std::max<MilliFunds>(0, evalUnlockCredit(uArriveTurn, soloClearTurns, uCap) - baseOnMapCredit)
                    : 0;
                MilliFunds credit = soloCredit;
                const int soloDoneT = uArriveTurn + soloClearTurns;
                int unlockOwnTurn = (gp.isOwnDefense && soloDoneT <= gp.threatCapTurn)
                    ? soloDoneT : (std::max(soloDoneT, capperEta) + FERRY_CAP_TURNS);
                if (effOnMapCap > 0 && withOnMapCanClearAll)
                {
                    const bool combIndirectBlocked =
                        !hasMeleeScreenForProp && withOnMapClearTurns > 1 && minEnemyMeleeArriveT < withOnMapClearTurns;
                    if (!combIndirectBlocked)
                    {
                        const int combinedEngage = std::max(uArriveTurn, effOnMapMaxArriveT);
                        const MilliFunds combCredit = std::max<MilliFunds>(
                            0,
                            evalUnlockCredit(combinedEngage, withOnMapClearTurns, uCap + effOnMapCap) - baseOnMapCredit);
                        if (combCredit > credit)
                        {
                            credit = combCredit;
                            const int combDoneT = combinedEngage + withOnMapClearTurns;
                            unlockOwnTurn = (gp.isOwnDefense && combDoneT <= gp.threatCapTurn)
                                ? combDoneT : (std::max(combDoneT, capperEta) + FERRY_CAP_TURNS);
                        }
                    }
                }
                if (effConvoyCap > 0 && convoyCanClearAll)
                {
                    const bool convoyIndirectBlocked =
                        !hasMeleeScreenForProp && convoyClearTurns > 1 && minEnemyMeleeArriveT < convoyClearTurns;
                    if (!convoyIndirectBlocked)
                    {
                        const int convoyEngage = std::max(
                            std::max(uArriveTurn, effConvoyMaxArriveT),
                            effOnMapCap > 0 ? effOnMapMaxArriveT : 0);
                        const MilliFunds convoyCredit = std::max<MilliFunds>(
                            0,
                            evalUnlockCredit(convoyEngage, convoyClearTurns, uCap + effOnMapCap + effConvoyCap) - baseOnMapCredit);
                        if (convoyCredit > credit)
                        {
                            credit = convoyCredit;
                            const int convoyDoneT = convoyEngage + convoyClearTurns;
                            unlockOwnTurn = (gp.isOwnDefense && convoyDoneT <= gp.threatCapTurn)
                                ? convoyDoneT : (std::max(convoyDoneT, capperEta) + FERRY_CAP_TURNS);
                        }
                    }
                }
                if (credit <= 0)
                    continue;
                combatGain += credit;
                localClaimedGuarded[static_cast<std::size_t>(gpi)] = 1;
                if (usedGuardedOut != nullptr)
                    usedGuardedOut->push_back(gpi);
                curGPropTurn = unlockOwnTurn;
                curGPropTile = gp.tile;
                hasPrevGProp = true;
            }
            return combatGain;
        };

        // Sequential island capture or counterfactual combat speedup from dropping passenger pKi onto drop at actTurn.
        const auto dropValueForImpl = [&](auto && self, int pKi, const FerryDropOption & drop, int actTurn,
                                          double effectiveHp,
                                          std::span<const std::uint8_t> claimedProps,
                                          std::vector<int> * usedPropsOut,
                                          std::span<const std::uint8_t> claimedGuarded,
                                          std::vector<int> * usedGuardedOut,
                                          bool forEnemy, int depth) -> MilliFunds {
            if (pKi < 0 || pKi >= static_cast<int>(m_local.units.size()) || actTurn >= H ||
                effectiveHp <= 0.0 || depth >= UNIFIED_MAX_NESTED_TRANSPORT_DEPTH)
                return 0;
            const auto & pp = m_local.units[static_cast<std::size_t>(pKi)];
            const int pMove = std::max(1, pp.movement);
            const int pGridId = pawnTravelGrid(pp);

            // Recursive nested transport (e.g. Infantry inside APC unloaded from Lander).
            if (pp.transportCapacity && pp.loadingPlace > 0)
            {
                bool hasAnyNested = false;
                forEachEffectiveCargo(pKi, [&](int) { hasAnyNested = true; });
                if (!hasAnyNested)
                    return 0;
                const int unloadDelay = m_local.transporterRefresh ? 0 : 1;
                MilliFunds totalNested = 0;
                auto & localClaimed = fc.trLocalClaimedByDepth[static_cast<std::size_t>(depth)];
                localClaimed.assign(claimedProps.begin(), claimedProps.end());
                auto & localGuarded = fc.trLocalGuardedByDepth[static_cast<std::size_t>(depth)];
                localGuarded.assign(claimedGuarded.begin(), claimedGuarded.end());
                forEachEffectiveCargo(pKi, [&](int nKi) {
                    if (nKi < 0 || nKi >= static_cast<int>(m_local.units.size()))
                        return;
                    const auto & np = m_local.units[static_cast<std::size_t>(nKi)];
                    const double nHp = np.realHp > 0.0 ? np.realHp : static_cast<double>(UNIT_HP_STEPS);
                    if (nHp <= 0.0)
                        return;
                    const int nMove = std::max(1, np.movement);
                    const int nGridId = pawnTravelGrid(np);
                    if (drop.forCapper && np.capper)
                    {
                        const int nCapTurns = capTurnsForUnitAtHp(nKi, nHp);
                        if (nCapTurns >= H)
                            return;
                        int curTurn = actTurn;
                        TilePoint curTile = drop.unloadTile;
                        for (const auto & [pi, firstDriveCost] : drop.propWalkCosts)
                        {
                            if (pi < 0 || static_cast<std::size_t>(pi) >= m_ferryProperties.size() ||
                                localClaimed[static_cast<std::size_t>(pi)] != 0 ||
                                isPropLiveOccupiedByDefender(static_cast<std::size_t>(pi), forEnemy))
                                continue;
                            const TilePoint propTile = m_ferryProperties[static_cast<std::size_t>(pi)].tile;
                            int bestOwnTurn = UNIFIED_UNREACHABLE_COST;
                            const int driveCost = (curTile == drop.unloadTile)
                                ? firstDriveCost
                                : gridTileDistance(pGridId, curTile, propTile, true);
                            if (driveCost < UNIFIED_UNREACHABLE_COST)
                            {
                                const int driveTurns = driveCost == 0 ? 0 : (driveCost + pMove - 1) / pMove;
                                bestOwnTurn = std::min(bestOwnTurn, curTurn + driveTurns + unloadDelay + nCapTurns);
                            }
                            if (nGridId >= 0)
                            {
                                const int walkCost = gridTileDistance(nGridId, curTile, propTile, false);
                                if (walkCost < UNIFIED_UNREACHABLE_COST)
                                {
                                    const int walkTurns = walkCost <= nMove ? 0 : (walkCost - 1) / nMove;
                                    bestOwnTurn = std::min(bestOwnTurn, curTurn + unloadDelay + walkTurns + nCapTurns);
                                }
                            }
                            if (bestOwnTurn >= H)
                                continue;
                            const bool useSecondNested = !forEnemy &&
                                static_cast<std::size_t>(nKi) < fc.trLoadingPassGen.size() &&
                                fc.trLoadingPassGen[static_cast<std::size_t>(nKi)] == trGen &&
                                m_ferryProperties[static_cast<std::size_t>(pi)].bestWalkerKi == nKi;
                            const MilliFunds marginal = useSecondNested
                                ? propSecondMarginalAtTurn(static_cast<std::size_t>(pi), bestOwnTurn)
                                : propMarginalAtTurn(static_cast<std::size_t>(pi), bestOwnTurn);
                            if (marginal <= 0)
                                continue;
                            totalNested += marginal;
                            localClaimed[static_cast<std::size_t>(pi)] = 1;
                            if (usedPropsOut != nullptr)
                                usedPropsOut->push_back(pi);
                            curTurn = bestOwnTurn;
                            curTile = propTile;
                        }
                    }
                    else if (!drop.forCapper && np.hasNativeWeapon && np.replacementCost > 0)
                    {
                        totalNested += combatDropValueFor(
                            nKi, nHp, pMove, actTurn + unloadDelay, drop, forEnemy, true, localGuarded, usedGuardedOut);
                    }
                    else if (np.transportCapacity && np.loadingPlace > 0)
                    {
                        totalNested += self(self, nKi, drop, actTurn + unloadDelay, nHp,
                                            localClaimed, usedPropsOut, localGuarded, usedGuardedOut, forEnemy, depth + 1);
                    }
                });
                return totalNested;
            }

            if (drop.forCapper)
            {
                if (!pp.capper)
                    return 0;
                const int effCapTurns = capTurnsForUnitAtHp(pKi, effectiveHp);
                if (effCapTurns >= H)
                    return 0;
                MilliFunds gain = 0;
                int curTurn = actTurn;
                TilePoint curTile = drop.unloadTile;
                auto & localClaimed = fc.trLocalClaimedByDepth[static_cast<std::size_t>(depth)];
                localClaimed.assign(claimedProps.begin(), claimedProps.end());
                for (const auto & [pi, firstWalkCost] : drop.propWalkCosts)
                {
                    if (pi < 0 || static_cast<std::size_t>(pi) >= m_ferryProperties.size() ||
                        localClaimed[static_cast<std::size_t>(pi)] != 0 ||
                        isPropLiveOccupiedByDefender(static_cast<std::size_t>(pi), forEnemy))
                        continue;
                    const int stepCost = (curTile == drop.unloadTile)
                        ? firstWalkCost
                        : gridTileDistance(pGridId, curTile, m_ferryProperties[static_cast<std::size_t>(pi)].tile, false);
                    if (stepCost >= UNIFIED_UNREACHABLE_COST)
                        continue;
                    // A capper within 1 move walks onto the property and starts capturing on the same turn.
                    const int walkTurns = stepCost <= pMove ? 0 : (stepCost - 1) / pMove;
                    const int ownTurn = curTurn + walkTurns + effCapTurns;
                    if (ownTurn >= H)
                        continue;
                    const bool useSecondDirect = !forEnemy &&
                        static_cast<std::size_t>(pKi) < fc.trLoadingPassGen.size() &&
                        fc.trLoadingPassGen[static_cast<std::size_t>(pKi)] == trGen &&
                        m_ferryProperties[static_cast<std::size_t>(pi)].bestWalkerKi == pKi;
                    const MilliFunds marginal = useSecondDirect
                        ? propSecondMarginalAtTurn(static_cast<std::size_t>(pi), ownTurn)
                        : propMarginalAtTurn(static_cast<std::size_t>(pi), ownTurn);
                    if (marginal <= 0)
                        continue;
                    gain += marginal;
                    localClaimed[static_cast<std::size_t>(pi)] = 1;
                    if (usedPropsOut != nullptr)
                        usedPropsOut->push_back(pi);
                    curTurn = ownTurn;
                    curTile = m_ferryProperties[static_cast<std::size_t>(pi)].tile;
                }
                return gain;
            }
            auto & localGuarded = fc.trLocalGuardedByDepth[static_cast<std::size_t>(depth)];
            localGuarded.assign(claimedGuarded.begin(), claimedGuarded.end());
            return combatDropValueFor(
                pKi, effectiveHp, pMove, actTurn, drop, forEnemy, false, localGuarded, usedGuardedOut);
        };
        const auto dropValueFor = [&](int pKi, const FerryDropOption & drop, int actTurn, double effectiveHp,
                                      std::span<const std::uint8_t> claimedProps,
                                      std::vector<int> * usedPropsOut,
                                      std::span<const std::uint8_t> claimedGuarded,
                                      std::vector<int> * usedGuardedOut,
                                      bool forEnemy) -> MilliFunds {
            return dropValueForImpl(
                dropValueForImpl, pKi, drop, actTurn, effectiveHp,
                claimedProps, usedPropsOut, claimedGuarded, usedGuardedOut, forEnemy, 0);
        };

        // Exact up-to-3-attacker combo E0 evaluation with post-E0 surviving HP conservation (symmetric for both sides).
        const auto evaluateUnloadAfterE0Combo = [&](int cargoKi, TilePoint uTile, TilePoint transportTile,
                                                    const FerryDropOption & drop, int actTurn,
                                                    std::span<const std::uint8_t> claimedProps,
                                                    std::vector<int> * usedPropsOut,
                                                    std::span<const std::uint8_t> claimedGuarded,
                                                    std::vector<int> * usedGuardedOut,
                                                    bool forEnemy, bool checkBlockerOcc) -> MilliFunds {
            if (cargoKi < 0 || cargoKi >= static_cast<int>(m_local.units.size()) || uTile == INVALID_TILE)
                return 0;
            const auto & cp = m_local.units[static_cast<std::size_t>(cargoKi)];
            const double cargoHp = cp.realHp > 0.0 ? cp.realHp : static_cast<double>(UNIT_HP_STEPS);
            if (cargoHp <= 0.0)
                return 0;
            if (cp.replacementCost <= 0)
                return dropValueFor(cargoKi, drop, actTurn, cargoHp, claimedProps, usedPropsOut, claimedGuarded, usedGuardedOut, forEnemy);

            const TerrainDefenseRule defRule = m_local.defense ? m_local.defense(cargoKi, uTile) : TerrainDefenseRule{};
            const auto [cMinR, cMaxR] = unitAttackRange(cargoKi);
            (void)cMinR;
            (void)cMaxR;
            const bool cargoCanCounterMelee = cp.hasNativeWeapon && unitCanCounterAtDistance(cargoKi, 1);
            const bool cargoCanCounterRanged = cp.hasNativeWeapon && unitCanCounterOnRangeAttacks(cargoKi);

            struct UnloadAttackerCand
            {
                int ki{NO_UNIT};
                double hp{0.0};
                MilliFunds cost{0};
                double baseDmg{0.0};
                double counterBaseDmg{0.0};
                double firstShot{0.0};
                bool isMelee{false};
                std::uint8_t adjMask{0};
                std::array<TerrainDefenseRule, ENTRY_DIRECTIONS.size()> attDef{};
                TerrainDefenseRule rangedAttDef{};
            };
            std::vector<UnloadAttackerCand> cands;
            const auto considerAttacker = [&](int aKi, double aHp, MilliFunds aCost, TilePoint aPos,
                                              int aMove, int aMinR, int aMaxR) {
                if (aHp <= 0.0)
                    return;
                const int mDist = manhattanDistance(aPos, uTile);
                const bool rangedHybridStrike = aMinR <= 1 && aMaxR > 1 && aMove == 0 && mDist > 1;
                const int fireDist = (aMinR > 1 || rangedHybridStrike)
                    ? ((mDist >= aMinR && mDist <= aMaxR) ? mDist : aMinR)
                    : 1;
                const double baseDmg = maxWeaponBaseDamage(aKi, cargoKi, fireDist);
                if (baseDmg <= 0.0)
                    return;
                const double firstShot = engineShotDamage(terrainReducedDamage(defRule, baseDmg, aHp, ceilHpSteps(cargoHp)));
                if (firstShot <= 0.0)
                    return;
                UnloadAttackerCand cand;
                cand.ki = aKi;
                cand.hp = aHp;
                cand.cost = aCost;
                cand.baseDmg = baseDmg;
                cand.firstShot = firstShot;
                if (aMinR > 1 || rangedHybridStrike)
                {
                    if (!canUnitReachAttack(aKi, aPos, uTile, aMove, aMinR, aMaxR))
                        return;
                    cand.isMelee = false;
                    if (cargoCanCounterRanged && unitCanCounterAtDistance(cargoKi, fireDist))
                    {
                        cand.counterBaseDmg = maxWeaponBaseDamage(cargoKi, aKi, fireDist);
                        cand.rangedAttDef = m_local.defense ? m_local.defense(aKi, aPos) : TerrainDefenseRule{};
                    }
                }
                else
                {
                    cand.isMelee = true;
                    std::uint8_t mask = 0;
                    for (std::size_t d = 0; d < ENTRY_DIRECTIONS.size(); ++d)
                    {
                        const StepVector step = entryStep(ENTRY_DIRECTIONS[d]);
                        const TilePoint adj{uTile.x + step.dx, uTile.y + step.dy};
                        if (adj.x < 0 || adj.x >= m_local.width || adj.y < 0 || adj.y >= m_local.height)
                            continue;
                        if (adj == transportTile)
                            continue;
                        if (checkBlockerOcc && fc.trFriendlyFinalGen[cellIdxOf(adj)] == trGen)
                            continue;
                        const bool reaches = (aPos == adj) ||
                            (aMove > 0 && gridMoveCostForUnit(aKi, aPos, adj) <= aMove);
                        if (!reaches)
                            continue;
                        mask |= static_cast<std::uint8_t>(1u << d);
                        cand.attDef[d] = m_local.defense ? m_local.defense(aKi, adj) : TerrainDefenseRule{};
                    }
                    if (mask == 0)
                        return;
                    cand.adjMask = mask;
                    cand.counterBaseDmg = cargoCanCounterMelee ? maxWeaponBaseDamage(cargoKi, aKi, 1) : 0.0;
                }
                cands.push_back(cand);
            };

            if (!forEnemy)
            {
                for (const auto & fe : m_forwardEnemies)
                {
                    const double eHp = enemyHpAfterOwn(fe.ki);
                    if (eHp <= 0.0)
                        continue;
                    if (std::ranges::find(deterredShooters, fe.ki) != deterredShooters.end())
                        continue;
                    const int eMove = fe.canMoveAndFire ? fe.move : 0;
                    considerAttacker(fe.ki, eHp, fe.cost, fe.initialTile, eMove, fe.minRange, fe.maxRange);
                }
            }
            else
            {
                for (int fKi = 0; fKi < static_cast<int>(m_local.units.size()); ++fKi)
                {
                    const auto & fp = m_local.units[static_cast<std::size_t>(fKi)];
                    if (!fp.present || fp.enemy || !fp.hasNativeWeapon)
                        continue;
                    const double fHp = friendlyHpAfterReply(fKi);
                    if (fHp <= 0.0)
                        continue;
                    const auto [fMinR, fMaxR] = unitAttackRange(fKi);
                    const int fMove = unitCanMoveAndFire(fKi) ? std::max(0, fp.movement) : 0;
                    const std::size_t fU = static_cast<std::size_t>(fKi);
                    const TilePoint fPos = fc.trActorDestGen[fU] == trGen ? fc.trActorDestVal[fU] : fp.tile;
                    considerAttacker(fKi, fHp, fp.replacementCost, fPos, fMove, fMinR, fMaxR);
                }
            }

            if (cands.empty())
                return dropValueFor(cargoKi, drop, actTurn, cargoHp, claimedProps, usedPropsOut, claimedGuarded, usedGuardedOut, forEnemy);

            if (cands.size() > UNLOAD_E0_MAX_CANDIDATE_ATTACKERS)
            {
                std::partial_sort(
                    cands.begin(),
                    cands.begin() + static_cast<std::ptrdiff_t>(UNLOAD_E0_MAX_CANDIDATE_ATTACKERS),
                    cands.end(),
                    [](const UnloadAttackerCand & a, const UnloadAttackerCand & b) {
                        if (a.firstShot != b.firstShot) return a.firstShot > b.firstShot;
                        if (a.isMelee != b.isMelee) return !a.isMelee;
                        return a.ki < b.ki;
                    });
                cands.resize(UNLOAD_E0_MAX_CANDIDATE_ATTACKERS);
            }

            const MilliFunds nestedLossOnKill = recursiveCargoLossOnly(recursiveCargoLossOnly, cargoKi, 0);
            const bool useBucketMemo = drop.forCapper || (cp.transportCapacity && cp.loadingPlace > 0);
            std::array<bool, UNLOAD_E0_HP_BUCKETS> bucketComputed{};
            std::array<MilliFunds, UNLOAD_E0_HP_BUCKETS> bucketVal{};
            std::array<std::vector<int>, UNLOAD_E0_HP_BUCKETS> bucketProps;
            std::array<std::vector<int>, UNLOAD_E0_HP_BUCKETS> bucketGuarded;
            fc.trCombatHpMemo.clear();

            const auto deliverValForHp = [&](double remHp) -> MilliFunds {
                if (remHp <= 0.0)
                    return 0;
                if (useBucketMemo)
                {
                    const int b = std::clamp(ceilHpSteps(remHp), 0, UNIT_HP_STEPS);
                    const std::size_t bIdx = static_cast<std::size_t>(b);
                    if (!bucketComputed[bIdx])
                    {
                        bucketComputed[bIdx] = true;
                        bucketVal[bIdx] = dropValueFor(
                            cargoKi, drop, actTurn, remHp, claimedProps, &bucketProps[bIdx],
                            claimedGuarded, &bucketGuarded[bIdx], forEnemy);
                    }
                    return bucketVal[bIdx];
                }
                const std::int64_t hpKey = static_cast<std::int64_t>(std::llround(remHp * UNLOAD_E0_HP_KEY_SCALE));
                for (const auto & [k, v] : fc.trCombatHpMemo)
                {
                    if (k == hpKey)
                        return v;
                }
                const MilliFunds v = dropValueFor(
                    cargoKi, drop, actTurn, remHp, claimedProps, nullptr, claimedGuarded, nullptr, forEnemy);
                fc.trCombatHpMemo.emplace_back(hpKey, v);
                return v;
            };

            const auto counterLossFor = [](const UnloadAttackerCand & a, std::size_t d, double nextCargoHp) -> MilliFunds {
                if (nextCargoHp <= 0.0 || a.counterBaseDmg <= 0.0)
                    return 0;
                const double rawCounter = terrainReducedDamage(a.attDef[d], a.counterBaseDmg, nextCargoHp, ceilHpSteps(a.hp));
                const double counterHit = engineShotDamage(rawCounter);
                if (counterHit <= 0.0)
                    return 0;
                const double aAfter = engineHpAfterReply(a.hp, counterHit);
                return combatCapitalLoss(a.cost, a.hp, aAfter);
            };

            MilliFunds bestNet = deliverValForHp(cargoHp);
            double bestAfterHp = cargoHp;

            if (++fc.curComboDomGen == 0)
            {
                fc.comboDomGen.fill(0);
                fc.curComboDomGen = 1;
            }
            const std::uint32_t comboDomGen = fc.curComboDomGen;

            const auto searchCombo = [&](auto && self, int depth, std::uint32_t usedAttMask,
                                         std::uint8_t usedAdjMask, double curHp, MilliFunds curCounterLoss) -> void {
                const auto tryRecurse = [&](std::uint32_t nextAttMask, std::uint8_t nextAdjMask,
                                            double nextHpVal, MilliFunds nextLossVal) {
                    const std::size_t domIdx =
                        (static_cast<std::size_t>(nextAttMask) << UNLOAD_E0_ADJ_SHIFT) |
                        static_cast<std::size_t>(nextAdjMask);
                    if (fc.comboDomGen[domIdx] == comboDomGen &&
                        fc.comboDomHp[domIdx] <= nextHpVal &&
                        fc.comboDomLoss[domIdx] <= nextLossVal)
                        return;
                    if (fc.comboDomGen[domIdx] != comboDomGen ||
                        (nextHpVal <= fc.comboDomHp[domIdx] && nextLossVal <= fc.comboDomLoss[domIdx]))
                    {
                        fc.comboDomGen[domIdx] = comboDomGen;
                        fc.comboDomHp[domIdx] = nextHpVal;
                        fc.comboDomLoss[domIdx] = nextLossVal;
                    }
                    self(self, depth + 1, nextAttMask, nextAdjMask, nextHpVal, nextLossVal);
                };
                for (std::size_t i = 0; i < cands.size(); ++i)
                {
                    const std::uint32_t attBit = 1u << i;
                    if ((usedAttMask & attBit) != 0)
                        continue;
                    const auto & a = cands[i];
                    const double rawHit = terrainReducedDamage(defRule, a.baseDmg, a.hp, ceilHpSteps(curHp));
                    const double hit = engineShotDamage(rawHit);
                    if (hit <= 0.0)
                        continue;
                    const double nextHp = engineHpAfterReply(curHp, hit);
                    MilliFunds unloaderLoss = combatCapitalLoss(cp.replacementCost, cargoHp, nextHp);
                    if (nextHp <= 0.0 && nestedLossOnKill > 0)
                        RelativeStockDetail::checkedAdd(unloaderLoss, nestedLossOnKill);
                    const MilliFunds deliverVal = deliverValForHp(nextHp);
                    const bool canRecurse = nextHp > 0.0 && (depth + 1) < static_cast<int>(UNLOAD_E0_MAX_COMBO_ATTACKERS);

                    if (!a.isMelee)
                    {
                        MilliFunds stepCounterLoss = 0;
                        if (nextHp > 0.0 && a.counterBaseDmg > 0.0)
                        {
                            const double rawCounter = terrainReducedDamage(
                                a.rangedAttDef, a.counterBaseDmg, nextHp, ceilHpSteps(a.hp));
                            const double counterHit = engineShotDamage(rawCounter);
                            if (counterHit > 0.0)
                            {
                                const double aAfter = engineHpAfterReply(a.hp, counterHit);
                                stepCounterLoss = combatCapitalLoss(a.cost, a.hp, aAfter);
                            }
                        }
                        const MilliFunds nextCounterLoss = curCounterLoss + stepCounterLoss;
                        const MilliFunds candNet = deliverVal + nextCounterLoss - unloaderLoss;
                        if (candNet < bestNet)
                        {
                            bestNet = candNet;
                            bestAfterHp = nextHp;
                        }
                        if (canRecurse)
                            tryRecurse(usedAttMask | attBit, usedAdjMask, nextHp, nextCounterLoss);
                        continue;
                    }

                    const std::uint8_t availMask = static_cast<std::uint8_t>(a.adjMask & static_cast<std::uint8_t>(~usedAdjMask));
                    if (availMask == 0)
                        continue;
                    if (nextHp <= 0.0)
                    {
                        // A lethal melee hit suffers zero counterattack damage and ends the combo regardless of direction.
                        const MilliFunds candNet = deliverVal + curCounterLoss - unloaderLoss;
                        if (candNet < bestNet)
                        {
                            bestNet = candNet;
                            bestAfterHp = nextHp;
                        }
                        continue;
                    }

                    std::uint8_t otherReachMask = 0;
                    if (canRecurse)
                    {
                        for (std::size_t j = 0; j < cands.size(); ++j)
                        {
                            if (j != i && ((usedAttMask & (1u << j)) == 0) && cands[j].isMelee)
                                otherReachMask |= cands[j].adjMask;
                        }
                    }
                    const std::uint8_t sharedMask = static_cast<std::uint8_t>(availMask & otherReachMask);
                    const std::uint8_t privMask = static_cast<std::uint8_t>(availMask & static_cast<std::uint8_t>(~otherReachMask));
                    int bestPrivD = -1;
                    MilliFunds bestPrivLoss = std::numeric_limits<MilliFunds>::max();
                    if (privMask != 0)
                    {
                        for (std::size_t d = 0; d < ENTRY_DIRECTIONS.size(); ++d)
                        {
                            if ((privMask & static_cast<std::uint8_t>(1u << d)) == 0)
                                continue;
                            const MilliFunds lossD = counterLossFor(a, d, nextHp);
                            if (lossD < bestPrivLoss)
                            {
                                bestPrivLoss = lossD;
                                bestPrivD = static_cast<int>(d);
                            }
                        }
                    }
                    const std::uint8_t tryMask = static_cast<std::uint8_t>(
                        sharedMask | (bestPrivD >= 0 ? static_cast<std::uint8_t>(1u << bestPrivD) : 0u));

                    for (std::size_t d = 0; d < ENTRY_DIRECTIONS.size(); ++d)
                    {
                        if ((tryMask & static_cast<std::uint8_t>(1u << d)) == 0)
                            continue;
                        const MilliFunds stepCounterLoss = (static_cast<int>(d) == bestPrivD)
                            ? bestPrivLoss
                            : counterLossFor(a, d, nextHp);
                        const MilliFunds nextCounterLoss = curCounterLoss + stepCounterLoss;
                        const MilliFunds candNet = deliverVal + nextCounterLoss - unloaderLoss;
                        if (candNet < bestNet)
                        {
                            bestNet = candNet;
                            bestAfterHp = nextHp;
                        }
                        if (canRecurse)
                        {
                            tryRecurse(usedAttMask | attBit,
                                       static_cast<std::uint8_t>(usedAdjMask | static_cast<std::uint8_t>(1u << d)),
                                       nextHp, nextCounterLoss);
                        }
                    }
                }
            };
            searchCombo(searchCombo, 0, 0u, 0u, cargoHp, 0);

            if (bestAfterHp > 0.0)
            {
                if (useBucketMemo)
                {
                    const int b = std::clamp(ceilHpSteps(bestAfterHp), 0, UNIT_HP_STEPS);
                    const std::size_t bIdx = static_cast<std::size_t>(b);
                    if (usedPropsOut != nullptr)
                        *usedPropsOut = bucketProps[bIdx];
                    if (usedGuardedOut != nullptr)
                        *usedGuardedOut = bucketGuarded[bIdx];
                }
                else if (usedPropsOut != nullptr || usedGuardedOut != nullptr)
                {
                    dropValueFor(cargoKi, drop, actTurn, bestAfterHp, claimedProps, usedPropsOut,
                                 claimedGuarded, usedGuardedOut, forEnemy);
                }
            }
            return bestNet;
        };

        MilliFunds total = 0;
        fc.trClaimedProps.assign(m_ferryProperties.size(), 0);
        auto & claimedProps = fc.trClaimedProps;
        for (const int capKi : fc.trCapturingList)
        {
            const std::size_t u = static_cast<std::size_t>(capKi);
            if (fc.trActorAliveGen[u] == trGen && fc.trActorAliveVal[u] == 0)
                continue;
            if (fc.trActorDestGen[u] != trGen)
                continue;
            const TilePoint capDest = fc.trActorDestVal[u];
            for (std::size_t pi = 0; pi < m_friendlyFerryPropEnd; ++pi)
            {
                if (m_ferryProperties[pi].tile == capDest)
                    claimedProps[pi] = 1;
            }
        }
        fc.trClaimedEnemyProps.assign(m_ferryProperties.size(), 0);
        auto & claimedEnemyProps = fc.trClaimedEnemyProps;
        fc.trClaimedGuarded.assign(m_guardedFerryProperties.size(), 0);
        auto & claimedGuarded = fc.trClaimedGuarded;
        fc.trClaimedEnemyGuarded.assign(m_guardedFerryProperties.size(), 0);
        auto & claimedEnemyGuarded = fc.trClaimedEnemyGuarded;

        // Exact drop value for a virtual factory-buildable passenger (generic production template, zero hardcoded unit IDs).
        const auto virtualDropValueFor = [&](const VirtualFactoryPassenger & vp, const FerryDropOption & drop,
                                             int actTurn, std::span<const std::uint8_t> curClaimedProps,
                                             std::vector<int> * usedPropsOut,
                                             std::span<const std::uint8_t> curClaimedGuarded,
                                             std::vector<int> * usedGuardedOut, bool forEnemy) -> MilliFunds {
            if (actTurn >= H || vp.gridId < 0 || vp.cost <= 0)
                return 0;
            if (drop.forCapper)
            {
                if (!vp.isCapper || vp.capTurns >= H)
                    return 0;
                MilliFunds gain = 0;
                int curTurn = actTurn;
                TilePoint curTile = drop.unloadTile;
                auto & localClaimed = fc.trLocalClaimedByDepth[0];
                localClaimed.assign(curClaimedProps.begin(), curClaimedProps.end());
                for (const auto & [pi, firstWalkCost] : drop.propWalkCosts)
                {
                    if (pi < 0 || static_cast<std::size_t>(pi) >= m_ferryProperties.size() ||
                        localClaimed[static_cast<std::size_t>(pi)] != 0 ||
                        isPropLiveOccupiedByDefender(static_cast<std::size_t>(pi), forEnemy))
                        continue;
                    const int stepCost = (curTile == drop.unloadTile)
                        ? firstWalkCost
                        : gridTileDistance(vp.gridId, curTile, m_ferryProperties[static_cast<std::size_t>(pi)].tile, false);
                    if (stepCost >= UNIFIED_UNREACHABLE_COST)
                        continue;
                    const int walkTurns = stepCost <= vp.movement ? 0 : (stepCost - 1) / vp.movement;
                    const int ownTurn = curTurn + walkTurns + vp.capTurns;
                    if (ownTurn >= H)
                        continue;
                    const MilliFunds marginal = propMarginalAtTurn(static_cast<std::size_t>(pi), ownTurn);
                    if (marginal <= 0)
                        continue;
                    gain += marginal;
                    localClaimed[static_cast<std::size_t>(pi)] = 1;
                    if (usedPropsOut != nullptr)
                        usedPropsOut->push_back(pi);
                    curTurn = ownTurn;
                    curTile = m_ferryProperties[static_cast<std::size_t>(pi)].tile;
                }
                return gain;
            }
            if (!vp.isCombat || m_productionModel == nullptr || !m_productionModel->valid())
                return 0;
            const auto & prodIn = m_productionModel->input();
            if (vp.templateIdx < 0 || static_cast<std::size_t>(vp.templateIdx) >= prodIn.templates.size())
                return 0;
            const auto & vTmpl = prodIn.templates[static_cast<std::size_t>(vp.templateIdx)];
            const auto tmplCanHurtKi = [&](int targetKi) -> bool {
                if (!forEnemy)
                {
                    for (std::size_t ei = 0; ei < prodIn.enemies.size(); ++ei)
                    {
                        if (prodIn.enemies[ei].knowledgeUnitIndex == targetKi)
                            return ei < vTmpl.baseDamageVsEnemy.size() && vTmpl.baseDamageVsEnemy[ei] > 0.0;
                    }
                    return false;
                }
                // Enemy virtual combat template against friendly unit matched by unitId in production templates.
                if (targetKi < 0 || targetKi >= static_cast<int>(m_knowledge.units().size()))
                    return false;
                const QString & fUnitId = m_knowledge.units()[static_cast<std::size_t>(targetKi)].unitId;
                for (std::size_t ti = 0; ti < prodIn.templates.size(); ++ti)
                {
                    if (prodIn.templates[ti].unitId == fUnitId)
                        return ti < vTmpl.baseDamageVsTemplate.size() && vTmpl.baseDamageVsTemplate[ti] > 0.0;
                }
                return false;
            };
            MilliFunds combatGain = 0;
            int bestMatchWalkCost = UNIFIED_UNREACHABLE_COST;
            MilliFunds maxMatchTargetCap = 0;
            for (const auto & [targetKi, rawWalkCost] : drop.reachableEnemies)
            {
                if (targetKi < 0 || static_cast<std::size_t>(targetKi) >= m_local.units.size())
                    continue;
                const double tHp = !forEnemy ? enemyHpAfterOwn(targetKi) : friendlyHpAfterReply(targetKi);
                if (tHp <= 0.0 || !tmplCanHurtKi(targetKi))
                    continue;
                const auto & tp = m_local.units[static_cast<std::size_t>(targetKi)];
                const MilliFunds tCap = static_cast<MilliFunds>(
                    std::llround(static_cast<double>(tp.replacementCost) * (tHp / UNIFIED_HP_STEPS_DOUBLE)));
                if (tCap <= 0)
                    continue;
                if (rawWalkCost < bestMatchWalkCost)
                    bestMatchWalkCost = rawWalkCost;
                if (tCap > maxMatchTargetCap)
                    maxMatchTargetCap = tCap;
            }
            if (bestMatchWalkCost < UNIFIED_UNREACHABLE_COST && maxMatchTargetCap > 0)
            {
                const int eTurns = bestMatchWalkCost == 0 ? 0 : (bestMatchWalkCost + vp.movement - 1) / vp.movement;
                const int arriveTurn = actTurn + eTurns;
                if (arriveTurn < H)
                {
                    const MilliFunds stake = std::min(vp.cost, maxMatchTargetCap);
                    combatGain += (stake * static_cast<MilliFunds>(H - arriveTurn)) / H;
                }
            }
            auto & localGuarded = fc.trLocalGuardedByDepth[0];
            localGuarded.assign(curClaimedGuarded.begin(), curClaimedGuarded.end());
            bool vHasMeleeScreen = (vTmpl.minRange <= 1);
            if (!vHasMeleeScreen && !drop.guardedPropWalkCosts.empty())
            {
                for (int sKi = 0; sKi < static_cast<int>(m_local.units.size()); ++sKi)
                {
                    const auto & sp = m_local.units[static_cast<std::size_t>(sKi)];
                    if (!sp.present || (sp.enemy != forEnemy) || !sp.hasNativeWeapon)
                        continue;
                    const double sHp = !forEnemy ? friendlyHpAfterReply(sKi) : enemyHpAfterOwn(sKi);
                    if (sHp <= 0.0)
                        continue;
                    const auto [sMinR, sMaxR] = unitAttackRange(sKi);
                    (void)sMaxR;
                    if (sMinR > 1)
                        continue;
                    const std::size_t sU = static_cast<std::size_t>(sKi);
                    const TilePoint sPos = (!forEnemy && fc.trActorDestGen[sU] == trGen)
                        ? fc.trActorDestVal[sU] : sp.tile;
                    if (gridTileDistance(pawnTravelGrid(sp), sPos, drop.unloadTile, true) < UNIFIED_UNREACHABLE_COST)
                    {
                        vHasMeleeScreen = true;
                        break;
                    }
                }
            }
            for (const auto & [gpi, propWalkCost] : drop.guardedPropWalkCosts)
            {
                if (gpi < 0 || static_cast<std::size_t>(gpi) >= m_guardedFerryProperties.size() ||
                    localGuarded[static_cast<std::size_t>(gpi)] != 0)
                    continue;
                if (!vHasMeleeScreen)
                {
                    bool convoyScreened = false;
                    if (static_cast<std::size_t>(gpi) < fc.trGuardedSupportCache.size())
                    {
                        const auto & gc = fc.trGuardedSupportCache[static_cast<std::size_t>(gpi)];
                        if (gc.gen == trGen && gc.forEnemy == forEnemy)
                        {
                            const int vArr = actTurn + (propWalkCost == 0 ? 0 : (propWalkCost + vp.movement - 1) / vp.movement);
                            for (const auto & [sKi, sArr] : gc.convoyMeleeScreeners)
                            {
                                (void)sKi;
                                if (sArr <= vArr)
                                {
                                    convoyScreened = true;
                                    break;
                                }
                            }
                        }
                    }
                    if (!convoyScreened)
                        continue;
                }
                const auto & gp = m_guardedFerryProperties[static_cast<std::size_t>(gpi)];
                MilliFunds liveGuardCap = 0;
                bool canHurtAny = false;
                for (const int gKi : gp.guardEnemyKis)
                {
                    if (gKi < 0 || static_cast<std::size_t>(gKi) >= m_local.units.size())
                        continue;
                    const double gHp = !forEnemy ? enemyHpAfterOwn(gKi) : friendlyHpAfterReply(gKi);
                    if (gHp <= 0.0)
                        continue;
                    const auto & gPawn = m_local.units[static_cast<std::size_t>(gKi)];
                    liveGuardCap += static_cast<MilliFunds>(
                        std::llround(static_cast<double>(gPawn.replacementCost) * (gHp / UNIFIED_HP_STEPS_DOUBLE)));
                    if (tmplCanHurtKi(gKi))
                        canHurtAny = true;
                }
                if (liveGuardCap <= 0 || !canHurtAny)
                    continue;
                const int stepTurns = propWalkCost == 0 ? 0 : (propWalkCost + vp.movement - 1) / vp.movement;
                const int clearDoneTurn = actTurn + stepTurns + 1;
                MilliFunds rawMarg = 0;
                if (gp.isOwnDefense && clearDoneTurn <= gp.threatCapTurn)
                {
                    if (gp.threatCapTurn >= H)
                        continue;
                    rawMarg = guardedPropMarginalAtTurn(static_cast<std::size_t>(gpi), gp.threatCapTurn);
                }
                else
                {
                    if (gp.minCapperArriveTurn >= H)
                        continue;
                    const int unlockOwnTurn = std::max(clearDoneTurn, gp.minCapperArriveTurn) + FERRY_CAP_TURNS;
                    if (unlockOwnTurn >= H)
                        continue;
                    rawMarg = guardedPropMarginalAtTurn(static_cast<std::size_t>(gpi), unlockOwnTurn);
                }
                if (rawMarg <= 0)
                    continue;
                const MilliFunds credit = (vp.cost >= liveGuardCap)
                    ? rawMarg
                    : static_cast<MilliFunds>(
                          (static_cast<__int128>(rawMarg) * static_cast<__int128>(vp.cost)) /
                          static_cast<__int128>(liveGuardCap));
                if (credit > 0)
                {
                    combatGain += credit;
                    localGuarded[static_cast<std::size_t>(gpi)] = 1;
                    if (usedGuardedOut != nullptr)
                        usedGuardedOut->push_back(gpi);
                }
            }
            return combatGain;
        };

        const auto standaloneTransportValue = [&](int innerTrKi) -> MilliFunds {
            for (const auto & innerInfo : m_friendlyTransports)
            {
                if (innerInfo.trKi != innerTrKi)
                    continue;
                const auto & innerPawn = m_local.units[static_cast<std::size_t>(innerTrKi)];
                const std::size_t u = static_cast<std::size_t>(innerTrKi);
                const bool hasActorDest = fc.trActorDestGen[u] == trGen;
                const TilePoint innerDest = hasActorDest ? fc.trActorDestVal[u] : innerPawn.tile;
                if (innerDest.x < 0 || innerDest.x >= m_local.width || innerDest.y < 0 || innerDest.y >= m_local.height)
                    return 0;
                const std::size_t innerDestIdx = cellIdxOf(innerDest);
                MilliFunds sumVal = 0;
                forEachEffectiveCargo(innerTrKi, [&](int cKi) {
                    if (cKi < 0 || cKi >= static_cast<int>(m_local.units.size()))
                        return;
                    const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
                    const double cHp = cp.realHp > 0.0 ? cp.realHp : static_cast<double>(UNIT_HP_STEPS);
                    const int cGrid = pawnTravelGrid(cp);
                    const bool asCapper = hasNestedCapper(hasNestedCapper, cKi, 0);
                    MilliFunds bestC = 0;
                    for (const auto & drop : innerInfo.drops)
                    {
                        if (drop.passengerGridId != cGrid || drop.forCapper != asCapper)
                            continue;
                        if (innerDestIdx >= drop.trDistToDrop.size() ||
                            drop.trDistToDrop[innerDestIdx] >= std::numeric_limits<std::int32_t>::max())
                            continue;
                        const int sailCost = drop.trDistToDrop[innerDestIdx];
                        const int spentDelay = hasActorDest ? 0 : 1;
                        const int sailTurns = spentDelay + (sailCost == 0 ? 0 : (sailCost + innerInfo.trMove - 1) / innerInfo.trMove);
                        const int actTurn = std::max(1, sailTurns) + (m_local.transporterRefresh ? 0 : 1);
                        bestC = std::max(bestC, dropValueFor(
                            cKi, drop, actTurn, cHp, claimedProps, nullptr, claimedGuarded, nullptr, false));
                    }
                    sumVal += bestC;
                });
                return sumVal;
            }
            return 0;
        };

        const auto evacuationSavedFor = [&](int pKi, double pHp, int pGrid, TilePoint pPos, TilePoint dropUnloadTile,
                                            int tLoad, bool forEnemy) -> MilliFunds {
            if (fc.overmatch.evalGen == 0 || pKi < 0 || static_cast<std::size_t>(pKi) >= m_unitCount ||
                pHp <= 0.0 || tLoad >= H || pPos == INVALID_TILE || dropUnloadTile == INVALID_TILE)
                return 0;
            const std::size_t pU = static_cast<std::size_t>(pKi);
            const auto & concMask = forEnemy ? fc.overmatch.enemyConcededMask : fc.overmatch.friendlyConcededMask;
            const auto & ovLoss = forEnemy ? fc.overmatch.enemyOvermatchLoss : fc.overmatch.friendlyOvermatchLoss;
            const auto & ovTurn = forEnemy ? fc.overmatch.enemyOvermatchTurn : fc.overmatch.friendlyOvermatchTurn;
            if (pU >= concMask.size() || concMask[pU] == 0)
                return 0;
            const int doomT = ovTurn[pU];
            const MilliFunds doomLoss = ovLoss[pU];
            if (doomLoss <= 0 || doomT <= tLoad || doomT >= H)
                return 0;
            if (pGrid >= 0 && static_cast<std::size_t>(pGrid) < m_local.grids.size() &&
                gridTileDistance(pGrid, pPos, dropUnloadTile, false) < UNIFIED_UNREACHABLE_COST)
                return 0;
            const auto & pp = m_local.units[pU];
            const MilliFunds liveCap = static_cast<MilliFunds>(
                std::llround(static_cast<double>(pp.replacementCost) * (pHp / UNIFIED_HP_STEPS_DOUBLE)));
            const MilliFunds savedCap = std::min(liveCap, doomLoss);
            return (savedCap * static_cast<MilliFunds>(H - tLoad)) / H;
        };

        struct CapperDropMemoEntry
        {
            std::size_t dIdx{0};
            int pGrid{0};
            int pMove{0};
            int capTurns{0};
            int actTurn{0};
            MilliFunds val{0};
            std::vector<int> props;
        };
        std::vector<CapperDropMemoEntry> capperDropMemo;

        for (const auto & info : m_friendlyTransports)
        {
            const int trKi = info.trKi;
            const std::size_t trU = static_cast<std::size_t>(trKi);
            const auto & trPawn = m_local.units[trU];

            // Symmetric enemy transport continuation (-D_enemy): killing, blocking, or shore-defending reduces enemy threat.
            if (trPawn.enemy)
            {
                if (isEnemyKilled(trKi) || fc.trClaimedEnemyNestedGen[trU] == trGen)
                    continue;
                if (trPawn.tile.x < 0 || trPawn.tile.x >= m_local.width ||
                    trPawn.tile.y < 0 || trPawn.tile.y >= m_local.height)
                    continue;
                const std::size_t eTrIdx = cellIdxOf(trPawn.tile);
                const auto dropBlockedByUs = [&](const FerryDropOption & drop) -> bool {
                    const bool dBlk = drop.dropTile.x >= 0 && drop.dropTile.x < m_local.width &&
                        drop.dropTile.y >= 0 && drop.dropTile.y < m_local.height &&
                        fc.trFriendlyFinalGen[cellIdxOf(drop.dropTile)] == trGen;
                    if (dBlk)
                        return true;
                    return drop.unloadTile.x >= 0 && drop.unloadTile.x < m_local.width &&
                        drop.unloadTile.y >= 0 && drop.unloadTile.y < m_local.height &&
                        fc.trFriendlyFinalGen[cellIdxOf(drop.unloadTile)] == trGen;
                };
                if (!trPawn.loadedCargoKis.empty())
                {
                    for (const int cKi : trPawn.loadedCargoKis)
                    {
                        if (cKi < 0 || cKi >= static_cast<int>(m_local.units.size()))
                            continue;
                        const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
                        const double cHp = cp.realHp > 0.0 ? cp.realHp : static_cast<double>(UNIT_HP_STEPS);
                        const int cGrid = pawnTravelGrid(cp);
                        const bool cargoAsCapper = hasNestedCapper(hasNestedCapper, cKi, 0);
                        MilliFunds bestVal = 0;
                        fc.trBestProps.clear();
                        fc.trBestGuarded.clear();
                        for (const auto & drop : info.drops)
                        {
                            if (drop.passengerGridId != cGrid || drop.forCapper != cargoAsCapper || dropBlockedByUs(drop))
                                continue;
                            if (eTrIdx >= drop.trDistToDrop.size() ||
                                drop.trDistToDrop[eTrIdx] >= std::numeric_limits<std::int32_t>::max())
                                continue;
                            const int sailCost = drop.trDistToDrop[eTrIdx];
                            const int sailTurns = sailCost == 0 ? 0 : (sailCost + info.trMove - 1) / info.trMove;
                            const int actTurn = sailTurns + ((m_local.transporterRefresh && !cp.cargoHasMoved) ? 0 : 1);
                            fc.trCandProps.clear();
                            fc.trCandGuarded.clear();
                            // Symmetric 1:1 parity: enemy shore drops within 1 sail turn face our live defenders' up-to-3-unit combo.
                            const MilliFunds val = (sailTurns <= 1)
                                ? evaluateUnloadAfterE0Combo(
                                      cKi, drop.unloadTile, drop.dropTile, drop, actTurn,
                                      claimedEnemyProps, &fc.trCandProps,
                                      claimedEnemyGuarded, &fc.trCandGuarded, true, false)
                                : dropValueFor(
                                      cKi, drop, actTurn, cHp,
                                      claimedEnemyProps, &fc.trCandProps,
                                      claimedEnemyGuarded, &fc.trCandGuarded, true);
                            if (val > bestVal)
                            {
                                bestVal = val;
                                fc.trBestProps.swap(fc.trCandProps);
                                fc.trBestGuarded.swap(fc.trCandGuarded);
                            }
                        }
                        if (bestVal > 0)
                        {
                            RelativeStockDetail::checkedSubtract(total, bestVal);
                            for (const int pi : fc.trBestProps)
                                claimedEnemyProps[static_cast<std::size_t>(pi)] = 1;
                            for (const int gpi : fc.trBestGuarded)
                                claimedEnemyGuarded[static_cast<std::size_t>(gpi)] = 1;
                        }
                    }
                    continue;
                }
                if (trPawn.loadedUnitCount > 0)
                    continue;
                MilliFunds bestEnemyStage = 0;
                int bestEnemyTLoad = UNIFIED_UNREACHABLE_COST;
                int bestEnemySail = UNIFIED_UNREACHABLE_COST;
                int bestEnemyTrCost = UNIFIED_UNREACHABLE_COST;
                int bestEnemyPass = NO_UNIT;
                TilePoint bestEnemyVirtualSite = INVALID_TILE;
                fc.trBestProps.clear();
                fc.trBestGuarded.clear();
                const auto betterEnemyStageTie = [&](int candTLoad, int candSail, int candTrCost) -> bool {
                    if (candTLoad != bestEnemyTLoad) return candTLoad < bestEnemyTLoad;
                    if (candSail != bestEnemySail) return candSail < bestEnemySail;
                    return candTrCost < bestEnemyTrCost;
                };
                for (const int pKi : trPawn.compatiblePassengerKis)
                {
                    if (isEnemyKilled(pKi) || fc.trUsedEnemyWaitGen[static_cast<std::size_t>(pKi)] == trGen)
                        continue;
                    const auto & pp = m_local.units[static_cast<std::size_t>(pKi)];
                    if (!pp.present || pp.carrying)
                        continue;
                    const double pHp = enemyHpAfterOwn(pKi);
                    if (pHp <= 0.0)
                        continue;
                    const bool stageAsCapper = hasNestedCapper(hasNestedCapper, pKi, 0);
                    const bool stageAsCombat = !stageAsCapper && hasNestedCombat(hasNestedCombat, pKi, 0);
                    if (!stageAsCapper && !stageAsCombat)
                        continue;
                    if (pp.tile.x < 0 || pp.tile.x >= m_local.width || pp.tile.y < 0 || pp.tile.y >= m_local.height)
                        continue;
                    const int pGrid = pawnTravelGrid(pp);
                    const int pMove = std::max(1, pp.movement);
                    const std::size_t pIdx = cellIdxOf(pp.tile);
                    for (const auto & emb : info.embarks)
                    {
                        if (emb.passengerGridId != pGrid || emb.bestDropIdx < 0 ||
                            static_cast<std::size_t>(emb.bestDropIdx) >= info.drops.size())
                            continue;
                        const auto & drop = info.drops[static_cast<std::size_t>(emb.bestDropIdx)];
                        if (drop.forCapper != stageAsCapper || dropBlockedByUs(drop))
                            continue;
                        if (eTrIdx >= emb.trDistToEmbark.size() || pIdx >= emb.pDistToEmbark.size() ||
                            emb.trDistToEmbark[eTrIdx] >= std::numeric_limits<std::int32_t>::max() ||
                            emb.pDistToEmbark[pIdx] >= std::numeric_limits<std::int32_t>::max())
                            continue;
                        const int trCost = emb.trDistToEmbark[eTrIdx];
                        const int pCost = emb.pDistToEmbark[pIdx];
                        const int trSailReadyT = trCost == 0 ? 1 : (((trCost + info.trMove - 1) / info.trMove) + 1);
                        const int pBoardT = pCost == 0 ? (trCost > 0 ? 2 : 1) : ((pCost + pMove - 1) / pMove);
                        const int tLoad = std::max(trSailReadyT, pBoardT);
                        const int sailTurns = std::max(1, (emb.sailCostToBestDrop + info.trMove - 1) / info.trMove);
                        const int actTurn = tLoad + sailTurns + (m_local.transporterRefresh ? 0 : 1);
                        fc.trCandProps.clear();
                        fc.trCandGuarded.clear();
                        const MilliFunds baseVal = dropValueFor(
                            pKi, drop, actTurn, pHp, claimedEnemyProps, &fc.trCandProps,
                            claimedEnemyGuarded, &fc.trCandGuarded, true);
                        const MilliFunds evacVal = evacuationSavedFor(
                            pKi, pHp, pGrid, pp.tile, drop.unloadTile, tLoad, true);
                        const MilliFunds val = baseVal + evacVal;
                        if (val > bestEnemyStage ||
                            (val == bestEnemyStage && bestEnemyStage > 0 &&
                             betterEnemyStageTie(tLoad, emb.sailCostToBestDrop, trCost)))
                        {
                            bestEnemyStage = val;
                            bestEnemyTLoad = tLoad;
                            bestEnemySail = emb.sailCostToBestDrop;
                            bestEnemyTrCost = trCost;
                            bestEnemyPass = pKi;
                            bestEnemyVirtualSite = INVALID_TILE;
                            fc.trBestProps.swap(fc.trCandProps);
                            fc.trBestGuarded.swap(fc.trCandGuarded);
                        }
                    }
                }
                for (const auto & vp : info.virtualPassengers)
                {
                    const std::size_t sIdx = cellIdxOf(vp.siteTile);
                    if (fc.trUsedEnemyVirtualSiteGen[sIdx] == trGen || fc.trFriendlyFinalGen[sIdx] == trGen)
                        continue;
                    for (const auto & emb : info.embarks)
                    {
                        if (emb.passengerGridId != vp.gridId || emb.bestDropIdx < 0 ||
                            static_cast<std::size_t>(emb.bestDropIdx) >= info.drops.size())
                            continue;
                        const auto & drop = info.drops[static_cast<std::size_t>(emb.bestDropIdx)];
                        if (drop.forCapper != vp.isCapper || dropBlockedByUs(drop))
                            continue;
                        if (eTrIdx >= emb.trDistToEmbark.size() || sIdx >= emb.pDistToEmbark.size() ||
                            emb.trDistToEmbark[eTrIdx] >= std::numeric_limits<std::int32_t>::max() ||
                            emb.pDistToEmbark[sIdx] >= std::numeric_limits<std::int32_t>::max())
                            continue;
                        const int trCost = emb.trDistToEmbark[eTrIdx];
                        const int trMeetT = trCost == 0 ? 0 : (trCost + info.trMove - 1) / info.trMove;
                        const int pCost = emb.pDistToEmbark[sIdx];
                        const int pMeetT = 1 + (pCost <= vp.movement ? 0 : (pCost - 1) / vp.movement);
                        const int tLoad = std::max(trMeetT == 0 ? 1 : trMeetT + 1, pMeetT);
                        const int sailTurns = std::max(1, (emb.sailCostToBestDrop + info.trMove - 1) / info.trMove);
                        const int actTurn = tLoad + sailTurns + (m_local.transporterRefresh ? 0 : 1);
                        fc.trCandProps.clear();
                        fc.trCandGuarded.clear();
                        const MilliFunds val = virtualDropValueFor(
                            vp, drop, actTurn, claimedEnemyProps, &fc.trCandProps,
                            claimedEnemyGuarded, &fc.trCandGuarded, true);
                        if (val > bestEnemyStage ||
                            (val == bestEnemyStage && bestEnemyStage > 0 && bestEnemyPass == NO_UNIT &&
                             betterEnemyStageTie(tLoad, emb.sailCostToBestDrop, trCost)))
                        {
                            bestEnemyStage = val;
                            bestEnemyTLoad = tLoad;
                            bestEnemySail = emb.sailCostToBestDrop;
                            bestEnemyTrCost = trCost;
                            bestEnemyPass = NO_UNIT;
                            bestEnemyVirtualSite = vp.siteTile;
                            fc.trBestProps.swap(fc.trCandProps);
                            fc.trBestGuarded.swap(fc.trCandGuarded);
                        }
                    }
                }
                if (bestEnemyStage > 0)
                {
                    if (bestEnemyPass != NO_UNIT)
                    {
                        fc.trUsedEnemyWaitGen[static_cast<std::size_t>(bestEnemyPass)] = trGen;
                        if (m_local.units[static_cast<std::size_t>(bestEnemyPass)].transportCapacity)
                            fc.trClaimedEnemyNestedGen[static_cast<std::size_t>(bestEnemyPass)] = trGen;
                    }
                    else if (bestEnemyVirtualSite != INVALID_TILE)
                    {
                        fc.trUsedEnemyVirtualSiteGen[cellIdxOf(bestEnemyVirtualSite)] = trGen;
                    }
                    RelativeStockDetail::checkedSubtract(total, bestEnemyStage);
                    for (const int pi : fc.trBestProps)
                        claimedEnemyProps[static_cast<std::size_t>(pi)] = 1;
                    for (const int gpi : fc.trBestGuarded)
                        claimedEnemyGuarded[static_cast<std::size_t>(gpi)] = 1;
                }
                continue;
            }

            if (fc.trLoadingPassGen[trU] == trGen || fc.trClaimedNestedGen[trU] == trGen)
                continue;
            const bool trSurvived = fc.trActorAliveGen[trU] == trGen ? (fc.trActorAliveVal[trU] != 0) : true;
            const bool trHasActorDest = fc.trActorDestGen[trU] == trGen;
            const TilePoint trDest = trHasActorDest ? fc.trActorDestVal[trU] : trPawn.tile;

            // Price newly-loaded passengers (and their nested cargo) killed if the transport itself dies in E0/vacate.
            if (!trSurvived)
            {
                if (fc.trLoadingIntoGen[trU] == trGen)
                {
                    for (const auto & [partnerKi, pKi] : fc.trLoadingIntoLinks)
                    {
                        if (partnerKi != trKi)
                            continue;
                        if (pKi >= 0 && pKi < static_cast<int>(m_local.units.size()))
                        {
                            const auto & pp = m_local.units[static_cast<std::size_t>(pKi)];
                            const double pHp = pp.realHp > 0.0 ? pp.realHp : static_cast<double>(UNIT_HP_STEPS);
                            RelativeStockDetail::checkedSubtract(
                                total, combatCapitalLoss(pp.replacementCost, pHp, 0.0));
                            RelativeStockDetail::checkedSubtract(
                                total, recursiveCargoLossOnly(recursiveCargoLossOnly, pKi, 0));
                        }
                    }
                }
                continue;
            }
            if (trDest.x < 0 || trDest.x >= m_local.width || trDest.y < 0 || trDest.y >= m_local.height)
                continue;
            const std::size_t trDestIdx = cellIdxOf(trDest);

            // 1. Price ACTION_UNLOAD cargo delivered onto unloadTile this turn using exact 3-attacker E0 combo + surviving HP.
            bool skipSection3ForNoopUnload = false;
            if (fc.trUnloadingGen[trU] == trGen)
            {
                const int unloadedCargoKi = fc.trUnloadCargoKi[trU];
                const TilePoint uTile = fc.trUnloadTile[trU];
                if (unloadedCargoKi >= 0 && unloadedCargoKi < static_cast<int>(m_local.units.size()))
                {
                    const auto & cp = m_local.units[static_cast<std::size_t>(unloadedCargoKi)];
                    const int cGrid = pawnTravelGrid(cp);
                    const bool newlyLoaded = fc.trLoadingPassGen[static_cast<std::size_t>(unloadedCargoKi)] == trGen;
                    const bool isSameTurnNoopUnload = newlyLoaded && cp.present && cp.tile != INVALID_TILE &&
                        (uTile == cp.tile ||
                         gridTileDistance(cGrid, cp.tile, uTile, false) <= std::max(1, cp.movement));
                    const int actTurn = (m_local.transporterRefresh && !cp.cargoHasMoved && !newlyLoaded) ? 0 : 1;
                    const bool unloadAsCapper = hasNestedCapper(hasNestedCapper, unloadedCargoKi, 0);
                    const bool isNested = cp.transportCapacity && cp.loadingPlace > 0;
                    const auto populateExactDrop = [&](FerryDropOption & built) {
                        built.dropTile = trDest;
                        built.unloadTile = uTile;
                        built.passengerGridId = cGrid;
                        built.forCapper = unloadAsCapper;
                        if (unloadAsCapper)
                        {
                            for (std::size_t pi = 0; pi < m_friendlyFerryPropEnd; ++pi)
                            {
                                const int d = gridTileDistance(
                                    cGrid, uTile, m_ferryProperties[pi].tile, isNested);
                                if (d < UNIFIED_UNREACHABLE_COST)
                                    built.propWalkCosts.emplace_back(static_cast<int>(pi), d);
                            }
                            std::ranges::sort(built.propWalkCosts, [](const auto & a, const auto & b) {
                                return a.second < b.second;
                            });
                        }
                        else
                        {
                            int minE = UNIFIED_UNREACHABLE_COST;
                            for (const auto & fe : m_forwardEnemies)
                            {
                                const int d = gridTileDistance(cGrid, uTile, fe.initialTile, true);
                                if (d < UNIFIED_UNREACHABLE_COST)
                                {
                                    built.reachableEnemies.emplace_back(fe.ki, d);
                                    if (d < minE) minE = d;
                                    if (fe.cost > built.maxEnemyCapAtDrop) built.maxEnemyCapAtDrop = fe.cost;
                                }
                            }
                            std::ranges::sort(built.reachableEnemies, [](const auto & a, const auto & b) {
                                return a.second < b.second;
                            });
                            for (std::size_t gpi = 0; gpi < m_friendlyGuardedPropEnd; ++gpi)
                            {
                                const int d = gridTileDistance(
                                    cGrid, uTile, m_guardedFerryProperties[gpi].tile, true);
                                if (d < UNIFIED_UNREACHABLE_COST)
                                    built.guardedPropWalkCosts.emplace_back(static_cast<int>(gpi), d);
                            }
                            std::ranges::sort(built.guardedPropWalkCosts, [](const auto & a, const auto & b) {
                                return a.second < b.second;
                            });
                            built.minEnemyWalkCost = minE;
                        }
                    };
                    const FerryDropOption * exactDropPtr = nullptr;
                    FerryDropOption exactDropFallback;
                    if (uTile.x >= 0 && uTile.x < m_local.width && uTile.y >= 0 && uTile.y < m_local.height)
                    {
                        const UnloadExactDropKey uKey{cGrid, cellIdxOf(uTile), unloadAsCapper, isNested};
                        auto it = fc.unloadExactDropCache.find(uKey);
                        if (it == fc.unloadExactDropCache.end())
                        {
                            FerryDropOption built;
                            populateExactDrop(built);
                            it = fc.unloadExactDropCache.emplace(uKey, std::move(built)).first;
                        }
                        exactDropPtr = &it->second;
                    }
                    else
                    {
                        populateExactDrop(exactDropFallback);
                        exactDropPtr = &exactDropFallback;
                    }
                    fc.trCandProps.clear();
                    fc.trCandGuarded.clear();
                    MilliFunds netUnload = evaluateUnloadAfterE0Combo(
                        unloadedCargoKi, uTile, trDest, *exactDropPtr, actTurn,
                        claimedProps, &fc.trCandProps, claimedGuarded, &fc.trCandGuarded, false, true);
                    if (isSameTurnNoopUnload)
                    {
                        netUnload = std::min<MilliFunds>(0, netUnload);
                        skipSection3ForNoopUnload = true;
                    }
                    RelativeStockDetail::checkedAdd(total, netUnload);
                    if (!isSameTurnNoopUnload)
                    {
                        for (const int pi : fc.trCandProps)
                            claimedProps[static_cast<std::size_t>(pi)] = 1;
                        for (const int gpi : fc.trCandGuarded)
                            claimedGuarded[static_cast<std::size_t>(gpi)] = 1;
                    }
                }
            }

            // 2. Price carried cargo (pre-loaded and not unloaded, plus newly loaded this turn via ACTION_LOAD).
            bool hasAboardCargo = false;
            MilliFunds bestCargoWinVal = 0;
            int bestCargoWinSail = UNIFIED_UNREACHABLE_COST;
            TilePoint bestCargoWinTile = INVALID_TILE;
            forEachEffectiveCargo(trKi, [&](int cKi) {
                hasAboardCargo = true;
                if (cKi < 0 || cKi >= static_cast<int>(m_local.units.size()))
                    return;
                const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
                const double cHp = cp.realHp > 0.0 ? cp.realHp : static_cast<double>(UNIT_HP_STEPS);
                const int cGrid = pawnTravelGrid(cp);
                const bool cargoAsCapper = hasNestedCapper(hasNestedCapper, cKi, 0);
                const bool newlyLoaded = fc.trLoadingPassGen[static_cast<std::size_t>(cKi)] == trGen;
                MilliFunds bestVal = 0;
                int bestSailCost = UNIFIED_UNREACHABLE_COST;
                TilePoint bestDropTile = INVALID_TILE;
                fc.trBestProps.clear();
                fc.trBestGuarded.clear();
                for (const auto & drop : info.drops)
                {
                    if (drop.passengerGridId != cGrid || drop.forCapper != cargoAsCapper)
                        continue;
                    if (trDestIdx >= drop.trDistToDrop.size() ||
                        drop.trDistToDrop[trDestIdx] >= std::numeric_limits<std::int32_t>::max())
                        continue;
                    const int sailCost = drop.trDistToDrop[trDestIdx];
                    const int spentDelay = trHasActorDest ? 0 : 1;
                    const int rawSailTurns = spentDelay + (sailCost == 0 ? 0 : (sailCost + info.trMove - 1) / info.trMove);
                    const int unloadTurn = std::max(1, rawSailTurns);
                    const bool canActSameTurn = m_local.transporterRefresh && !(unloadTurn == 0 && (newlyLoaded || cp.cargoHasMoved));
                    const int actTurn = unloadTurn + (canActSameTurn ? 0 : 1);
                    fc.trCandProps.clear();
                    fc.trCandGuarded.clear();
                    const MilliFunds val = (unloadTurn == 1)
                        ? evaluateUnloadAfterE0Combo(
                              cKi, drop.unloadTile, drop.dropTile, drop, actTurn,
                              claimedProps, &fc.trCandProps, claimedGuarded, &fc.trCandGuarded, false, false)
                        : dropValueFor(
                              cKi, drop, actTurn, cHp,
                              claimedProps, &fc.trCandProps, claimedGuarded, &fc.trCandGuarded, false);
                    if (val > bestVal || (val == bestVal && bestVal > 0 && sailCost < bestSailCost))
                    {
                        bestVal = val;
                        bestSailCost = sailCost;
                        bestDropTile = drop.dropTile;
                        fc.trBestProps.swap(fc.trCandProps);
                        fc.trBestGuarded.swap(fc.trCandGuarded);
                    }
                }
                if (bestVal > 0)
                {
                    RelativeStockDetail::checkedAdd(total, bestVal);
                    for (const int pi : fc.trBestProps)
                        claimedProps[static_cast<std::size_t>(pi)] = 1;
                    for (const int gpi : fc.trBestGuarded)
                        claimedGuarded[static_cast<std::size_t>(gpi)] = 1;
                    if (bestVal > bestCargoWinVal ||
                        (bestVal == bestCargoWinVal && bestSailCost < bestCargoWinSail))
                    {
                        bestCargoWinVal = bestVal;
                        bestCargoWinSail = bestSailCost;
                        bestCargoWinTile = bestDropTile;
                    }
                }
            });
            if (hasAboardCargo || skipSection3ForNoopUnload)
            {
                if (hasAboardCargo && bestCargoWinTile != INVALID_TILE)
                {
                    fc.trWinTargetGen[trU] = trGen;
                    fc.trWinTarget[trU] = bestCargoWinTile;
                    fc.trWinTargetLoaded[trU] = 1;
                }
                continue;
            }

            // 3. Empty transport staging: match best compatible live or virtual factory passenger.
            MilliFunds bestStageVal = 0;
            int bestStageTLoad = UNIFIED_UNREACHABLE_COST;
            int bestStageSail = UNIFIED_UNREACHABLE_COST;
            int bestStageTrCost = UNIFIED_UNREACHABLE_COST;
            int bestPassengerKi = NO_UNIT;
            TilePoint bestVirtualSite = INVALID_TILE;
            TilePoint bestStageEmbarkTile = INVALID_TILE;
            fc.trBestProps.clear();
            fc.trBestGuarded.clear();
            capperDropMemo.clear();
            const auto betterStageTie = [&](int candTLoad, int candSail, int candTrCost) -> bool {
                if (candTLoad != bestStageTLoad) return candTLoad < bestStageTLoad;
                if (candSail != bestStageSail) return candSail < bestStageSail;
                return candTrCost < bestStageTrCost;
            };
            for (const int pKi : trPawn.compatiblePassengerKis)
            {
                const std::size_t pU = static_cast<std::size_t>(pKi);
                if (fc.trUsedWaitGen[pU] == trGen || fc.trLoadingPassGen[pU] == trGen)
                    continue;
                if (fc.trActorAliveGen[pU] == trGen && fc.trActorAliveVal[pU] == 0)
                    continue;
                const auto & pp = m_local.units[pU];
                if (!pp.present || pp.carrying)
                    continue;
                const double pHp = friendlyHpAfterReply(pKi);
                if (pHp <= 0.0)
                    continue;
                const bool stageAsCapper = hasNestedCapper(hasNestedCapper, pKi, 0);
                const bool stageAsCombat = !stageAsCapper && hasNestedCombat(hasNestedCombat, pKi, 0);
                if (!stageAsCapper && !stageAsCombat)
                    continue;
                const TilePoint pDest = fc.trActorDestGen[pU] == trGen ? fc.trActorDestVal[pU] : pp.tile;
                if (pDest.x < 0 || pDest.x >= m_local.width || pDest.y < 0 || pDest.y >= m_local.height)
                    continue;
                const int capWaitTurns = fc.trCapturingGen[pU] == trGen ? (fc.trCapturingRemTurns[pU] + 1) : 0;
                const int pGrid = pawnTravelGrid(pp);
                const int pMove = std::max(1, pp.movement);
                const std::size_t pDestIdx = cellIdxOf(pDest);
                const bool isNestedPass = pp.transportCapacity && pp.loadingPlace > 0;
                const MilliFunds innerStandalone = isNestedPass ? standaloneTransportValue(pKi) : 0;
                // Deduplicate embark choices by bestDropIdx keeping min (actTurn, tLoad, sailCost, trCost).
                fc.trMinActByDrop.assign(info.drops.size(), UNIFIED_UNREACHABLE_COST);
                fc.trBestEmbIdxByDrop.assign(info.drops.size(), -1);
                fc.trMinTLoadByDrop.assign(info.drops.size(), UNIFIED_UNREACHABLE_COST);
                fc.trMinEmbSailByDrop.assign(info.drops.size(), UNIFIED_UNREACHABLE_COST);
                fc.trMinTrCostByDrop.assign(info.drops.size(), UNIFIED_UNREACHABLE_COST);
                for (std::size_t eIdx = 0; eIdx < info.embarks.size(); ++eIdx)
                {
                    const auto & emb = info.embarks[eIdx];
                    if (emb.passengerGridId != pGrid || emb.bestDropIdx < 0 ||
                        static_cast<std::size_t>(emb.bestDropIdx) >= info.drops.size())
                        continue;
                    const std::size_t dIdx = static_cast<std::size_t>(emb.bestDropIdx);
                    if (info.drops[dIdx].forCapper != stageAsCapper)
                        continue;
                    if (trDestIdx >= emb.trDistToEmbark.size() || pDestIdx >= emb.pDistToEmbark.size() ||
                        emb.trDistToEmbark[trDestIdx] >= std::numeric_limits<std::int32_t>::max() ||
                        emb.pDistToEmbark[pDestIdx] >= std::numeric_limits<std::int32_t>::max())
                        continue;
                    const int trCost = emb.trDistToEmbark[trDestIdx];
                    const int pCost = emb.pDistToEmbark[pDestIdx];
                    // Docked transport sails on Turn 1 when passenger boards; passenger sitting on embark stalls until Turn 2.
                    const int trSailReadyT = trCost == 0 ? 1 : (((trCost + info.trMove - 1) / info.trMove) + 1);
                    const int pBoardT = capWaitTurns + (pCost == 0 ? (trCost > 0 ? 2 : 1) : ((pCost + pMove - 1) / pMove));
                    const int tLoad = std::max(trSailReadyT, pBoardT);
                    const int sailTurns = std::max(1, (emb.sailCostToBestDrop + info.trMove - 1) / info.trMove);
                    const int actTurn = tLoad + sailTurns + (m_local.transporterRefresh ? 0 : 1);
                    if (actTurn < H &&
                        (actTurn < fc.trMinActByDrop[dIdx] ||
                         (actTurn == fc.trMinActByDrop[dIdx] &&
                          (tLoad < fc.trMinTLoadByDrop[dIdx] ||
                           (tLoad == fc.trMinTLoadByDrop[dIdx] &&
                            (emb.sailCostToBestDrop < fc.trMinEmbSailByDrop[dIdx] ||
                             (emb.sailCostToBestDrop == fc.trMinEmbSailByDrop[dIdx] &&
                              trCost < fc.trMinTrCostByDrop[dIdx])))))))
                    {
                        fc.trMinActByDrop[dIdx] = actTurn;
                        fc.trMinTLoadByDrop[dIdx] = tLoad;
                        fc.trMinEmbSailByDrop[dIdx] = emb.sailCostToBestDrop;
                        fc.trMinTrCostByDrop[dIdx] = trCost;
                        fc.trBestEmbIdxByDrop[dIdx] = static_cast<int>(eIdx);
                    }
                }
                const bool canMemoCapper = pp.capper && !isNestedPass;
                const int pCapTurns = canMemoCapper ? capTurnsForUnitAtHp(pKi, pHp) : 0;
                for (std::size_t dIdx = 0; dIdx < info.drops.size(); ++dIdx)
                {
                    const int actTurn = fc.trMinActByDrop[dIdx];
                    const int embIdx = fc.trBestEmbIdxByDrop[dIdx];
                    if (actTurn >= H || embIdx < 0)
                        continue;
                    const int embTLoad = fc.trMinTLoadByDrop[dIdx];
                    const int embSail = fc.trMinEmbSailByDrop[dIdx];
                    const int embTrCost = fc.trMinTrCostByDrop[dIdx];
                    const TilePoint embTile = info.embarks[static_cast<std::size_t>(embIdx)].embarkTile;
                    const MilliFunds evacVal = evacuationSavedFor(
                        pKi, pHp, pGrid, pDest, info.drops[dIdx].unloadTile, embTLoad, false);
                    if (canMemoCapper && info.drops[dIdx].forCapper)
                    {
                        const CapperDropMemoEntry * hit = nullptr;
                        for (const auto & entry : capperDropMemo)
                        {
                            if (entry.dIdx == dIdx && entry.pGrid == pGrid &&
                                entry.pMove == pMove && entry.capTurns == pCapTurns &&
                                entry.actTurn == actTurn)
                            {
                                hit = &entry;
                                break;
                            }
                        }
                        if (hit != nullptr)
                        {
                            const MilliFunds val = hit->val + evacVal;
                            if (val > innerStandalone &&
                                (val > bestStageVal ||
                                 (val == bestStageVal && bestStageVal > 0 &&
                                  betterStageTie(embTLoad, embSail, embTrCost))))
                            {
                                bestStageVal = val;
                                bestStageTLoad = embTLoad;
                                bestStageSail = embSail;
                                bestStageTrCost = embTrCost;
                                bestPassengerKi = pKi;
                                bestVirtualSite = INVALID_TILE;
                                bestStageEmbarkTile = embTile;
                                fc.trBestProps = hit->props;
                                fc.trBestGuarded.clear();
                            }
                            continue;
                        }
                        fc.trCandProps.clear();
                        fc.trCandGuarded.clear();
                        const MilliFunds baseVal = dropValueFor(
                            pKi, info.drops[dIdx], actTurn, pHp, claimedProps, &fc.trCandProps,
                            claimedGuarded, &fc.trCandGuarded, false);
                        capperDropMemo.push_back({dIdx, pGrid, pMove, pCapTurns, actTurn, baseVal, fc.trCandProps});
                        const MilliFunds val = baseVal + evacVal;
                        if (val > innerStandalone &&
                            (val > bestStageVal ||
                             (val == bestStageVal && bestStageVal > 0 &&
                              betterStageTie(embTLoad, embSail, embTrCost))))
                        {
                            bestStageVal = val;
                            bestStageTLoad = embTLoad;
                            bestStageSail = embSail;
                            bestStageTrCost = embTrCost;
                            bestPassengerKi = pKi;
                            bestVirtualSite = INVALID_TILE;
                            bestStageEmbarkTile = embTile;
                            fc.trBestProps.swap(fc.trCandProps);
                            fc.trBestGuarded.swap(fc.trCandGuarded);
                        }
                    }
                    else
                    {
                        fc.trCandProps.clear();
                        fc.trCandGuarded.clear();
                        const MilliFunds baseVal = dropValueFor(
                            pKi, info.drops[dIdx], actTurn, pHp, claimedProps, &fc.trCandProps,
                            claimedGuarded, &fc.trCandGuarded, false);
                        const MilliFunds val = baseVal + evacVal;
                        if (val > innerStandalone &&
                            (val > bestStageVal ||
                             (val == bestStageVal && bestStageVal > 0 &&
                              betterStageTie(embTLoad, embSail, embTrCost))))
                        {
                            bestStageVal = val;
                            bestStageTLoad = embTLoad;
                            bestStageSail = embSail;
                            bestStageTrCost = embTrCost;
                            bestPassengerKi = pKi;
                            bestVirtualSite = INVALID_TILE;
                            bestStageEmbarkTile = embTile;
                            fc.trBestProps.swap(fc.trCandProps);
                            fc.trBestGuarded.swap(fc.trCandGuarded);
                        }
                    }
                }
            }
            for (const auto & vp : info.virtualPassengers)
            {
                const std::size_t sIdx = cellIdxOf(vp.siteTile);
                if (fc.trUsedVirtualSiteGen[sIdx] == trGen || fc.trFriendlyFinalGen[sIdx] == trGen)
                    continue;
                fc.trMinActByDrop.assign(info.drops.size(), UNIFIED_UNREACHABLE_COST);
                fc.trBestEmbIdxByDrop.assign(info.drops.size(), -1);
                fc.trMinTLoadByDrop.assign(info.drops.size(), UNIFIED_UNREACHABLE_COST);
                fc.trMinEmbSailByDrop.assign(info.drops.size(), UNIFIED_UNREACHABLE_COST);
                fc.trMinTrCostByDrop.assign(info.drops.size(), UNIFIED_UNREACHABLE_COST);
                for (std::size_t eIdx = 0; eIdx < info.embarks.size(); ++eIdx)
                {
                    const auto & emb = info.embarks[eIdx];
                    if (emb.passengerGridId != vp.gridId || emb.bestDropIdx < 0 ||
                        static_cast<std::size_t>(emb.bestDropIdx) >= info.drops.size())
                        continue;
                    const std::size_t dIdx = static_cast<std::size_t>(emb.bestDropIdx);
                    if (info.drops[dIdx].forCapper != vp.isCapper)
                        continue;
                    if (trDestIdx >= emb.trDistToEmbark.size() || sIdx >= emb.pDistToEmbark.size() ||
                        emb.trDistToEmbark[trDestIdx] >= std::numeric_limits<std::int32_t>::max() ||
                        emb.pDistToEmbark[sIdx] >= std::numeric_limits<std::int32_t>::max())
                        continue;
                    const int trCost = emb.trDistToEmbark[trDestIdx];
                    const int pCost = emb.pDistToEmbark[sIdx];
                    const int trMeetT = trCost == 0 ? 0 : (trCost + info.trMove - 1) / info.trMove;
                    const int pMeetT = 1 + (pCost <= vp.movement ? 0 : (pCost - 1) / vp.movement);
                    const int tLoad = std::max(trMeetT == 0 ? 1 : trMeetT + 1, pMeetT);
                    const int sailTurns = std::max(1, (emb.sailCostToBestDrop + info.trMove - 1) / info.trMove);
                    const int actTurn = tLoad + sailTurns + (m_local.transporterRefresh ? 0 : 1);
                    if (actTurn < H &&
                        (actTurn < fc.trMinActByDrop[dIdx] ||
                         (actTurn == fc.trMinActByDrop[dIdx] &&
                          (tLoad < fc.trMinTLoadByDrop[dIdx] ||
                           (tLoad == fc.trMinTLoadByDrop[dIdx] &&
                            (emb.sailCostToBestDrop < fc.trMinEmbSailByDrop[dIdx] ||
                             (emb.sailCostToBestDrop == fc.trMinEmbSailByDrop[dIdx] &&
                              trCost < fc.trMinTrCostByDrop[dIdx])))))))
                    {
                        fc.trMinActByDrop[dIdx] = actTurn;
                        fc.trMinTLoadByDrop[dIdx] = tLoad;
                        fc.trMinEmbSailByDrop[dIdx] = emb.sailCostToBestDrop;
                        fc.trMinTrCostByDrop[dIdx] = trCost;
                        fc.trBestEmbIdxByDrop[dIdx] = static_cast<int>(eIdx);
                    }
                }
                for (std::size_t dIdx = 0; dIdx < info.drops.size(); ++dIdx)
                {
                    const int actTurn = fc.trMinActByDrop[dIdx];
                    const int embIdx = fc.trBestEmbIdxByDrop[dIdx];
                    if (actTurn >= H || embIdx < 0)
                        continue;
                    const int embTLoad = fc.trMinTLoadByDrop[dIdx];
                    const int embSail = fc.trMinEmbSailByDrop[dIdx];
                    const int embTrCost = fc.trMinTrCostByDrop[dIdx];
                    const TilePoint embTile = info.embarks[static_cast<std::size_t>(embIdx)].embarkTile;
                    fc.trCandProps.clear();
                    fc.trCandGuarded.clear();
                    const MilliFunds val = virtualDropValueFor(
                        vp, info.drops[dIdx], actTurn, claimedProps, &fc.trCandProps,
                        claimedGuarded, &fc.trCandGuarded, false);
                    if (val > bestStageVal ||
                        (val == bestStageVal && bestStageVal > 0 && bestPassengerKi == NO_UNIT &&
                         betterStageTie(embTLoad, embSail, embTrCost)))
                    {
                        bestStageVal = val;
                        bestStageTLoad = embTLoad;
                        bestStageSail = embSail;
                        bestStageTrCost = embTrCost;
                        bestPassengerKi = NO_UNIT;
                        bestVirtualSite = vp.siteTile;
                        bestStageEmbarkTile = embTile;
                        fc.trBestProps.swap(fc.trCandProps);
                        fc.trBestGuarded.swap(fc.trCandGuarded);
                    }
                }
            }
            if (bestStageVal > 0)
            {
                if (bestPassengerKi != NO_UNIT)
                {
                    fc.trUsedWaitGen[static_cast<std::size_t>(bestPassengerKi)] = trGen;
                    if (m_local.units[static_cast<std::size_t>(bestPassengerKi)].transportCapacity)
                        fc.trClaimedNestedGen[static_cast<std::size_t>(bestPassengerKi)] = trGen;
                }
                else if (bestVirtualSite != INVALID_TILE)
                {
                    fc.trUsedVirtualSiteGen[cellIdxOf(bestVirtualSite)] = trGen;
                }
                if (bestStageEmbarkTile != INVALID_TILE)
                {
                    fc.trWinTargetGen[trU] = trGen;
                    fc.trWinTarget[trU] = bestStageEmbarkTile;
                    fc.trWinTargetLoaded[trU] = 0;
                }
                RelativeStockDetail::checkedAdd(total, bestStageVal);
                for (const int pi : fc.trBestProps)
                    claimedProps[static_cast<std::size_t>(pi)] = 1;
                for (const int gpi : fc.trBestGuarded)
                    claimedGuarded[static_cast<std::size_t>(gpi)] = 1;
            }
        }
        fc.trLastKey.swap(fc.trCurKey);
        fc.trLastVal = total;
        fc.trLastWinGen = trGen;
        fc.hasTrLast = true;
        return total;
    }

    MilliFunds UnifiedTeamEvaluator::computeStealthRevealValue(
        const ReplyPassEvaluation & eval,
        std::span<const int> vacateKills,
        std::span<const int> deterredShooters) const
    {
        if (m_local.rememberedStealthEnemies.empty())
            return 0;

        struct StealthSpotter
        {
            int ki{NO_UNIT};
            TilePoint dest{INVALID_TILE};
        };
        struct StealthStandbyKiller
        {
            int ki{NO_UNIT};
            TilePoint origin{INVALID_TILE};
            double hp{0.0};
            int move{0};
            int minR{1};
            int maxR{1};
            MilliFunds cost{0};
            MilliFunds curActionNet{0};
        };

        std::vector<StealthSpotter> spotters;
        std::vector<StealthStandbyKiller> killers;
        spotters.reserve(eval.actors.size());
        killers.reserve(eval.actors.size());

        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            if (ki < 0 || static_cast<std::size_t>(ki) >= m_local.units.size())
                continue;
            if (std::ranges::find(vacateKills, ki) != vacateKills.end())
                continue;
            double detHp = 0.0;
            const bool restored = isOnlyHitByDeterred(eval, ki, deterredShooters, detHp);
            if (!restored && actor.stepsAfterReply <= 0)
                continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            if (isTransportLoadBundle(cand.source.bundle))
                continue;
            const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
            double hpAfter = restored ? detHp : static_cast<double>(actor.stepsAfterReply);
            if (!restored)
            {
                if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                    hpAfter = it->second;
            }
            hpAfter = std::max(0.0, hpAfter);
            if (hpAfter <= 0.0)
                continue;
            spotters.push_back({ki, cand.destination});

            const auto * comp = singleComponentOf(cand.source.bundle);
            const bool canPivotToStealth = !cand.capture.has_value() &&
                (comp == nullptr || comp->kind != ComponentKind::Service);
            if (canPivotToStealth && pawn.hasNativeWeapon && pawn.tile != INVALID_TILE)
            {
                MilliFunds curActionNet = 0;
                if (comp != nullptr && comp->kind == ComponentKind::Fire &&
                    actor.ownShot.target != NO_UNIT && !isTerrainTargetId(actor.ownShot.target))
                {
                    MilliFunds shotGain = actor.ownShot.targetCapital;
                    if (actor.ownShot.targetAfter <= 0.0 &&
                        actor.ownShot.target >= 0 && actor.ownShot.target < static_cast<int>(m_local.units.size()))
                    {
                        const MilliFunds cargo = m_local.units[static_cast<std::size_t>(actor.ownShot.target)].loadedCargoCost;
                        if (cargo > 0)
                            RelativeStockDetail::checkedAdd(shotGain, cargo);
                    }
                    curActionNet = std::max<MilliFunds>(0, shotGain - actor.ownShot.counterCapital);
                }
                const auto [minR, maxR] = unitAttackRange(ki);
                const bool canMoveFire = unitCanMoveAndFire(ki);
                killers.push_back(StealthStandbyKiller{
                    .ki = ki,
                    .origin = pawn.tile,
                    .hp = hpAfter,
                    .move = canMoveFire ? std::max(0, pawn.movement) : 0,
                    .minR = minR,
                    .maxR = maxR,
                    .cost = pawn.replacementCost,
                    .curActionNet = curActionNet,
                });
            }
        }
        if (spotters.empty() || killers.empty())
            return 0;

        MilliFunds totalStealthVal = 0;
        std::vector<TilePoint> uniqueBelief;
        for (const auto & rs : m_local.rememberedStealthEnemies)
        {
            if (rs.beliefTiles.empty() || rs.replacementCost <= 0 || rs.lastSeenHp <= 0.0)
                continue;

            uniqueBelief.clear();
            uniqueBelief.reserve(rs.beliefTiles.size());
            for (const TilePoint bt : rs.beliefTiles)
            {
                if (bt != INVALID_TILE)
                    uniqueBelief.push_back(bt);
            }
            if (uniqueBelief.empty())
                continue;
            std::ranges::sort(uniqueBelief, [](TilePoint a, TilePoint b) {
                return std::pair{a.y, a.x} < std::pair{b.y, b.x};
            });
            uniqueBelief.erase(std::unique(uniqueBelief.begin(), uniqueBelief.end()), uniqueBelief.end());

            MilliFunds sumTileNet = 0;
            for (const TilePoint bt : uniqueBelief)
            {
                bool anySpotterCovers = false;
                int singleSpotterKi = NO_UNIT;
                int spotterCount = 0;
                for (const auto & sp : spotters)
                {
                    if (manhattanDistance(sp.dest, bt) <= 1)
                    {
                        anySpotterCovers = true;
                        singleSpotterKi = sp.ki;
                        ++spotterCount;
                        if (spotterCount >= 2)
                            break;
                    }
                }
                if (!anySpotterCovers)
                    continue;

                // Evaluate best 1- or 2-killer marginal pivot gain on bt from killers distinct from a sole spotter.
                MilliFunds bestNetAtTile = 0;
                std::size_t bestFirstIdx = killers.size();
                double bestFirstAfterHp = rs.lastSeenHp;
                for (std::size_t kiIdx = 0; kiIdx < killers.size(); ++kiIdx)
                {
                    const auto & k = killers[kiIdx];
                    if (spotterCount == 1 && k.ki == singleSpotterKi)
                        continue;
                    if (static_cast<std::size_t>(k.ki) >= rs.friendlyBaseDamage.size())
                        continue;
                    const double baseDmg = rs.friendlyBaseDamage[static_cast<std::size_t>(k.ki)];
                    if (baseDmg <= 0.0)
                        continue;
                    if (!canUnitReachAttack(k.ki, k.origin, bt, k.move, k.minR, k.maxR))
                        continue;
                    const double rawHit = terrainReducedDamage(
                        TerrainDefenseRule{}, baseDmg, k.hp, ceilHpSteps(rs.lastSeenHp));
                    const double hit = engineShotDamage(rawHit);
                    if (hit <= 0.0)
                        continue;
                    const double sAfter = engineHpAfterReply(rs.lastSeenHp, hit);
                    const MilliFunds enemyLoss = combatCapitalLoss(rs.replacementCost, rs.lastSeenHp, sAfter);
                    MilliFunds ourCounterLoss = 0;
                    const int kFireDist = (k.minR == 1 && k.maxR == 1)
                        ? 1
                        : std::clamp(manhattanDistance(k.origin, bt), k.minR, k.maxR);
                    if (kFireDist == 1 && sAfter > 0.0 &&
                        static_cast<std::size_t>(k.ki) < rs.counterBaseDamage.size() &&
                        rs.counterBaseDamage[static_cast<std::size_t>(k.ki)] > 0.0)
                    {
                        const double rawC = terrainReducedDamage(
                            TerrainDefenseRule{}, rs.counterBaseDamage[static_cast<std::size_t>(k.ki)],
                            sAfter, ceilHpSteps(k.hp));
                        const double cHit = engineShotDamage(rawC);
                        const double kAfter = engineHpAfterReply(k.hp, cHit);
                        ourCounterLoss = combatCapitalLoss(k.cost, k.hp, kAfter);
                    }
                    const MilliFunds net = std::max<MilliFunds>(0, (enemyLoss - ourCounterLoss) - k.curActionNet);
                    if (net > bestNetAtTile)
                    {
                        bestNetAtTile = net;
                        bestFirstIdx = kiIdx;
                        bestFirstAfterHp = sAfter;
                    }
                }
                if (bestFirstIdx < killers.size() && bestFirstAfterHp > 0.0)
                {
                    MilliFunds bestFollowup = 0;
                    for (std::size_t k2Idx = 0; k2Idx < killers.size(); ++k2Idx)
                    {
                        if (k2Idx == bestFirstIdx)
                            continue;
                        const auto & k2 = killers[k2Idx];
                        if (spotterCount == 1 && k2.ki == singleSpotterKi)
                            continue;
                        if (static_cast<std::size_t>(k2.ki) >= rs.friendlyBaseDamage.size())
                            continue;
                        const double baseDmg = rs.friendlyBaseDamage[static_cast<std::size_t>(k2.ki)];
                        if (baseDmg <= 0.0)
                            continue;
                        if (!canUnitReachAttack(k2.ki, k2.origin, bt, k2.move, k2.minR, k2.maxR))
                            continue;
                        const double rawHit = terrainReducedDamage(
                            TerrainDefenseRule{}, baseDmg, k2.hp, ceilHpSteps(bestFirstAfterHp));
                        const double hit = engineShotDamage(rawHit);
                        if (hit <= 0.0)
                            continue;
                        const double sAfter2 = engineHpAfterReply(bestFirstAfterHp, hit);
                        const MilliFunds eLoss2 = combatCapitalLoss(rs.replacementCost, bestFirstAfterHp, sAfter2);
                        MilliFunds cLoss2 = 0;
                        const int k2FireDist = (k2.minR == 1 && k2.maxR == 1)
                            ? 1
                            : std::clamp(manhattanDistance(k2.origin, bt), k2.minR, k2.maxR);
                        if (k2FireDist == 1 && sAfter2 > 0.0 &&
                            static_cast<std::size_t>(k2.ki) < rs.counterBaseDamage.size() &&
                            rs.counterBaseDamage[static_cast<std::size_t>(k2.ki)] > 0.0)
                        {
                            const double rawC = terrainReducedDamage(
                                TerrainDefenseRule{}, rs.counterBaseDamage[static_cast<std::size_t>(k2.ki)],
                                sAfter2, ceilHpSteps(k2.hp));
                            const double cHit = engineShotDamage(rawC);
                            const double k2After = engineHpAfterReply(k2.hp, cHit);
                            cLoss2 = combatCapitalLoss(k2.cost, k2.hp, k2After);
                        }
                        const MilliFunds followNet = std::max<MilliFunds>(0, (eLoss2 - cLoss2) - k2.curActionNet);
                        bestFollowup = std::max(bestFollowup, followNet);
                    }
                    bestNetAtTile += bestFollowup;
                }
                if (bestNetAtTile > 0)
                    sumTileNet += bestNetAtTile;
            }
            const MilliFunds expectedStealthVal = sumTileNet / static_cast<MilliFunds>(uniqueBelief.size());
            if (expectedStealthVal > 0)
                RelativeStockDetail::checkedAdd(totalStealthVal, expectedStealthVal);
        }
        return totalStealthVal;
    }

    MilliFunds UnifiedTeamEvaluator::computeRememberedStealthRisk(
        const ReplyPassEvaluation & eval,
        std::span<const int> vacateKills,
        std::span<const int> deterredShooters) const
    {
        if (m_local.rememberedStealthEnemies.empty())
            return 0;

        struct SurvivingFriendly
        {
            int ki{NO_UNIT};
            TilePoint origin{INVALID_TILE};
            TilePoint dest{INVALID_TILE};
            double hp{0.0};
            int move{0};
            int minR{1};
            int maxR{1};
            MilliFunds cost{0};
            MilliFunds cargoCost{0};
            qint32 unitType{0};
            bool canPivotToKill{false};
        };

        std::vector<SurvivingFriendly> friendlies;
        friendlies.reserve(eval.actors.size());
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            if (ki < 0 || static_cast<std::size_t>(ki) >= m_local.units.size())
                continue;
            if (std::ranges::find(vacateKills, ki) != vacateKills.end())
                continue;
            double detHp = 0.0;
            const bool restored = isOnlyHitByDeterred(eval, ki, deterredShooters, detHp);
            if (!restored && actor.stepsAfterReply <= 0)
                continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            if (isTransportLoadBundle(cand.source.bundle))
                continue;
            const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
            double hpAfter = restored ? detHp : static_cast<double>(actor.stepsAfterReply);
            if (!restored)
            {
                if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                    hpAfter = it->second;
            }
            hpAfter = std::max(0.0, hpAfter);
            if (hpAfter <= 0.0)
                continue;
            const auto [minR, maxR] = unitAttackRange(ki);
            const auto * comp = singleComponentOf(cand.source.bundle);
            const bool canPivot = !cand.capture.has_value() && pawn.hasNativeWeapon &&
                pawn.tile != INVALID_TILE && (comp == nullptr || comp->kind != ComponentKind::Service);
            const bool canMoveFire = unitCanMoveAndFire(ki);
            friendlies.push_back(SurvivingFriendly{
                .ki = ki,
                .origin = pawn.tile,
                .dest = cand.destination,
                .hp = hpAfter,
                .move = canMoveFire ? std::max(0, pawn.movement) : 0,
                .minR = minR,
                .maxR = maxR,
                .cost = pawn.replacementCost,
                .cargoCost = pawn.loadedCargoCost,
                .unitType = pawn.unitType,
                .canPivotToKill = canPivot,
            });
        }
        if (friendlies.empty())
            return 0;

        MilliFunds totalRisk = 0;
        std::vector<TilePoint> uniqueBelief;
        for (const auto & rs : m_local.rememberedStealthEnemies)
        {
            if (rs.beliefTiles.empty() || rs.lastSeenHp <= 0.0 || rs.counterBaseDamage.empty())
                continue;

            uniqueBelief.clear();
            uniqueBelief.reserve(rs.beliefTiles.size());
            for (const TilePoint bt : rs.beliefTiles)
            {
                if (bt != INVALID_TILE)
                    uniqueBelief.push_back(bt);
            }
            if (uniqueBelief.empty())
                continue;
            std::ranges::sort(uniqueBelief, [](TilePoint a, TilePoint b) {
                return std::pair{a.y, a.x} < std::pair{b.y, b.x};
            });
            uniqueBelief.erase(std::unique(uniqueBelief.begin(), uniqueBelief.end()), uniqueBelief.end());

            const int strikeReach = std::max(0, rs.movement) + 1;
            MilliFunds sumTileRisk = 0;
            for (const TilePoint bt : uniqueBelief)
            {
                // Skip belief tiles that our plan reveals and kills in F0.
                int singleSpotterKi = NO_UNIT;
                int spotterCount = 0;
                for (const auto & f : friendlies)
                {
                    if (manhattanDistance(f.dest, bt) <= 1)
                    {
                        singleSpotterKi = f.ki;
                        ++spotterCount;
                        if (spotterCount >= 2)
                            break;
                    }
                }
                if (spotterCount > 0)
                {
                    double remStealthHp = rs.lastSeenHp;
                    int killedByCount = 0;
                    for (const auto & f : friendlies)
                    {
                        if (!f.canPivotToKill || (spotterCount == 1 && f.ki == singleSpotterKi))
                            continue;
                        if (static_cast<std::size_t>(f.ki) >= rs.friendlyBaseDamage.size())
                            continue;
                        const double fBase = rs.friendlyBaseDamage[static_cast<std::size_t>(f.ki)];
                        if (fBase <= 0.0 || !canUnitReachAttack(f.ki, f.origin, bt, f.move, f.minR, f.maxR))
                            continue;
                        const double hit = engineShotDamage(terrainReducedDamage(
                            TerrainDefenseRule{}, fBase, f.hp, ceilHpSteps(remStealthHp)));
                        if (hit <= 0.0)
                            continue;
                        remStealthHp = engineHpAfterReply(remStealthHp, hit);
                        ++killedByCount;
                        if (remStealthHp <= 0.0 || killedByCount >= 2)
                            break;
                    }
                    if (remStealthHp <= 0.0)
                        continue;
                }

                // Single-attack E0 minimax max over all surviving friendly targets (including unarmed transports and indirects).
                MilliFunds bestRiskAtBt = 0;
                for (const auto & f : friendlies)
                {
                    if (static_cast<std::size_t>(f.ki) >= rs.counterBaseDamage.size())
                        continue;
                    const double rsBase = rs.counterBaseDamage[static_cast<std::size_t>(f.ki)];
                    if (rsBase <= 0.0)
                        continue;
                    const bool inE0StrikeRange = manhattanDistance(bt, f.dest) <= strikeReach;
                    const bool pathTrapped = f.dest != f.origin && f.unitType == rs.unitType && bt != f.origin &&
                        (f.dest == bt ||
                         manhattanDistance(f.origin, bt) + manhattanDistance(bt, f.dest) == manhattanDistance(f.origin, f.dest));
                    if (!inE0StrikeRange && !pathTrapped)
                        continue;
                    const TilePoint hitTile = inE0StrikeRange ? f.dest : bt;
                    const TerrainDefenseRule fDef = m_local.defense
                        ? m_local.defense(f.ki, hitTile) : TerrainDefenseRule{};
                    const double rawHit = terrainReducedDamage(
                        fDef, rsBase, rs.lastSeenHp, ceilHpSteps(f.hp));
                    const double hit = engineShotDamage(rawHit);
                    if (hit <= 0.0)
                        continue;
                    const double fAfter = engineHpAfterReply(f.hp, hit);
                    MilliFunds fLoss = combatCapitalLoss(f.cost, f.hp, fAfter);
                    if (fAfter <= 0.0 && f.cargoCost > 0)
                        RelativeStockDetail::checkedAdd(fLoss, f.cargoCost);
                    MilliFunds ctrLoss = 0;
                    if (f.minR <= 1 && fAfter > 0.0 &&
                        static_cast<std::size_t>(f.ki) < rs.friendlyBaseDamage.size() &&
                        rs.friendlyBaseDamage[static_cast<std::size_t>(f.ki)] > 0.0)
                    {
                        const double rawC = sameActionCounterDamage(
                            TerrainDefenseRule{}, rs.friendlyBaseDamage[static_cast<std::size_t>(f.ki)],
                            f.hp, rawHit, ceilHpSteps(rs.lastSeenHp));
                        ctrLoss = combatCapitalLoss(
                            rs.replacementCost, rs.lastSeenHp,
                            engineHpAfterReply(rs.lastSeenHp, engineShotDamage(rawC)));
                    }
                    const MilliFunds netRisk = std::max<MilliFunds>(0, fLoss - ctrLoss);
                    if (netRisk > bestRiskAtBt)
                        bestRiskAtBt = netRisk;
                }
                if (bestRiskAtBt > 0)
                    RelativeStockDetail::checkedAdd(sumTileRisk, bestRiskAtBt);
            }
            const MilliFunds expectedRisk = sumTileRisk / static_cast<MilliFunds>(uniqueBelief.size());
            if (expectedRisk > 0)
                RelativeStockDetail::checkedAdd(totalRisk, expectedRisk);
        }
        return totalRisk;
    }

    UnifiedTeamEvaluator::~UnifiedTeamEvaluator()
    {
        if (!m_profileEnabled || m_evals <= 0)
            return;
        if (std::FILE * fp = std::fopen(m_profilePath, "a"))
        {
            const auto ms = [](std::int64_t ns) { return static_cast<double>(ns) / 1e6; };
            std::fprintf(fp,
                "evals=%d scored=%lld reused=%lld pruned=%d reply=%.1f hq=%.1f real=%.1f vac=%.1f f1=%.1f stock=%.1f fwd=%.1f den=%.1f own=%.1f trap=%.1f fac=%.1f rep=%.1f tr=%.1f geo=%.1f ctor=%.1f\n",
                m_evals, static_cast<long long>(m_profScored), static_cast<long long>(m_profReused), m_pruned,
                ms(m_profReplyNs), ms(m_profHqNs), ms(m_profRealizedNs), ms(m_profVacateNs),
                ms(m_profF1Ns), ms(m_profStockNs), ms(m_profFwdCovNs), ms(m_profDenialNs),
                ms(m_profOwnRiskNs), ms(m_profTrapNs), ms(m_profFactoryNs), ms(m_profRepairBrkNs),
                ms(m_profTransportNs), ms(m_profGeoNs), ms(m_profCtorNs));
            std::fclose(fp);
        }
    }

} // namespace Coordinator
