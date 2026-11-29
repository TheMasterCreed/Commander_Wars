#include "ai/coordinator/unifiedteamvalue.h"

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

        // Exact fractional max-weight bipartite flow (order-independent and strictly monotonic in edge weights).
        BipartiteFlowResult solveMaxWeightBipartiteFlow(
            std::size_t leftCount, std::size_t rightCount, std::span<const BipartiteFlowArc> arcs)
        {
            BipartiteFlowResult result;
            result.rightUsedFlow.assign(rightCount, 0);
            if (leftCount == 0 || rightCount == 0 || arcs.empty())
                return result;

            struct ResidualEdge
            {
                int to{0};
                int rev{0};
                std::int64_t cap{0};
                std::int64_t cost{0};
            };
            const int source = 0;
            const int leftBase = 1;
            const int rightBase = leftBase + static_cast<int>(leftCount);
            const int sink = rightBase + static_cast<int>(rightCount);
            const int nodeCount = sink + 1;

            std::vector<std::vector<ResidualEdge>> adj(static_cast<std::size_t>(nodeCount));
            const auto addEdge = [&](int u, int v, std::int64_t cap, std::int64_t cost) -> std::size_t {
                const int revU = static_cast<int>(adj[static_cast<std::size_t>(v)].size());
                const int revV = static_cast<int>(adj[static_cast<std::size_t>(u)].size());
                adj[static_cast<std::size_t>(u)].push_back({v, revU, cap, cost});
                adj[static_cast<std::size_t>(v)].push_back({u, revV, 0, -cost});
                return static_cast<std::size_t>(revV);
            };

            for (std::size_t l = 0; l < leftCount; ++l)
                addEdge(source, leftBase + static_cast<int>(l), BIPARTITE_FLOW_SCALE, 0);

            struct TrackedArc
            {
                int u{0};
                std::size_t edgeIdx{0};
                std::int64_t initCap{0};
                MilliFunds unitProfitFull{0};
            };
            std::vector<TrackedArc> tracked;
            tracked.reserve(arcs.size());
            std::vector<std::int64_t> pot(static_cast<std::size_t>(nodeCount), 0);
            for (const BipartiteFlowArc & a : arcs)
            {
                if (a.left >= leftCount || a.right >= rightCount || a.cap <= 0 || a.unitProfitFull <= 0)
                    continue;
                const int u = leftBase + static_cast<int>(a.left);
                const int v = rightBase + static_cast<int>(a.right);
                const std::int64_t negCost = -a.unitProfitFull;
                const std::size_t eIdx = addEdge(u, v, a.cap, negCost);
                tracked.push_back({u, eIdx, a.cap, a.unitProfitFull});
                pot[static_cast<std::size_t>(v)] = std::min(pot[static_cast<std::size_t>(v)], negCost);
            }
            if (tracked.empty())
                return result;

            std::vector<std::size_t> sinkEdgeIdx(rightCount, 0);
            std::int64_t minRightPot = 0;
            for (std::size_t r = 0; r < rightCount; ++r)
            {
                const int v = rightBase + static_cast<int>(r);
                sinkEdgeIdx[r] = addEdge(v, sink, BIPARTITE_FLOW_SCALE, 0);
                minRightPot = std::min(minRightPot, pot[static_cast<std::size_t>(v)]);
            }
            pot[static_cast<std::size_t>(sink)] = minRightPot;

            std::vector<std::int64_t> dist(static_cast<std::size_t>(nodeCount));
            std::vector<int> parentNode(static_cast<std::size_t>(nodeCount));
            std::vector<int> parentEdge(static_cast<std::size_t>(nodeCount));
            std::vector<std::uint8_t> visited(static_cast<std::size_t>(nodeCount));

            while (true)
            {
                std::fill(dist.begin(), dist.end(), BIPARTITE_FLOW_INF);
                std::fill(visited.begin(), visited.end(), 0);
                dist[static_cast<std::size_t>(source)] = 0;
                for (int step = 0; step < nodeCount; ++step)
                {
                    int u = -1;
                    std::int64_t bestD = BIPARTITE_FLOW_INF;
                    for (int i = 0; i < nodeCount; ++i)
                    {
                        if (!visited[static_cast<std::size_t>(i)] && dist[static_cast<std::size_t>(i)] < bestD)
                        {
                            bestD = dist[static_cast<std::size_t>(i)];
                            u = i;
                        }
                    }
                    if (u < 0)
                        break;
                    visited[static_cast<std::size_t>(u)] = 1;
                    const auto & edges = adj[static_cast<std::size_t>(u)];
                    const std::int64_t potU = pot[static_cast<std::size_t>(u)];
                    for (int ei = 0; ei < static_cast<int>(edges.size()); ++ei)
                    {
                        const ResidualEdge & e = edges[static_cast<std::size_t>(ei)];
                        if (e.cap <= 0)
                            continue;
                        const std::int64_t nd = bestD + e.cost + potU - pot[static_cast<std::size_t>(e.to)];
                        if (nd < dist[static_cast<std::size_t>(e.to)])
                        {
                            dist[static_cast<std::size_t>(e.to)] = nd;
                            parentNode[static_cast<std::size_t>(e.to)] = u;
                            parentEdge[static_cast<std::size_t>(e.to)] = ei;
                        }
                    }
                }
                if (dist[static_cast<std::size_t>(sink)] >= BIPARTITE_FLOW_INF)
                    break;
                for (int i = 0; i < nodeCount; ++i)
                {
                    if (dist[static_cast<std::size_t>(i)] < BIPARTITE_FLOW_INF)
                        pot[static_cast<std::size_t>(i)] += dist[static_cast<std::size_t>(i)];
                }
                if (pot[static_cast<std::size_t>(sink)] >= 0)
                    break;
                std::int64_t push = BIPARTITE_FLOW_INF;
                for (int v = sink; v != source; v = parentNode[static_cast<std::size_t>(v)])
                {
                    const int u = parentNode[static_cast<std::size_t>(v)];
                    const int ei = parentEdge[static_cast<std::size_t>(v)];
                    push = std::min(push, adj[static_cast<std::size_t>(u)][static_cast<std::size_t>(ei)].cap);
                }
                if (push <= 0)
                    break;
                for (int v = sink; v != source; v = parentNode[static_cast<std::size_t>(v)])
                {
                    const int u = parentNode[static_cast<std::size_t>(v)];
                    const int ei = parentEdge[static_cast<std::size_t>(v)];
                    ResidualEdge & fwd = adj[static_cast<std::size_t>(u)][static_cast<std::size_t>(ei)];
                    fwd.cap -= push;
                    adj[static_cast<std::size_t>(v)][static_cast<std::size_t>(fwd.rev)].cap += push;
                }
            }

            MilliFunds totalProfit = 0;
            for (const TrackedArc & ta : tracked)
            {
                const std::int64_t used = ta.initCap - adj[static_cast<std::size_t>(ta.u)][ta.edgeIdx].cap;
                if (used <= 0)
                    continue;
                const MilliFunds edgeGain = static_cast<MilliFunds>(std::llround(
                    (static_cast<double>(used) * static_cast<double>(ta.unitProfitFull)) /
                    static_cast<double>(BIPARTITE_FLOW_SCALE)));
                RelativeStockDetail::checkedAdd(totalProfit, edgeGain);
            }
            for (std::size_t r = 0; r < rightCount; ++r)
            {
                const int v = rightBase + static_cast<int>(r);
                result.rightUsedFlow[r] = BIPARTITE_FLOW_SCALE - adj[static_cast<std::size_t>(v)][sinkEdgeIdx[r]].cap;
            }
            result.totalProfit = totalProfit;
            return result;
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

        struct OccReachCache
        {
            std::unordered_map<ReachCacheKey, ReachBitEntry, ReachCacheKeyHash> entries;
            std::vector<std::uint64_t> bitPool;

            void init()
            {
                entries.reserve(TEAM_REACH_INITIAL_BUCKETS);
            }

            void clear()
            {
                entries.clear();
                bitPool.clear();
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
    } // namespace

    struct UnifiedTeamEvaluator::FastCache
    {
        std::size_t bitWords{0};
        OccReachCache friendlyReach;
        OccReachCache enemyReach;
        std::vector<const std::vector<std::int32_t> *> flatTileDist;
        std::vector<const std::vector<std::int32_t> *> flatTileAdjDist;
        std::vector<const std::vector<std::int32_t> *> flatMeleeRingDist;
        std::unordered_map<SeqStockCacheKey, MilliFunds, SeqStockCacheKeyHash> seqStockCache;
        std::unordered_map<std::uint64_t, MilliFunds> openSiteValueCache;
        std::vector<std::uint8_t> nodeNearEnemyFactory;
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
        constexpr std::size_t PATH_CACHE_INITIAL_BUCKETS = 256;
        m_tilePathDistCache.reserve(PATH_CACHE_INITIAL_BUCKETS);
        m_indirectTilePathCache.reserve(PATH_CACHE_INITIAL_BUCKETS);
        m_fast = std::make_shared<FastCache>();
        m_fast->bitWords = (m_cellCount + TEAM_BITS_PER_WORD - 1) / TEAM_BITS_PER_WORD;
        m_fast->friendlyReach.init();
        m_fast->enemyReach.init();
        const std::size_t flatSlots = local.grids.size() * m_cellCount;
        m_fast->flatTileDist.assign(flatSlots, nullptr);
        m_fast->flatTileAdjDist.assign(flatSlots, nullptr);
        m_fast->flatMeleeRingDist.assign(flatSlots, nullptr);
        m_fast->seqStockCache.reserve(TEAM_SEQ_CACHE_INITIAL_BUCKETS);
        m_fast->openSiteValueCache.reserve(TEAM_OPEN_SITE_CACHE_BUCKETS);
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
            }
            if (m_sampleCapperKi == NO_UNIT && pawn.present && !pawn.enemy && pawn.capper)
                m_sampleCapperKi = static_cast<int>(i);
        }
        for (const auto & prop : properties)
        {
            const Relation rel = knowledge.relation(prop.ownerId);
            const bool isEnemyProp = prop.ownerId != NO_OWNER &&
                (knowledge.observerId() == NO_OWNER ? true : rel == Relation::Enemy);
            const bool unownedOrEnemy = prop.ownerId == NO_OWNER || isEnemyProp;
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
                m_enemyFactories.push_back({prop.x, prop.y});
                if (prop.canProduceCapper)
                    m_enemyCapperFactories.push_back({prop.x, prop.y});
            }
            if (prop.canProduce && prop.ownerId == knowledge.observerId())
                m_friendlyFactories.push_back({prop.x, prop.y});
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
        buildPathDistances();
        m_actorHasSafeCandidate.assign(m_problem.actors().size(), 0);
        m_actorHasSafeStayCapture.assign(m_problem.actors().size(), 0);
        ContinuationKey initCapKey;
        for (const auto & member : m_problem.actors())
        {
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

    std::vector<std::uint8_t> UnifiedTeamEvaluator::killedEnemiesInChoices(std::span<const int> choices) const
    {
        std::vector<std::uint8_t> killed(m_local.units.size(), 0);
        if (choices.empty() || m_enemyUnits.empty())
            return killed;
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
            return killed;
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
                killed[static_cast<std::size_t>(eKi)] = 1;
        }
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
        const std::vector<std::int32_t> * distPtr = nullptr;
        const std::size_t goalCell = static_cast<std::size_t>(goal.y) * static_cast<std::size_t>(m_local.width) +
            static_cast<std::size_t>(goal.x);
        const std::size_t flatSlot = static_cast<std::size_t>(effGrid) * m_cellCount + goalCell;
        auto * flatTable = m_fast ? (allowAdjacent ? &m_fast->flatTileAdjDist : &m_fast->flatTileDist) : nullptr;
        if (flatTable != nullptr && flatSlot < flatTable->size())
            distPtr = (*flatTable)[flatSlot];
        if (distPtr == nullptr)
        {
            const PathDistKey key{effGrid, goal.x, goal.y, allowAdjacent ? 1 : 0, allowAdjacent ? 1 : 0};
            auto it = m_tilePathDistCache.find(key);
            if (it == m_tilePathDistCache.end())
            {
                const int range = allowAdjacent ? 1 : 0;
                it = m_tilePathDistCache.emplace(
                    key, buildReversePathDistances(effGrid, std::span<const TilePoint>(&goal, 1), range, range)).first;
            }
            distPtr = &it->second;
            if (flatTable != nullptr && flatSlot < flatTable->size())
                (*flatTable)[flatSlot] = distPtr;
        }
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
        const PathDistKey key{effGrid, target.x, target.y, effMin, effMax};
        auto it = m_indirectTilePathCache.find(key);
        if (it == m_indirectTilePathCache.end())
        {
            it = m_indirectTilePathCache.emplace(
                key, buildReversePathDistances(effGrid, std::span<const TilePoint>(&target, 1), effMin, effMax)).first;
        }
        const std::size_t idx = static_cast<std::size_t>(from.y) * static_cast<std::size_t>(m_local.width) +
            static_cast<std::size_t>(from.x);
        return idx < it->second.size() && it->second[idx] <= moveBudget;
    }

    std::pair<int, int> UnifiedTeamEvaluator::unitRangePublic(int ki) const
    {
        return unitAttackRange(ki);
    }

    int UnifiedTeamEvaluator::attackRingPathCostPublic(int ki, TilePoint from, TilePoint target, int minR, int maxR) const
    {
        return attackRingPathCost(ki, from, target, minR, maxR);
    }

    int UnifiedTeamEvaluator::indirectScreenContactCount(int ownKi, TilePoint ownPos, std::span<const int> choices) const
    {
        const auto [minR, maxR] = unitAttackRange(ownKi);
        if (minR <= 1 || maxR < minR || m_enemyPositions.empty() ||
            (!m_local.grids.empty() &&
             (ownPos.x < 0 || ownPos.x >= m_local.width || ownPos.y < 0 || ownPos.y >= m_local.height)))
            return 0;
        std::vector<TilePoint> liveEnemies;
        std::span<const TilePoint> activeEnemies = m_enemyPositions;
        if (!choices.empty())
        {
            const std::vector<std::uint8_t> killed = killedEnemiesInChoices(choices);
            liveEnemies.reserve(m_enemyUnits.size());
            for (const auto & [eKi, eTile] : m_enemyUnits)
            {
                if (eKi >= 0 && eKi < static_cast<int>(killed.size()) && killed[static_cast<std::size_t>(eKi)] != 0)
                    continue;
                liveEnemies.push_back(eTile);
            }
            if (!liveEnemies.empty())
                activeEnemies = liveEnemies;
        }
        const auto minEnemyManh = [&](TilePoint t) {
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
                if (minEnemyManh(adj) <= sEnemyManh && manhattanDistance(ownPos, adj) < minR)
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
                    if (minEnemyManh(q) > sEnemyManh)
                        continue;
                    const int d = manhattanDistance(ownPos, q);
                    if (d >= minR && d <= maxR)
                        ++covered;
                }
            }
            bestCovered = std::max(bestCovered, covered);
        };
        if (!choices.empty())
        {
            std::vector<std::uint8_t> seenActor(m_local.units.size(), 0);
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

    bool UnifiedTeamEvaluator::isJammedInReachableBlindSpot(int ownKi, TilePoint ownPos, int minR,
                                                            std::span<const int> choices) const
    {
        if (minR <= 1 || ownKi < 0 || ownKi >= static_cast<int>(m_local.units.size()))
            return false;
        const std::vector<std::uint8_t> killed = choices.empty() ? std::vector<std::uint8_t>{}
                                                                 : killedEnemiesInChoices(choices);
        for (const auto & fe : m_forwardEnemies)
        {
            if (fe.ki >= 0 && fe.ki < static_cast<int>(killed.size()) && killed[static_cast<std::size_t>(fe.ki)] != 0)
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
        const std::vector<std::uint8_t> killed = killedEnemiesInChoices(choices);
        const bool anyKilled = std::ranges::any_of(killed, [](std::uint8_t v) { return v != 0; });
        struct CapperChoiceRef
        {
            int ki{NO_UNIT};
            TilePoint dest{INVALID_TILE};
            int move{1};
            int ownerId{NO_OWNER};
            bool own{true};
            bool capturingNow{false};
        };
        std::vector<CapperChoiceRef> cappers;
        std::set<int> loadingTargets;
        std::set<int> unloadingTransports;
        if (!m_friendlyTransports.empty())
        {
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
                        loadingTargets.insert(comp->service.partnerUnitId);
                    else if (comp->service.serviceKind == ServiceActionKind::Unload)
                        unloadingTransports.insert(member.knowledgeUnitIndex);
                }
            }
        }
        const int obsId = m_knowledge.observerId();
        for (const auto & member : m_problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (slot < 0 || slot >= static_cast<int>(choices.size())) continue;
            const int opt = choices[static_cast<std::size_t>(slot)];
            if (opt < 0 || opt >= static_cast<int>(member.candidates.size())) continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
            const int ki = member.knowledgeUnitIndex;
            const auto targets = enemyPositionsFor(ki);
            if (member.stockRow == NO_STOCK_ROW)
            {
                const bool isPureTransport =
                    ki >= 0 && ki < static_cast<int>(m_local.units.size()) &&
                    m_local.units[static_cast<std::size_t>(ki)].transportCapacity &&
                    m_local.units[static_cast<std::size_t>(ki)].loadingPlace > 0 &&
                    !m_local.units[static_cast<std::size_t>(ki)].hasNativeWeapon;
                int d = UNIFIED_UNREACHABLE_COST;
                if (isPureTransport)
                {
                    const auto & trPawn = m_local.units[static_cast<std::size_t>(ki)];
                    const int remainCargo = trPawn.loadedUnitCount - (unloadingTransports.contains(ki) ? 1 : 0);
                    const bool loadedAfter = remainCargo > 0 || loadingTargets.contains(ki);
                    d = transportObjectivePathDistance(ki, cand.destination, loadedAfter);
                }
                else
                {
                    d = !targets.empty()
                        ? enemyPathDistance(ki, cand.destination)
                        : combatObjectivePathDistance(ki, cand.destination);
                    if (anyKilled && !targets.empty() && d == 0)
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
                            liveMin = std::min(liveMin, attackRingPathCost(ki, cand.destination, eTile, minR, maxR));
                        }
                        if (liveMin < UNIFIED_UNREACHABLE_COST)
                            d = liveMin;
                    }
                    if (d >= UNIFIED_UNREACHABLE_COST && !m_friendlyTransports.empty())
                        d = transportObjectivePathDistance(ki, cand.destination);
                }
                const int geoDist = d < UNIFIED_UNREACHABLE_COST ? d : static_cast<int>(UNIFIED_GEO_UNREACHABLE_CAP);
                progress -= static_cast<std::int64_t>(geoDist);
                if (!targets.empty() && !isPureTransport)
                    progress += static_cast<std::int64_t>(indirectScreenContactCount(ki, cand.destination, choices));
            }
            else if (!m_unownedProperties.empty())
            {
                if (isTransportLoadBundle(cand.source.bundle))
                    continue;
                if (!m_friendlyTransports.empty() && !cand.capture.has_value() &&
                    unownedPropertyPathDistance(ki, cand.destination) >= UNIFIED_UNREACHABLE_COST)
                {
                    const int trD = transportObjectivePathDistance(ki, cand.destination);
                    const int geoDist = trD < UNIFIED_UNREACHABLE_COST ? trD : static_cast<int>(UNIFIED_GEO_UNREACHABLE_CAP);
                    progress -= static_cast<std::int64_t>(geoDist);
                }
                else
                {
                    const int mv = (ki >= 0 && ki < static_cast<int>(m_local.units.size()))
                        ? std::max(1, m_local.units[static_cast<std::size_t>(ki)].movement) : 1;
                    cappers.push_back({ki, cand.destination, mv, obsId, true, cand.capture.has_value()});
                }
            }
            else if (!targets.empty())
            {
                int d = enemyPathDistance(ki, cand.destination);
                if (d >= UNIFIED_UNREACHABLE_COST && !m_friendlyTransports.empty())
                    d = transportObjectivePathDistance(ki, cand.destination);
                const int geoDist = d < UNIFIED_UNREACHABLE_COST ? d : static_cast<int>(UNIFIED_GEO_UNREACHABLE_CAP);
                progress -= static_cast<std::int64_t>(geoDist);
            }
        }
        const std::size_t ownCapperCount = cappers.size();
        if (!m_unownedProperties.empty() && ownCapperCount > 0)
        {
            for (int ki = 0; ki < static_cast<int>(m_knowledge.units().size()); ++ki)
            {
                const auto & ku = m_knowledge.units()[static_cast<std::size_t>(ki)];
                if (ku.carrier != KnownUnit::NO_CARRIER || ku.hpRounded <= 0 || !ku.canCapture ||
                    m_knowledge.relation(ku.ownerId) != Relation::Allied)
                    continue;
                const int mv = std::max(1, ku.movementPoints);
                cappers.push_back({ki, TilePoint{ku.x, ku.y}, mv, ku.ownerId, false, ku.capturePoints > 0});
            }
        }
        if (!cappers.empty())
        {
            if (cappers.size() == 1)
            {
                const int d = unownedPropertyPathDistance(cappers[0].ki, cappers[0].dest);
                const int geoDist = d < UNIFIED_UNREACHABLE_COST ? d : static_cast<int>(UNIFIED_GEO_UNREACHABLE_CAP);
                progress -= static_cast<std::int64_t>(geoDist);
            }
            else
            {
                // Distribute own and allied cappers 1-to-1 using exact cyclic turn-order arrival so allies do not race the same site.
                struct CapPropPair
                {
                    int arriveRound{0};
                    int turnSlot{0};
                    int dist{0};
                    std::size_t ci{0};
                    std::size_t pi{0};
                };
                std::vector<CapPropPair> pairs;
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
                std::ranges::sort(pairs, [](const CapPropPair & a, const CapPropPair & b) {
                    return std::tuple{a.arriveRound, a.turnSlot, a.dist, a.ci, a.pi} <
                        std::tuple{b.arriveRound, b.turnSlot, b.dist, b.ci, b.pi};
                });
                std::vector<std::uint8_t> capAssigned(cappers.size(), 0);
                std::vector<std::uint8_t> propAssigned(m_unownedProperties.size(), 0);
                for (const auto & pr : pairs)
                {
                    if (capAssigned[pr.ci] != 0 || propAssigned[pr.pi] != 0)
                        continue;
                    capAssigned[pr.ci] = 1;
                    propAssigned[pr.pi] = 1;
                    if (cappers[pr.ci].own)
                        progress -= static_cast<std::int64_t>(pr.dist);
                }
                for (std::size_t ci = 0; ci < ownCapperCount; ++ci)
                {
                    if (capAssigned[ci] == 0)
                    {
                        const int d = unownedPropertyPathDistance(cappers[ci].ki, cappers[ci].dest);
                        const int geoDist = d < UNIFIED_UNREACHABLE_COST ? d : static_cast<int>(UNIFIED_GEO_UNREACHABLE_CAP);
                        progress -= static_cast<std::int64_t>(geoDist);
                    }
                }
            }
        }
        return progress;
    }

    std::vector<CombatFireOrder> UnifiedTeamEvaluator::buildDefaultFireOrders(std::span<const int> choices) const
    {
        struct AttackerInfo
        {
            int unitId{NO_UNIT};
            MilliFunds counterCapital{0};
            std::int32_t damageSteps{0};
            bool diesToCounter{false};
        };
        std::map<int, std::vector<AttackerInfo>> byTarget;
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
                if (!indirect && (comp->fire.counterSteps > 0 || comp->fire.isolated.counter > 0.0))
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
            byTarget[cand.targetUnitId].push_back({member.engineUnitId, counterCap, dmgSteps, dies});
        }
        std::vector<CombatFireOrder> orders;
        for (auto & [targetId, attackers] : byTarget)
        {
            if (attackers.size() < 2) continue;
            std::stable_sort(attackers.begin(), attackers.end(), [](const AttackerInfo & a, const AttackerInfo & b) {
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
            for (std::size_t i = 0; i + 1 < attackers.size(); ++i)
                orders.push_back(CombatFireOrder{attackers[i].unitId, attackers[i + 1].unitId});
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
        const std::int64_t geoProgress = computeGeodesicProgress(choices);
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
        });
        m_local.containShooter = NO_UNIT;
        m_local.containFrom = INVALID_TILE;
        m_local.workLeft = &m_work;

        std::vector<std::pair<TacticalReply, int>> policies{
            {TacticalReply::Economic, NO_UNIT},
        };
        const auto exposedUnits = allExposedUnits(m_problem, m_local, choices);
        const auto exposedCappers = allExposedActiveCappers(m_problem, m_knowledge, m_local, choices);
        if (!exposedUnits.empty())
        {
            if (!exposedCappers.empty())
                policies.emplace_back(TacticalReply::InterruptCapture, NO_UNIT);
            for (const int uid : exposedUnits)
                policies.emplace_back(TacticalReply::TargetUnit, uid);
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
                a.afterReply == b.afterReply &&
                a.combatLocations == b.combatLocations &&
                a.enemyReplyHp == b.enemyReplyHp &&
                a.enemyAfterOwn == b.enemyAfterOwn &&
                a.realAfterReply == b.realAfterReply &&
                a.shots == b.shots &&
                a.actors == b.actors;
        };
        struct CachedPolicyOutcome
        {
            ReplyPassEvaluation eval;
            UnifiedTeamScore score;
        };
        std::vector<CachedPolicyOutcome> cachedOutcomes;
        cachedOutcomes.reserve(policies.size());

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
            const auto eval = evaluateReplyPassPlan(m_problem, choices, m_actingBoard, {}, activeFireOrders);
            if (m_profileEnabled)
                m_profReplyNs += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
            if (!eval.valued() || !eval.replay.valid() || !eval.replay.complete())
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
                MilliFunds postStock = cachedPostReplyStock(eval, detVacateKills, f1Result.deterredShooters);
                addNs(m_profStockNs, ts);
                ts = tick();
                MilliFunds forwardCov = computeForwardBoardCoverageValue(eval, &f1Result, detVacateKills);
                addNs(m_profFwdCovNs, ts);
                ts = tick();
                const MilliFunds denial = computeEnemyDenial(eval);
                addNs(m_profDenialNs, ts);
                ts = tick();
                const auto [hqCaptureSafe, ownRisk] = computeOwnPropertyCaptureRisk(eval, detVacateKills);
                addNs(m_profOwnRiskNs, ts);
                if (!hqCaptureSafe && std::get<0>(*hqRank) != TerminalClass::ForcedLoss)
                {
                    if (std::get<0>(*hqRank) != TerminalClass::ForcedWin)
                        std::get<0>(*hqRank) = TerminalClass::ForcedLoss;
                }
                ts = tick();
                const MilliFunds trapLoss = computeFollowupTrapLoss(eval, detVacateKills);
                addNs(m_profTrapNs, ts);
                ts = tick();
                const int buildSlots = m_buildSlotsFn(eval);
                const MilliFunds factoryVal = computeProductionOpenSiteValue(eval);
                addNs(m_profFactoryNs, ts);
                ts = tick();
                const MilliFunds repairVal = computeRepairValue(eval, detVacateKills, f1Result.deterredShooters);
                const MilliFunds breakableVal = computeBreakableTerrainValue(eval);
                MilliFunds transportVal = computeTransportContinuationValue(
                    eval, detVacateKills, f1Result.deterredShooters);
                addNs(m_profRepairBrkNs, ts);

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
                    const MilliFunds postStockExec = cachedPostReplyStock(eval, vacateRes.kills);
                    const MilliFunds forwardCovExec = computeForwardBoardCoverageValue(eval, &execF1, vacateRes.kills);
                    const MilliFunds repairValExec = computeRepairValue(eval, vacateRes.kills);
                    const MilliFunds transportValExec = computeTransportContinuationValue(eval, vacateRes.kills);
                    MilliFunds ownRiskExec = ownRisk;
                    MilliFunds trapLossExec = trapLoss;
                    if (detVacateKills != vacateRes.kills)
                    {
                        const auto [hqExecSafe, execRisk] = computeOwnPropertyCaptureRisk(eval, vacateRes.kills);
                        (void)hqExecSafe;
                        ownRiskExec = execRisk;
                        trapLossExec = computeFollowupTrapLoss(eval, vacateRes.kills);
                    }
                    MilliFunds econExec = realizedExec;
                    if (!RelativeStockDetail::checkedAdd(econExec, postStockExec) ||
                        !RelativeStockDetail::checkedAdd(econExec, forwardCovExec) ||
                        !RelativeStockDetail::checkedAdd(econExec, denial) ||
                        !RelativeStockDetail::checkedSubtract(econExec, ownRiskExec) ||
                        !RelativeStockDetail::checkedSubtract(econExec, trapLossExec) ||
                        !RelativeStockDetail::checkedAdd(econExec, factoryVal) ||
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
                        const MilliFunds postStockCap = cachedPostReplyStock(eval, capVacateKills, nonCapDeterred);
                        const MilliFunds forwardCovCap = computeForwardBoardCoverageValue(eval, &capF1, capVacateKills);
                        const MilliFunds repairValCap = computeRepairValue(eval, capVacateKills, nonCapDeterred);
                        const MilliFunds transportValCap = computeTransportContinuationValue(
                            eval, capVacateKills, nonCapDeterred);
                        MilliFunds ownRiskCap = ownRisk;
                        MilliFunds trapLossCap = trapLoss;
                        if (capVacateKills != detVacateKills)
                        {
                            const auto [hqCapSafe, cRisk] = computeOwnPropertyCaptureRisk(eval, capVacateKills);
                            (void)hqCapSafe;
                            ownRiskCap = cRisk;
                            trapLossCap = computeFollowupTrapLoss(eval, capVacateKills);
                        }
                        MilliFunds econCap = realizedCap;
                        if (!RelativeStockDetail::checkedAdd(econCap, postStockCap) ||
                            !RelativeStockDetail::checkedAdd(econCap, forwardCovCap) ||
                            !RelativeStockDetail::checkedAdd(econCap, denial) ||
                            !RelativeStockDetail::checkedSubtract(econCap, ownRiskCap) ||
                            !RelativeStockDetail::checkedSubtract(econCap, trapLossCap) ||
                            !RelativeStockDetail::checkedAdd(econCap, factoryVal) ||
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
                            transportVal = transportValCap;
                        }
                    }
                }

                point.valid = true;
                point.worstHqRank = *hqRank;
                point.worstEconomicValue = econTotal;
                point.abandonedCapturePoints = abandonedCapPts;
                point.geodesicProgress = geoProgress;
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
                cachedOutcomes.push_back({eval, point});
            }

            // Worst-case over policies is <= every individual policy; exact pruning.
            if (pruneFloor && pruneFloor->valid && point.notBetterThan(*pruneFloor))
            {
                ++m_pruned;
                return UnifiedTeamScore{};
            }
            if (!hasAny || summary.strictlyBetterThan(point))
            {
                summary = point;
                hasAny = true;
            }
        }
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
        if (occGen == 0)
            return gridTileDistance(effGrid, from, sq, false) <= moveBudget;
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
        if (fc.strikeRange == 1)
        {
            const double cBase = maxWeaponBaseDamage(d.ki, fc.ki, 1);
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
                if (d.strikeRange == 1 && fcAfter > 0.0)
                {
                    const double fcRet = maxWeaponBaseDamage(fc.ki, d.ki, 1);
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
            const bool canMoveFire = eMinR <= 1;
            bool screenableByDirect = canMoveFire && !ep.ignoresCollision;
            if (m_productionModel != nullptr && m_productionModel->valid())
            {
                for (const auto & pe : m_productionModel->input().enemies)
                {
                    if (pe.knowledgeUnitIndex == eKi)
                    {
                        screenableByDirect = canMoveFire && !pe.bypassesGroundScreen;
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
        const std::vector<std::int32_t> * distPtr = nullptr;
        const bool isMeleeRing = (effMin == 1 && effMax == 1);
        const std::size_t flatSlot = isMeleeRing
            ? (static_cast<std::size_t>(effGrid) * m_cellCount +
               static_cast<std::size_t>(target.y) * static_cast<std::size_t>(m_local.width) +
               static_cast<std::size_t>(target.x))
            : std::numeric_limits<std::size_t>::max();
        if (isMeleeRing && m_fast && flatSlot < m_fast->flatMeleeRingDist.size())
            distPtr = m_fast->flatMeleeRingDist[flatSlot];
        if (distPtr == nullptr)
        {
            const PathDistKey key{effGrid, target.x, target.y, effMin, effMax};
            auto it = m_indirectTilePathCache.find(key);
            if (it == m_indirectTilePathCache.end())
            {
                it = m_indirectTilePathCache.emplace(
                    key, buildReversePathDistances(effGrid, std::span<const TilePoint>(&target, 1), effMin, effMax)).first;
            }
            distPtr = &it->second;
            if (isMeleeRing && m_fast && flatSlot < m_fast->flatMeleeRingDist.size())
                m_fast->flatMeleeRingDist[flatSlot] = distPtr;
        }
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
        if (m_forwardEnemies.empty() || (!m_local.weapon && !m_local.weaponSlots))
            return 0;
        const std::int32_t horizon = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        if (horizon <= 1)
            return 0;

        struct LiveEnemyState
        {
            const ForwardEnemySummary * info{nullptr};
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
        std::vector<LiveEnemyState> liveEnemies;
        liveEnemies.reserve(m_forwardEnemies.size());
        for (const auto & fe : m_forwardEnemies)
        {
            const auto & ep = m_local.units[static_cast<std::size_t>(fe.ki)];
            const bool deterredE0 = isDeterredShooter(fe.ki);
            double hpE = ep.realHp >= 0.0
                ? ep.realHp
                : (fe.ki < static_cast<int>(m_knowledge.units().size())
                       ? static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(fe.ki)].hpRounded)
                       : UNIFIED_HP_STEPS_DOUBLE);
            // Preserve exact post-F0 / post-E0 real HP so ceilHpSteps rounding never invents phantom capital.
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
            bool usedF1 = false;
            if (f1Res != nullptr)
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
                              eval.combatLocations[static_cast<std::size_t>(fe.ki)] != INVALID_TILE)
                ? eval.combatLocations[static_cast<std::size_t>(fe.ki)]
                : fe.initialTile;
            bool firedE0 = false;
            if (!deterredE0)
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
            const MilliFunds liveCap = combatCapitalLoss(fe.cost, hpE, 0.0);
            liveEnemies.push_back({&fe, ePos, hpE, liveCap, firedE0, usedF1, false});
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
            bool directCombat{false};
            int readyTurn{1};
        };
        std::vector<FriendlyForwardUnit> friendlies;
        std::vector<std::uint8_t> seenKi(m_local.units.size(), 0);
        const auto onlyHitByDeterredShooters = [&](int targetKi, double & preDeterredHpOut) {
            if (f1Res == nullptr || f1Res->deterredShooters.empty())
                return false;
            bool anyShot = false;
            double earliestBefore = -1.0;
            for (const ReplyPassShot & s : eval.shots)
            {
                if (s.targetKnowledge != targetKi)
                    continue;
                if (!isDeterredShooter(s.shooterIndex))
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
        };
        const auto addFriendly = [&](int ki, TilePoint pos, double hpF, int readyTurn) {
            if (hpF <= 0.0 || pos == INVALID_TILE)
                return;
            if (ki < 0 || ki >= static_cast<int>(m_local.units.size()))
                return;
            if (std::ranges::find(vacateKills, ki) != vacateKills.end())
                return;
            int effReadyTurn = std::max(1, readyTurn);
            TilePoint effPos = pos;
            if (f1Res != nullptr && std::ranges::find(f1Res->usedFriendlies, ki) != f1Res->usedFriendlies.end())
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
            friendlies.push_back({ki, effPos, hpF, std::max(0, fp.movement), minR, maxR,
                                  fp.replacementCost, minR <= 1 && fp.movement > 0, effReadyTurn});
        };
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            if (ki >= 0 && ki < static_cast<int>(seenKi.size()))
                seenKi[static_cast<std::size_t>(ki)] = 1;
            double restoredHp = 0.0;
            const bool restored = onlyHitByDeterredShooters(ki, restoredHp);
            if (!restored && actor.stepsAfterReply <= 0)
                continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            double hpF = restored ? restoredHp : static_cast<double>(actor.stepsAfterReply);
            if (!restored)
            {
                if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                    hpF = it->second;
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
            if (onlyHitByDeterredShooters(ki, restoredHp))
                hpF = restoredHp;
            else if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                hpF = it->second;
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

        struct ForwardArc
        {
            std::size_t ei{0};
            std::int32_t fireTurn{0};
            MilliFunds netTradeMilli{0};
            double share{0.0};
        };
        struct ResponderPlan
        {
            std::size_t fi{0};
            std::int32_t minFireTurn{0};
            std::size_t weaponTargetCount{0};
            std::vector<ForwardArc> arcs;
        };
        std::vector<ResponderPlan> plans;
        plans.reserve(friendlyCount);
        for (std::size_t fi = 0; fi < friendlyCount; ++fi)
        {
            const auto & u = friendlies[fi];
            ResponderPlan rp;
            rp.fi = fi;
            rp.minFireTurn = horizon;

            for (std::size_t ei = 0; ei < enemyCount; ++ei)
            {
                const auto & le = liveEnemies[ei];
                const double baseDmg = maxWeaponBaseDamage(u.ki, le.info->ki, u.minR);
                if (baseDmg <= 0.0)
                    continue;
                ++rp.weaponTargetCount;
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
                if (u.minR <= 1)
                {
                    if (u.move <= 0 && moveCost > 0)
                        continue;
                    const std::int32_t mt = u.move > 0 ? (moveCost + u.move - 1) / u.move : 0;
                    fireTurn = std::max<std::int32_t>(u.readyTurn, u.readyTurn - 1 + mt);
                    if (le.fleeingE0)
                        fireTurn = std::max<std::int32_t>(fireTurn, 2);
                }
                else
                {
                    const bool jammedInBlindSpot = std::ranges::any_of(liveEnemies, [&](const LiveEnemyState & otherLe) {
                        if (manhattanDistance(u.pos, otherLe.pos) >= u.minR)
                            return false;
                        const int eMove = otherLe.info->canMoveAndFire ? otherLe.info->move : 0;
                        return canEnemyReachAttackOccupied(otherLe.info->ki, otherLe.pos, u.pos, eMove,
                                                           otherLe.info->minRange, otherLe.info->maxRange,
                                                           occFriendlyGen) &&
                            maxWeaponBaseDamage(otherLe.info->ki, u.ki, otherLe.info->minRange) > 0.0;
                    });
                    if (!jammedInBlindSpot && !le.fleeingE0 && u.readyTurn == 1 && moveCost == 0 &&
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
                MilliFunds uCounter = 0;
                if (u.minR == 1 && le.info->minRange == 1 && eAfter > 0.0)
                {
                    const double retDmg = maxWeaponBaseDamage(le.info->ki, u.ki, 1);
                    if (retDmg > 0.0)
                    {
                        const std::int32_t fireMt = u.move > 0 ? (moveCost + u.move - 1) / u.move : 0;
                        const TerrainDefenseRule fireDef = bestMeleeFiringDefense(
                            u.ki, u.pos, targetPosForOurs, u.move, std::max<std::int32_t>(1, fireMt) * std::max(1, u.move));
                        const double rawC = sameActionCounterDamage(fireDef, retDmg, u.hp, rawHit, ceilHpSteps(le.hp));
                        uCounter = combatCapitalLoss(u.cost, u.hp, engineHpAfterReply(u.hp, engineShotDamage(rawC)));
                    }
                }
                else if (u.minR > 1 && fireTurn == 1)
                {
                    // Stationary F1 indirect fire draws unscreened E1 retaliation if no friendly unit blocks or covers u.pos.
                    const TerrainDefenseRule uDef = m_local.defense ? m_local.defense(u.ki, u.pos) : TerrainDefenseRule{};
                    for (const auto & otherLe : liveEnemies)
                    {
                        const double otherHp = (&otherLe == &le) ? eAfter : otherLe.hp;
                        if (otherHp <= 0.0 || !otherLe.info->canMoveAndFire)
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
                        const MilliFunds eHitLoss = combatCapitalLoss(
                            u.cost, u.hp,
                            engineHpAfterReply(u.hp, engineShotDamage(
                                terrainReducedDamage(uDef, retBase, otherHp, ceilHpSteps(u.hp)))));
                        const bool coveredByFriendly = std::ranges::any_of(friendlies, [&](const FriendlyForwardUnit & fc) {
                            if (fc.ki == u.ki)
                                return false;
                            if (fc.minR > 1)
                            {
                                if (fc.readyTurn > 1)
                                    return false;
                                const double cBase = maxWeaponBaseDamage(fc.ki, otherLe.info->ki, fc.minR);
                                if (cBase <= 0.0)
                                    return false;
                                if (canEnemyReachAttackOccupied(otherLe.info->ki, otherLe.pos, fc.pos, eMove,
                                                                otherLe.info->minRange, otherLe.info->maxRange,
                                                                occFriendlyGen))
                                    return false;
                                bool reachesAttack = false;
                                if (otherLe.info->minRange == 1)
                                {
                                    std::uint8_t adjMask = 0;
                                    for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                                    {
                                        const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                                        const TilePoint adj{u.pos.x + step.dx, u.pos.y + step.dy};
                                        if (adj == fc.pos || adj.x < 0 || adj.x >= m_local.width ||
                                            adj.y < 0 || adj.y >= m_local.height)
                                            continue;
                                        if (canEnemyReachFiringSquare(otherLe.info->ki, otherLe.pos, adj, eMove, occFriendlyGen))
                                            adjMask |= static_cast<std::uint8_t>(1u << dirIdx);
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
                                    return false;
                                const double fcHit = engineShotDamage(
                                    terrainReducedDamage(TerrainDefenseRule{}, cBase, fc.hp, ceilHpSteps(otherHp)));
                                return combatCapitalLoss(otherLe.info->cost, otherHp, engineHpAfterReply(otherHp, fcHit)) >= eHitLoss;
                            }
                            if (!fc.directCombat)
                                return false;
                            const double cBase = maxWeaponBaseDamage(fc.ki, otherLe.info->ki, 1);
                            if (cBase <= 0.0 ||
                                !canFriendlyReachAttackOccupied(fc.ki, fc.pos, u.pos, fc.move, 1, 1, 0))
                                return false;
                            const double fcHit = engineShotDamage(
                                terrainReducedDamage(TerrainDefenseRule{}, cBase, fc.hp, ceilHpSteps(otherHp)));
                            return combatCapitalLoss(otherLe.info->cost, otherHp, engineHpAfterReply(otherHp, fcHit)) >= eHitLoss;
                        });
                        if (!coveredByFriendly)
                            uCounter = std::max(uCounter, eHitLoss);
                    }
                }
                const MilliFunds netTradeMilli = eLoss - uCounter;
                if (netTradeMilli <= 0)
                    continue;
                const double share = le.liveCap > 0
                    ? std::min(1.0, static_cast<double>(netTradeMilli) / static_cast<double>(le.liveCap))
                    : 1.0;
                rp.minFireTurn = std::min(rp.minFireTurn, fireTurn);
                rp.arcs.push_back({ei, fireTurn, netTradeMilli, share});
            }
            if (!rp.arcs.empty())
                plans.push_back(std::move(rp));
        }

        std::vector<BipartiteFlowArc> ourFlowArcs;
        ourFlowArcs.reserve(friendlyCount * enemyCount);
        for (const auto & rp : plans)
        {
            for (const auto & arc : rp.arcs)
            {
                const MilliFunds enemyCap = liveEnemies[arc.ei].liveCap;
                if (enemyCap <= 0 || arc.share <= 0.0)
                    continue;
                const std::int64_t cap = std::clamp<std::int64_t>(
                    std::llround(arc.share * static_cast<double>(BIPARTITE_FLOW_SCALE)), 1, BIPARTITE_FLOW_SCALE);
                const MilliFunds unitProfitFull = (enemyCap * (horizon - arc.fireTurn)) / horizon;
                if (unitProfitFull > 0)
                    ourFlowArcs.push_back({rp.fi, arc.ei, cap, unitProfitFull});
            }
        }
        const BipartiteFlowResult ourFlow = solveMaxWeightBipartiteFlow(friendlyCount, enemyCount, ourFlowArcs);
        const MilliFunds dOurs = ourFlow.totalProfit;
        std::vector<MilliFunds> remCap(enemyCount, 0);
        for (std::size_t ei = 0; ei < enemyCount; ++ei)
        {
            const std::int64_t remFlow = std::max<std::int64_t>(0, BIPARTITE_FLOW_SCALE - ourFlow.rightUsedFlow[ei]);
            remCap[ei] = static_cast<MilliFunds>(std::llround(
                (static_cast<double>(remFlow) * static_cast<double>(liveEnemies[ei].liveCap)) /
                static_cast<double>(BIPARTITE_FLOW_SCALE)));
        }

        // Conserved D_enemy on asymmetric uncounterable predators (e.g. Bombers vs ground, Subs vs surface).
        std::vector<MilliFunds> remFriendlyCap(friendlyCount, 0);
        for (std::size_t fi = 0; fi < friendlyCount; ++fi)
            remFriendlyCap[fi] = combatCapitalLoss(friendlies[fi].cost, friendlies[fi].hp, 0.0);
        std::vector<BipartiteFlowArc> enemyFlowArcs;
        for (std::size_t ei = 0; ei < enemyCount; ++ei)
        {
            const auto & le = liveEnemies[ei];
            if (remCap[ei] <= 0 || le.info->cost <= 0)
                continue;
            const double eRemHp = le.liveCap > 0
                ? le.hp * (static_cast<double>(remCap[ei]) / static_cast<double>(le.liveCap))
                : le.hp;
            if (eRemHp <= 0.0)
                continue;
            for (std::size_t fi = 0; fi < friendlyCount; ++fi)
            {
                const auto & u = friendlies[fi];
                if (remFriendlyCap[fi] <= 0)
                    continue;
                if (maxWeaponBaseDamage(u.ki, le.info->ki, u.minR) > 0.0)
                    continue;
                const double eBase = maxWeaponBaseDamage(le.info->ki, u.ki, le.info->minRange);
                if (eBase <= 0.0)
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
                // Only E1 imminent strikes depend on u.pos terrain and 1-turn AA cover; distant predators use neutral cover and eFt-turn intercept.
                const bool imminentStrike = (eFt <= 1);
                const TerrainDefenseRule uDef = (imminentStrike && m_local.defense)
                    ? m_local.defense(u.ki, u.pos) : TerrainDefenseRule{};
                const double rawHit = terrainReducedDamage(uDef, eBase, eRemHp, ceilHpSteps(u.hp));
                const double hit = engineShotDamage(rawHit);
                if (hit <= 0.0)
                    continue;
                const MilliFunds uLoss = combatCapitalLoss(u.cost, u.hp, engineHpAfterReply(u.hp, hit));
                if (uLoss <= 0)
                    continue;
                MilliFunds maxCoverRetaliation = 0;
                for (const auto & fc : friendlies)
                {
                    if (fc.ki == u.ki)
                        continue;
                    const double cBase = maxWeaponBaseDamage(fc.ki, le.info->ki, fc.minR);
                    if (cBase <= 0.0)
                        continue;
                    bool coversBeforeStrike = false;
                    if (fc.minR <= 1)
                    {
                        const int cMc = attackRingPathCost(fc.ki, fc.pos, u.pos, fc.minR, fc.maxR);
                        coversBeforeStrike = (cMc == 0 || (fc.move > 0 && cMc <= fc.move * eFt));
                    }
                    else if (le.info->minRange == 1)
                    {
                        const int eGrid = pawnTravelGrid(m_local.units[static_cast<std::size_t>(le.info->ki)]);
                        const MobilityCostGrid * eGridPtr = (eGrid >= 0 && eGrid < static_cast<int>(m_local.grids.size()))
                            ? &m_local.grids[static_cast<std::size_t>(eGrid)] : nullptr;
                        std::uint8_t adjMask = 0;
                        for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                        {
                            const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                            const TilePoint adj{u.pos.x + step.dx, u.pos.y + step.dy};
                            if (adj == fc.pos || adj.x < 0 || adj.x >= m_local.width ||
                                adj.y < 0 || adj.y >= m_local.height)
                                continue;
                            if (eGridPtr != nullptr && !tileEnterable(*eGridPtr, adj))
                                continue;
                            if (imminentStrike && le.info->move > 0 &&
                                !canEnemyReachFiringSquare(le.info->ki, le.pos, adj, le.info->move, occFriendlyGen))
                                continue;
                            adjMask |= static_cast<std::uint8_t>(1u << dirIdx);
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
                const MilliFunds netEnemyTrade = uLoss - maxCoverRetaliation;
                if (netEnemyTrade <= 0)
                    continue;
                const std::int32_t effFt = imminentStrike ? 1 : 2;
                const double share = remFriendlyCap[fi] > 0
                    ? std::min(1.0, static_cast<double>(netEnemyTrade) / static_cast<double>(remFriendlyCap[fi]))
                    : 1.0;
                const std::int64_t cap = std::clamp<std::int64_t>(
                    std::llround(share * static_cast<double>(BIPARTITE_FLOW_SCALE)), 1, BIPARTITE_FLOW_SCALE);
                const MilliFunds unitProfitFull = (remFriendlyCap[fi] * (horizon - effFt)) / horizon;
                if (unitProfitFull > 0)
                    enemyFlowArcs.push_back({ei, fi, cap, unitProfitFull});
            }
        }
        const MilliFunds dEnemy = solveMaxWeightBipartiteFlow(enemyCount, friendlyCount, enemyFlowArcs).totalProfit;
        return dOurs - dEnemy;
    }

    bool UnifiedTeamEvaluator::isOnlyHitByDeterred(const ReplyPassEvaluation & eval, int targetKi,
                             std::span<const int> deterredShooters, double & preDeterredHpOut) const
    {
        if (deterredShooters.empty())
            return false;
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
                    const int moveB = minR > 1 ? 0 : rawM;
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
                    const int moveB = minR > 1 ? 0 : rawM;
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
            const int moveB = minR > 1 ? 0 : std::max(0, ep.movement);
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
                        blocked[n] = 1;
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
                        const int mb = fc.strikeRange > 1 ? 0 : fc.rawMove;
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
                if (d.strikeRange == 1)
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
                        effFc.moveBudget = effFc.strikeRange > 1 ? 0 : effFc.rawMove;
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
            if (!anyUncoveredHit) continue;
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
        for (const auto & actor : eval.actors)
        {
            if (actor.stockRow == NO_STOCK_ROW)
                continue;
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            if (!isTransportLoadBundle(cand.source.bundle))
                continue;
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
            for (const auto & member : m_problem.actors())
            {
                if (member.knowledgeUnitIndex == killedKi)
                {
                    row = member.stockRow;
                    break;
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
        SeqStockCacheKey fastKey{key, blocked};
        if (m_fast)
        {
            if (const auto it = m_fast->seqStockCache.find(fastKey); it != m_fast->seqStockCache.end())
                return it->second;
        }
        else if (const auto it = m_seqStockCache.find(std::pair{key, blocked}); it != m_seqStockCache.end())
        {
            return it->second;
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
                MilliFunds stockNet = owned.owned;
                if (RelativeStockDetail::checkedAdd(stockNet, floor.floor) &&
                    RelativeStockDetail::checkedSubtract(stockNet, m_stockContext.enemyOptimum()))
                {
                    MilliFunds value = scalePaybackToRelevanceHorizon(stockNet, h);
                    if (RelativeStockDetail::checkedAdd(value, expansionGain))
                    {
                        if (m_fast)
                            m_fast->seqStockCache.emplace(std::move(fastKey), value);
                        else
                            m_seqStockCache.emplace(std::pair{key, blocked}, value);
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
        std::map<std::pair<std::int32_t, std::int32_t>, std::int32_t> witnessTurnByTile;
        if (floor != nullptr && floor->status == ReplyStockStatus::Valid && m_stockContext.valid())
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
            for (std::size_t n = 0; n < m_stockContext.nodeCount(); ++n)
            {
                if (m_stockContext.nodeTile(n) == tile)
                    return n < blocked.size() && blocked[n] != 0;
            }
            return false;
        };

        const auto isTileOccupiedByEnemy = [&](TilePoint tile) {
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
            if (const auto wIt = witnessTurnByTile.find(std::pair{tile.x, tile.y});
                wIt != witnessTurnByTile.end())
            {
                bestOwnTurn = wIt->second;
            }
            else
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
                    if (cand.capture.has_value() && cand.destination == tile)
                    {
                        const int carried = (cand.destination == cand.origin ? known.capturePoints : 0) + known.captureRate;
                        if (carried >= capPts)
                        {
                            bestOwnTurn = 0;
                            bestCapperKi = ki;
                            break;
                        }
                        if (nextRate > 0)
                        {
                            const int remTurns = (capPts - carried + nextRate - 1) / nextRate;
                            if (remTurns < bestOwnTurn)
                            {
                                bestOwnTurn = remTurns;
                                bestCapperKi = ki;
                            }
                        }
                        continue;
                    }
                    // When a valid sequential floor omitted this tile, never hallucinate a speculative multi-turn HQ/site route.
                    if (hasValidFloor)
                        continue;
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

    MilliFunds UnifiedTeamEvaluator::computeProductionOpenSiteValue(const ReplyPassEvaluation & eval) const
    {
        if (m_productionModel == nullptr || !m_productionModel->valid() ||
            (m_friendlyFactories.empty() && m_enemyFactories.empty()))
            return 0;

        std::vector<TilePoint> occupied;
        std::vector<TilePoint> friendlySurviving;
        occupied.reserve(m_local.units.size());
        friendlySurviving.reserve(m_local.units.size());
        std::vector<std::uint8_t> actorKiSeen(m_local.units.size(), 0);
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            if (ki >= 0 && ki < static_cast<int>(actorKiSeen.size()))
                actorKiSeen[static_cast<std::size_t>(ki)] = 1;
            if (actor.stepsAfterReply <= 0)
                continue;
            const TilePoint dest = member.candidates[static_cast<std::size_t>(actor.candidateIndex)].destination;
            occupied.push_back(dest);
            friendlySurviving.push_back(dest);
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
                RelativeStockDetail::checkedAdd(totalVal, m_productionModel->enemySiteBlockDenial(enemySite));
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
                directCounter = knownF.hasWeapons && knownF.canMoveAndFire && knownF.minRange <= 1;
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

        std::vector<EnemyUnitState> enemies;
        std::vector<TilePoint> enemyTiles;
        for (int e = 0; e < static_cast<int>(m_local.units.size()); ++e)
        {
            const auto & ep = m_local.units[static_cast<std::size_t>(e)];
            if (!ep.present || !ep.enemy)
                continue;
            const bool deterred = !deterredShooters.empty() &&
                std::ranges::find(deterredShooters, e) != deterredShooters.end();
            double hpE = ep.realHp >= 0.0
                ? ep.realHp
                : static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(e)].hpRounded);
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
            if (hpE <= 0.0)
                continue;
            const TilePoint pos = (!deterred && e < static_cast<int>(eval.combatLocations.size()) &&
                                   eval.combatLocations[static_cast<std::size_t>(e)] != INVALID_TILE)
                ? eval.combatLocations[static_cast<std::size_t>(e)]
                : ep.tile;
            if (pos == INVALID_TILE)
                continue;
            const bool fired = !deterred && std::ranges::any_of(eval.shots, [&](const ReplyPassShot & s) {
                return s.shooterIndex == e;
            });
            MilliFunds shotNet = 0;
            if (!deterred)
            {
                for (const ReplyPassShot & s : eval.shots)
                {
                    if (s.shooterIndex == e)
                        shotNet += std::max<MilliFunds>(0, s.targetCapital - s.counterCapital);
                }
            }
            const int minR = (e < static_cast<int>(m_knowledge.units().size()))
                ? std::max(1, m_knowledge.units()[static_cast<std::size_t>(e)].minRange)
                : 1;
            enemyTiles.push_back(pos);
            enemies.push_back({e, pos, hpE, std::max(0, ep.movement), pawnTravelGrid(ep), minR,
                               ep.replacementCost, fired, deterred, false, shotNet});
        }
        if (enemies.empty())
            return out;

        const std::uint32_t occFriendlyGen = nextOccFriendlyGen();
        const std::uint32_t occEnemyGen = nextOccEnemyGen();
        for (const auto & f : friendlies)
        {
            if (f.pos.x >= 0 && f.pos.x < m_local.width && f.pos.y >= 0 && f.pos.y < m_local.height)
            {
                const std::size_t cIdx = static_cast<std::size_t>(f.pos.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(f.pos.x);
                m_occFriendlyGen[cIdx] = occFriendlyGen;
                m_occFriendlyKi[cIdx] = f.ki;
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
        for (const auto & en : enemies)
        {
            if (en.pos.x >= 0 && en.pos.x < m_local.width && en.pos.y >= 0 && en.pos.y < m_local.height)
            {
                const std::size_t cIdx = static_cast<std::size_t>(en.pos.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(en.pos.x);
                m_occEnemyGen[cIdx] = occEnemyGen;
                m_occEnemyKi[cIdx] = en.ki;
            }
        }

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

        // Any mobile enemy adjacent to a friendly can move aside rather than shield behind its greedy E0 shot.
        for (auto & blocker : enemies)
        {
            if (blocker.move <= 0)
                continue;
            const bool adjacentToFriendly = std::ranges::any_of(friendlies, [&](const FriendlyVictim & f) {
                return manhattanDistance(blocker.pos, f.pos) == 1;
            });
            if (!adjacentToFriendly)
                continue;
            blocker.canVacate = enemyCanStepAside(blocker);
        }

        const auto attackerCanReachTile = [&](const EnemyUnitState & att, TilePoint goal,
                                              TilePoint ignoredFriendly) {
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
                for (std::size_t fi = 0; fi < friendlies.size(); ++fi)
                {
                    const auto & victim = friendlies[fi];
                    if (manhattanDistance(blocker.pos, victim.pos) != 1)
                        continue;
                    for (std::size_t ei = 0; ei < enemies.size(); ++ei)
                    {
                        if (ei == bi)
                            continue;
                        const auto & att = enemies[ei];
                        if (att.firedInE0 || att.deterred || att.minRange > 1 || att.move <= 0 || att.pos == blocker.pos)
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
                }
            }
        }

        // Case 2a: Friendly unit already died in E0, opening its tile for an unspent direct enemy attacker.
        for (const TilePoint deadTile : deadFriendlyTiles)
        {
            for (std::size_t fi = 0; fi < friendlies.size(); ++fi)
            {
                const auto & victim = friendlies[fi];
                if (manhattanDistance(deadTile, victim.pos) != 1)
                    continue;
                for (std::size_t ei = 0; ei < enemies.size(); ++ei)
                {
                    const auto & att = enemies[ei];
                    if (att.firedInE0 || att.deterred || att.minRange > 1 || att.move <= 0)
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
            }
        }

        // Case 2b: Mirrored 1-to-3 unit enemy wallbreak across up to 3 clear adjacent spaces, opening screen.pos.
        if (enemies.size() >= 2)
        {
            for (std::size_t si = 0; si < friendlies.size(); ++si)
            {
                const auto & screen = friendlies[si];
                const bool shieldsAnother = std::ranges::any_of(friendlies, [&](const FriendlyVictim & v) {
                    return v.pos != screen.pos && manhattanDistance(screen.pos, v.pos) == 1;
                });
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
                    if (killer.minRange > 1)
                    {
                        const int dist = manhattanDistance(killer.pos, screen.pos);
                        if (dist >= killer.minRange && dist <= maxR)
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
                            for (std::size_t oi = 0; oi < enemies.size(); ++oi)
                            {
                                if (oi != ki && enemies[oi].pos == adj)
                                {
                                    occIdx = oi;
                                    break;
                                }
                            }
                            if (occIdx != std::numeric_limits<std::size_t>::max() &&
                                !enemyCanStepAside(enemies[occIdx]))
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
                for (const auto & ko : killerOpts)
                {
                    if (std::ranges::find(uniqueKillers, ko.enemyIdx) == uniqueKillers.end())
                        uniqueKillers.push_back(ko.enemyIdx);
                }
                std::stable_sort(uniqueKillers.begin(), uniqueKillers.end(), [&](std::size_t a, std::size_t b) {
                    double da = 0.0, db = 0.0;
                    for (const auto & ko : killerOpts)
                    {
                        if (ko.enemyIdx == a) da = std::max(da, ko.maxHitHp);
                        if (ko.enemyIdx == b) db = std::max(db, ko.maxHitHp);
                    }
                    return da > db;
                });
                constexpr std::size_t MAX_MIRROR_KILLER_POOL = 6;
                if (uniqueKillers.size() > MAX_MIRROR_KILLER_POOL)
                    uniqueKillers.resize(MAX_MIRROR_KILLER_POOL);

                // Find cheapest 1..3 enemy wallbreak combo (distinct clear adjacent tiles) excluding breakthrough attacker ei.
                const auto findBestEnemyWallbreak = [&](std::size_t excludeAttIdx,
                                                        std::array<std::size_t, MAX_WALLBREAK_ENEMY_KILLERS> & outKillers,
                                                        std::size_t & outCount,
                                                        std::size_t & outOccIdx,
                                                        MilliFunds & outCostOffset) -> bool {
                    bool found = false;
                    MilliFunds bestCost = std::numeric_limits<MilliFunds>::max();
                    std::array<std::size_t, MAX_WALLBREAK_ENEMY_KILLERS> curKillers{};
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
                                if (ko.occIdx == excludeAttIdx)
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
                                if (screen.directCounter && kEnemy.minRange <= 1 && afterS > 0.0)
                                {
                                    const double cBase = maxWeaponBaseDamage(screen.ki, kEnemy.ki, 1);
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

                const MilliFunds screenLoss = combatCapitalLoss(screen.cost, screen.hp, 0.0);
                for (std::size_t fi = 0; fi < friendlies.size(); ++fi)
                {
                    if (fi == si)
                        continue;
                    const auto & victim = friendlies[fi];
                    if (manhattanDistance(screen.pos, victim.pos) != 1)
                        continue;
                    for (std::size_t ei = 0; ei < enemies.size(); ++ei)
                    {
                        const auto & att = enemies[ei];
                        if (att.firedInE0 || att.deterred || att.minRange > 1 || att.move <= 0)
                            continue;
                        if (!attackerCanReachTile(att, screen.pos, screen.pos))
                            continue;
                        std::array<std::size_t, MAX_WALLBREAK_ENEMY_KILLERS> kIds{
                            std::numeric_limits<std::size_t>::max(),
                            std::numeric_limits<std::size_t>::max(),
                            std::numeric_limits<std::size_t>::max()};
                        std::size_t kCnt = 0;
                        std::size_t kOcc = std::numeric_limits<std::size_t>::max();
                        MilliFunds kCost = 0;
                        if (!findBestEnemyWallbreak(ei, kIds, kCnt, kOcc, kCost))
                            continue;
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
            if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                hp = it->second;
            if (hp <= 0.0) continue;
            if (member.stockRow == NO_STOCK_ROW)
            {
                const int minR = std::max(1, knownF.minRange);
                const int maxR = std::max(1, knownF.maxRange);
                const int moveB = minR > 1 ? 0 : std::max(0, fp.movement);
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
                const bool nearEnemyFactory = m_productionModel != nullptr &&
                    std::ranges::any_of(m_enemyFactories, [&](TilePoint f) {
                        const auto counter = m_productionModel->bestEnemyCounterFromSite(f, ki);
                        if (!counter)
                            return false;
                        const int cMove = counter->canMoveAndFire ? counter->movementPoints : 0;
                        return canSpawnReachAttack(
                            counter->gridId, cMove, counter->minRange, counter->maxRange,
                            f, cand.destination);
                    });
                const bool repositionedIndirect = knownF.minRange > 1 && cand.destination != cand.origin;
                if (nearEnemyFactory || repositionedIndirect)
                    victims.push_back({ki, cand.destination, hp, actor.stepsAfterReply, false});
            }
        }
        for (const auto & obs : m_local.observedDefenders)
        {
            const int ki = obs.knowledgeIndex;
            if (std::ranges::find(vacateKills, ki) != vacateKills.end()) continue;
            const auto it = eval.realAfterReply.find(ki);
            if (it == eval.realAfterReply.end() || it->second <= 0.0)
                continue;
            if (ki < 0 || ki >= static_cast<int>(m_local.units.size()) ||
                ki >= static_cast<int>(m_knowledge.units().size()))
                continue;
            friendlyOccupied.emplace_back(ki, obs.tile);
            const auto & fp = m_local.units[static_cast<std::size_t>(ki)];
            const auto & knownObs = m_knowledge.units()[static_cast<std::size_t>(ki)];
            if (obs.stockRow == NO_STOCK_ROW)
            {
                const int minR = std::max(1, knownObs.minRange);
                const int maxR = std::max(1, knownObs.maxRange);
                const int moveB = minR > 1 ? 0 : std::max(0, fp.movement);
                friendlyCover.push_back({ki, obs.tile, it->second, moveB, minR, maxR, fp.replacementCost});
            }
            const int beforeSteps = obs.facts ? ceilHpSteps(obs.facts->actorRealHp) : knownObs.hpRounded;
            const int afterSteps = ceilHpSteps(it->second);
            if (afterSteps < beforeSteps)
                victims.push_back({ki, obs.tile, it->second, afterSteps, true});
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
            if (const auto it = eval.enemyReplyHp.find(e); it != eval.enemyReplyHp.end())
                hpE = static_cast<double>(it->second);
            else if (const auto itOwn = eval.enemyAfterOwn.find(e); itOwn != eval.enemyAfterOwn.end())
                hpE = static_cast<double>(itOwn->second);
            if (hpE <= 0.0) continue;
            const bool firedE0 = std::ranges::any_of(eval.shots, [&](const ReplyPassShot & s) {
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
            const int oneTurnMove = minR > 1 ? 0 : moveE;
            const int damagedMove = minR > 1 ? (firedE0 ? 0 : moveE) : oneTurnMove;
            threats.push_back({e, posE, hpE, damagedMove, oneTurnMove, minR, maxR,
                               ep.capper, ep.replacementCost});
        }
        if (threats.empty()) return 0;

        std::vector<TilePoint> openEnemyFactories;
        for (const TilePoint f : m_enemyFactories)
        {
            const bool busy =
                std::ranges::any_of(enemyTiles, [&](TilePoint t) { return t == f; }) ||
                std::ranges::any_of(friendlyOccupied, [&](const auto & ft) { return ft.second == f; });
            if (!busy) openEnemyFactories.push_back(f);
        }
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
            if (fc.strikeRange == 1 && th.strikeRange == 1 && thAfter > 0.0)
            {
                const double cB = maxWeaponBaseDamage(th.ki, fc.ki, 1);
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
        std::vector<std::uint8_t> fcDetersTh(fcCount * thCount, 0);
        for (std::size_t fci = 0; fci < fcCount; ++fci)
        {
            for (std::size_t ti = 0; ti < thCount; ++ti)
            {
                if (coverDetersThreat(friendlyCover[fci], threats[ti]))
                    fcDetersTh[fci * thCount + ti] = 1;
            }
        }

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
        std::vector<ShotPlan> shotsAtQ;
        std::vector<std::size_t> usedHere;
        std::vector<std::size_t> bestUsedThreats;
        MilliFunds totalTrapLoss = 0;
        const auto isThreatCoveredAt = [&](std::size_t fci, std::size_t ti, int victimKi, TilePoint q,
                                           const EnemyThreat & th, int moveB, std::uint8_t adjMask,
                                           TilePoint ignoredFriendly) -> bool {
            if (fcDetersTh[fci * thCount + ti] == 0)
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
            // Exact zero-loss fast probe from furthest escape tiles first (0 is global minimum with empty usedThreats).
            bool foundZeroEscape = false;
            for (auto it = m_escapeTilesScratch.rbegin(); it != m_escapeTilesScratch.rend(); ++it)
            {
                const TilePoint q = *it;
                const TilePoint ignoredFriendly = q != v.tile ? v.tile : INVALID_TILE;
                bool anyUncoveredThreat = false;
                for (std::size_t ti = 0; ti < threats.size(); ++ti)
                {
                    if (threatSpent[ti] != 0)
                        continue;
                    const auto & th = threats[ti];
                    const double baseDmg = maxWeaponBaseDamage(th.ki, v.ki, th.strikeRange);
                    if (baseDmg <= 0.0)
                        continue;
                    const int moveB = v.damaged ? th.damagedMove : th.oneTurnMove;
                    std::uint8_t probeAdjMask = 0;
                    bool reaches = false;
                    if (th.strikeRange == 1)
                    {
                        for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                        {
                            const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                            const TilePoint adj{q.x + step.dx, q.y + step.dy};
                            if (canEnemyReachFiringSquare(th.ki, th.pos, adj, moveB, occFriendlyGen, ignoredFriendly))
                                probeAdjMask |= static_cast<std::uint8_t>(1u << dirIdx);
                        }
                        reaches = probeAdjMask != 0;
                    }
                    else
                    {
                        reaches = canEnemyReachAttackOccupied(
                            th.ki, th.pos, q, moveB, th.strikeRange, th.maxRange, occFriendlyGen, ignoredFriendly);
                    }
                    if (!reaches)
                        continue;
                    if (q != v.tile || !v.damaged)
                    {
                        bool covered = false;
                        for (std::size_t fci = 0; fci < fcCount; ++fci)
                        {
                            if (isThreatCoveredAt(fci, ti, v.ki, q, th, moveB, probeAdjMask, ignoredFriendly))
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
                for (std::size_t ti = 0; ti < threats.size(); ++ti)
                {
                    if (threatSpent[ti] != 0)
                        continue;
                    const auto & th = threats[ti];
                    const double baseDmg = maxWeaponBaseDamage(th.ki, v.ki, th.strikeRange);
                    if (baseDmg <= 0.0) continue;
                    const int moveB = v.damaged ? th.damagedMove : th.oneTurnMove;
                    std::uint8_t adjMask = 0;
                    if (th.strikeRange == 1)
                    {
                        for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                        {
                            const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                            const TilePoint adj{q.x + step.dx, q.y + step.dy};
                            if (canEnemyReachFiringSquare(th.ki, th.pos, adj, moveB, occFriendlyGen, ignoredFriendly))
                                adjMask |= static_cast<std::uint8_t>(1u << dirIdx);
                        }
                        if (adjMask == 0)
                            continue;
                    }
                    else if (!canEnemyReachAttackOccupied(th.ki, th.pos, q, moveB, th.strikeRange, th.maxRange,
                                                          occFriendlyGen, ignoredFriendly))
                    {
                        continue;
                    }
                    if (v.damaged && q != v.tile)
                    {
                        bool coveredByFriendly = false;
                        for (std::size_t fci = 0; fci < fcCount; ++fci)
                        {
                            if (isThreatCoveredAt(fci, ti, v.ki, q, th, moveB, adjMask, ignoredFriendly))
                            {
                                coveredByFriendly = true;
                                break;
                            }
                        }
                        if (coveredByFriendly) continue;
                    }
                    if (!th.capper) hasCombatUnitThreat = true;
                    const double cBase = th.strikeRange == 1 ? maxWeaponBaseDamage(v.ki, th.ki, 1) : 0.0;
                    shotsAtQ.push_back({ti, baseDmg, th.hp, cBase, th.strikeRange, th.cost, th.ki, adjMask});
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
                    for (const TilePoint f : openEnemyFactories)
                    {
                        const auto counter = m_productionModel->bestEnemyCounterFromSite(f, v.ki);
                        if (!counter || counter->baseDamageVsFriendly <= 0.0)
                            continue;
                        const int cMove = counter->canMoveAndFire ? counter->movementPoints : 0;
                        std::uint8_t cAdjMask = 0;
                        if (counter->minRange == 1)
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
                        const bool reachesQ = counter->minRange == 1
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
                    if (sp.strikeRange == 1)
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
                    if (sp.strikeRange == 1 && afterU > 0.0 && sp.counterBase > 0.0)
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
        std::map<int, double> finalEnemyHp;
        for (const auto & actor : eval.actors)
        {
            if (actor.ownShot.target == NO_UNIT || isTerrainTargetId(actor.ownShot.target)) continue;
            const int targetKi = actor.ownShot.target;
            auto [it, inserted] = finalEnemyHp.emplace(targetKi, actor.ownShot.targetAfter);
            if (!inserted)
                it->second = std::min(it->second, actor.ownShot.targetAfter);
        }
        const int horizon = m_stockField.horizonTurns();
        const int capPts = m_stockField.capturePointsToCapture();
        const auto isKilledInF0 = [&](int ki) {
            const auto it = finalEnemyHp.find(ki);
            return it != finalEnemyHp.end() && it->second <= 0.0;
        };
        // Bound killed-capper interrupt delay by the fastest surviving backup capper or factory replacement.
        const auto boundedKillInterruptCredit = [&](int targetKi, const OpenCaptureInterruptInfo & raw) -> MilliFunds {
            if (raw.delayCredit <= 0 || targetKi < 0 ||
                targetKi >= static_cast<int>(m_knowledge.units().size()))
                return raw.delayCredit;
            const auto prop = std::ranges::find_if(m_properties, [&](const PropertyFacts & p) {
                return p.capturable && p.capturerIndex == targetKi && p.capturePoints > 0;
            });
            if (prop == m_properties.end()) return raw.delayCredit;
            const int slot = m_stockField.columnSlotAt({prop->x, prop->y});
            if (slot == NO_STOCK_COLUMN) return raw.delayCredit;
            const auto & killedUnit = m_knowledge.units()[static_cast<std::size_t>(targetKi)];
            const int beforeTurns = static_cast<int>(widenedCaptureTurns(
                prop->capturePoints, killedUnit.captureRate, capPts));
            int bestReplaceFinish = std::numeric_limits<int>::max();
            const TilePoint propTile{prop->x, prop->y};
            for (int e = 0; e < static_cast<int>(m_local.units.size()); ++e)
            {
                if (e == targetKi || isKilledInF0(e)) continue;
                const auto & ep = m_local.units[static_cast<std::size_t>(e)];
                if (!ep.present || !ep.enemy || !ep.capper) continue;
                const auto & knownE = m_knowledge.units()[static_cast<std::size_t>(e)];
                if (knownE.captureRate <= 0 || knownE.movementPoints <= 0) continue;
                const int dist = gridMoveCostForUnit(e, ep.tile, propTile);
                const int arriveTurns = (dist + knownE.movementPoints - 1) / knownE.movementPoints;
                const int capTurns = (capPts + knownE.captureRate - 1) / knownE.captureRate;
                bestReplaceFinish = std::min(bestReplaceFinish, arriveTurns + capTurns);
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
                if (viableCapper)
                {
                    if (capturing)
                        killedCapturingEnemies.push_back(targetKi);
                    else
                        killedRoamingCappers.push_back(targetKi);
                }
                RelativeStockDetail::checkedAdd(
                    killedInterruptFloor, boundedKillInterruptCredit(targetKi, interrupt));
                // Also mirror strategic capture denial when killing an enemy capturing a Com Tower, Power Plant, or production site.
                if (capturing && m_productionModel != nullptr && m_productionModel->valid())
                {
                    const auto prop = std::ranges::find_if(m_properties, [&](const PropertyFacts & p) {
                        return p.capturable && p.capturerIndex == targetKi && p.capturePoints > 0;
                    });
                    if (prop != m_properties.end())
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
                if (m_productionModel != nullptr && m_productionModel->valid() &&
                    targetKi >= 0 && targetKi < static_cast<int>(m_knowledge.units().size()))
                {
                    const auto & ku = m_knowledge.units()[static_cast<std::size_t>(targetKi)];
                    if (ku.capturePoints > 0 && ku.captureRate > 0)
                    {
                        const auto prop = std::ranges::find_if(m_properties, [&](const PropertyFacts & p) {
                            return p.capturable && p.capturerIndex == targetKi && p.capturePoints > 0;
                        });
                        if (prop != m_properties.end())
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
            }
        }
        // Active capturing enemies use exact stock loss; non-capturing enemies use exact neutral-race delay only.
        MilliFunds killedStockLoss = m_stockField.enemyStockLoss(killedCapturingEnemies);
        MilliFunds roamingDenialCredit = 0;
        if (!killedRoamingCappers.empty() && !m_unownedNeutralProperties.empty())
        {
            std::vector<TilePoint> claimedProps;
            for (const std::int32_t killedKi : killedRoamingCappers)
            {
                const auto & ku = m_knowledge.units()[static_cast<std::size_t>(killedKi)];
                const int moveE = std::max(1, ku.movementPoints);
                TilePoint bestProp = INVALID_TILE;
                MilliFunds bestCredit = 0;
                for (const TilePoint propTile : m_unownedNeutralProperties)
                {
                    if (std::ranges::find(claimedProps, propTile) != claimedProps.end())
                        continue;
                    const int killDist = gridMoveCostForUnit(killedKi, {ku.x, ku.y}, propTile);
                    if (killDist >= UNIFIED_UNREACHABLE_COST)
                        continue;
                    const int killArrive = (killDist + moveE - 1) / moveE;
                    if (killArrive >= horizon)
                        continue;
                    int replaceArrive = std::numeric_limits<int>::max();
                    for (int e = 0; e < static_cast<int>(m_local.units.size()); ++e)
                    {
                        if (e == killedKi || isKilledInF0(e) ||
                            std::ranges::find(killedRoamingCappers, e) != killedRoamingCappers.end())
                            continue;
                        const auto & ep = m_local.units[static_cast<std::size_t>(e)];
                        if (!ep.present || !ep.enemy || !ep.capper) continue;
                        const int eMove = std::max(1, ep.movement);
                        const int dist = gridMoveCostForUnit(e, ep.tile, propTile);
                        if (dist < UNIFIED_UNREACHABLE_COST)
                            replaceArrive = std::min(replaceArrive, (dist + eMove - 1) / eMove);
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
                    const MilliFunds propCredit = static_cast<MilliFunds>(delay) * propertyOneTurnSwingAt(propTile);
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
        MilliFunds total = std::max(killedStockLoss, killedInterruptFloor);
        RelativeStockDetail::checkedAdd(total, roamingDenialCredit);
        RelativeStockDetail::checkedAdd(total, woundedInterruptCredit);
        // Credit exact capture delay when an active enemy capper shoots instead of capturing on E0.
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
            const auto replyHpIt = eval.enemyReplyHp.find(e);
            const double afterHp = replyHpIt != eval.enemyReplyHp.end()
                ? static_cast<double>(replyHpIt->second)
                : static_cast<double>(knownE.hpRounded);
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
        const MobilityCostGrid & grid, std::span<const TilePoint> targets, int minRange, int maxRange) const
    {
        const std::size_t cellCount = static_cast<std::size_t>(m_local.width) * static_cast<std::size_t>(m_local.height);
        std::vector<std::int32_t> dist(cellCount, std::numeric_limits<std::int32_t>::max());
        if (targets.empty() || m_local.width <= 0 || m_local.height <= 0)
            return dist;
        const auto idxOf = [&](TilePoint t) {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_local.width) + static_cast<std::size_t>(t.x);
        };
        using Node = std::pair<std::int32_t, TilePoint>;
        const auto cmp = [](const Node & a, const Node & b) { return a.first > b.first; };
        std::priority_queue<Node, std::vector<Node>, decltype(cmp)> pq(cmp);
        for (const TilePoint t : targets)
        {
            if (!grid.onGrid(t.x, t.y)) continue;
            if (minRange == 0)
            {
                if (dist[idxOf(t)] > 0)
                {
                    dist[idxOf(t)] = 0;
                    pq.push({0, t});
                }
            }
            if (maxRange >= 1)
            {
                const int x0 = std::max(0, t.x - maxRange);
                const int x1 = std::min(m_local.width - 1, t.x + maxRange);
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
                            pq.push({0, p});
                        }
                    }
                }
            }
        }
        while (!pq.empty())
        {
            const auto [d, cur] = pq.top();
            pq.pop();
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
                    pq.push({nd, prev});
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
        return buildReversePathDistancesOnGrid(m_local.grids[static_cast<std::size_t>(gridId)], targets, minRange, maxRange);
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
        const PathDistKey key{effGrid, target.x, target.y, effMin, effMax};
        auto it = m_indirectTilePathCache.find(key);
        if (it == m_indirectTilePathCache.end())
        {
            it = m_indirectTilePathCache.emplace(
                key, buildReversePathDistances(effGrid, std::span<const TilePoint>(&target, 1), effMin, effMax)).first;
        }
        const std::size_t idx = static_cast<std::size_t>(from.y) * static_cast<std::size_t>(m_local.width) +
            static_cast<std::size_t>(from.x);
        return idx < it->second.size() && it->second[idx] <= moveBudget;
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
                std::map<int, std::vector<std::int32_t>> closedCache;
                std::map<int, std::vector<std::int32_t>> openCache;
                for (const auto & cap : cappers)
                {
                    auto & cField = closedCache[cap.gridId];
                    if (cField.empty())
                        cField = buildReversePathDistances(cap.gridId, std::span<const TilePoint>(&pInfo.tile, 1), 0, 0);
                    const int cd = distAt(cField, cap.origin);
                    if (cd < std::numeric_limits<std::int32_t>::max())
                        closedBestTurns = std::min(closedBestTurns, (cd + cap.move - 1) / cap.move + cap.capTurns);

                    auto & oField = openCache[cap.gridId];
                    if (oField.empty())
                        oField = buildReversePathDistancesOnGrid(
                            getOpenGrid(cap.gridId), std::span<const TilePoint>(&pInfo.tile, 1), 0, 0);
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
                    const auto closedField = buildReversePathDistances(
                        att.gridId, std::span<const TilePoint>(&eTile, 1), att.minR, att.maxR);
                    const int cd = distAt(closedField, att.origin);
                    if (cd < std::numeric_limits<std::int32_t>::max())
                        closedEnemyTurns = std::min(closedEnemyTurns, (cd + att.move - 1) / att.move);
                    const auto openField = buildReversePathDistancesOnGrid(
                        getOpenGrid(att.gridId), std::span<const TilePoint>(&eTile, 1), att.minR, att.maxR);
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
        std::map<int, std::int32_t> dealtByTarget;
        for (const auto & actor : eval.actors)
        {
            if (!isTerrainTargetId(actor.ownShot.target)) continue;
            const std::int32_t dealt = std::max<std::int32_t>(
                0, ceilHpSteps(actor.ownShot.targetBefore) - ceilHpSteps(actor.ownShot.targetAfter));
            if (dealt > 0)
                dealtByTarget[actor.ownShot.target] += dealt;
        }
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
        bool anyActiveHazard = false;
        for (const auto & bt : m_local.breakableTerrains)
        {
            if (bt.hazardActiveE0 && bt.hazardDamageSteps > 0 && !bt.hazardTiles.empty())
            {
                anyActiveHazard = true;
                break;
            }
        }
        if (anyActiveHazard)
        {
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
                int steps = ki < static_cast<int>(m_knowledge.units().size())
                    ? m_knowledge.units()[static_cast<std::size_t>(ki)].hpRounded : UNIT_HP_STEPS;
                if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                    steps = ceilHpSteps(it->second);
                if (steps > 0)
                    survivingFriendlies.emplace_back(p.tile, p.replacementCost, steps);
            }
            for (const auto & bt : m_local.breakableTerrains)
            {
                if (!bt.hazardActiveE0 || bt.hazardDamageSteps <= 0 || bt.hazardTiles.empty())
                    continue;
                if (bt.hpSteps > 0)
                {
                    const int tid = encodeTerrainTargetId(bt.tile);
                    if (const auto it = dealtByTarget.find(tid); it != dealtByTarget.end() && it->second >= bt.hpSteps)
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
            if (minR > 1)
            {
                const PathDistKey key{gridId, target.x, target.y, minR, maxR};
                auto it = m_indirectTilePathCache.find(key);
                if (it == m_indirectTilePathCache.end())
                    it = m_indirectTilePathCache.emplace(
                        key, buildReversePathDistances(gridId, std::span<const TilePoint>(&target, 1), minR, maxR)).first;
                return idx < it->second.size() ? it->second[idx] : std::numeric_limits<std::int32_t>::max();
            }
            const PathDistKey key{gridId, target.x, target.y, 1, 1};
            auto it = m_tilePathDistCache.find(key);
            if (it == m_tilePathDistCache.end())
                it = m_tilePathDistCache.emplace(
                    key, buildReversePathDistances(gridId, std::span<const TilePoint>(&target, 1), 1, 1)).first;
            return idx < it->second.size() ? it->second[idx] : std::numeric_limits<std::int32_t>::max();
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
            fTmpl.canMoveAndFire = minR <= 1;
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
                eu.canMoveAndFire = eMinR <= 1;
                eu.minRange = eMinR;
                eu.maxRange = eMaxR;
                const double scaledDmg = baseDmg * (router.hp / UNIFIED_PROD_FULL_HP);
                const double retDmg = (fTmpl.canMoveAndFire && eu.canMoveAndFire)
                    ? std::max(0.0, maxWeaponBaseDamage(eKi, ki, 1))
                    : 0.0;
                const double netTrade = UnifiedProductionModel::firstStrikeNetTrade(fTmpl, eu, scaledDmg, retDmg);
                router.netTradeVsEnemy[ei] = netTrade;
                const double eStrike = std::max(0.0, maxWeaponBaseDamage(eKi, ki, eMinR));
                const double fCounter = (fTmpl.canMoveAndFire && eu.canMoveAndFire)
                    ? std::max(0.0, maxWeaponBaseDamage(ki, eKi, 1))
                    : 0.0;
                const double threat = UnifiedProductionModel::enemyFirstStrikeNetThreat(fTmpl, eu, eStrike, fCounter);
                if (netTrade > 0.0 && (netTrade >= threat || minR > 1))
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
                std::size_t bestEi = reachablePool.front().first;
                double bestPriority = -std::numeric_limits<double>::infinity();
                const bool hasUncoveredInPool = std::ranges::any_of(reachablePool, [&](const auto & pair) {
                    return std::max(0.0, 1.0 - std::max(0.0, frontCoverage[pair.first])) > 0.0;
                });
                for (const auto & [ei, closedDist] : reachablePool)
                {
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
                if (!otherFronts.empty() && UNIFIED_MAX_FRONT_ANCHORS > 1)
                {
                    std::stable_sort(otherFronts.begin(), otherFronts.end(), [](const auto & a, const auto & b) {
                        return a.first > b.first;
                    });
                    std::vector<TilePoint> altAnchors;
                    altAnchors.reserve(UNIFIED_MAX_FRONT_ANCHORS - 1);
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
        const ReplyPassEvaluation & eval, std::span<const int> vacateKills) const
    {
        if (m_ownCapturableProperties.empty() || m_local.width <= 0 || m_local.height <= 0 ||
            (!m_local.weapon && !m_local.weaponSlots))
            return {true, 0};
        const std::int32_t capPts = m_stockField.capturePointsToCapture();
        const std::int32_t horizon = m_stockField.horizonTurns();
        if (horizon <= 1) return {true, 0};

        struct FriendlyResponder
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            int moveBudget{0};
            int strikeRange{1};
            int maxRange{1};
            MilliFunds cost{0};
        };
        std::vector<std::pair<int, TilePoint>> friendlyOccupied;
        std::vector<FriendlyResponder> responders;
        std::vector<std::uint8_t> actorKiSeen(m_local.units.size(), 0);
        const auto addFriendlyResponder = [&](int ki, TilePoint pos, double hpF) {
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
            const int moveB = minR > 1 ? 0 : std::max(0, fp.movement);
            responders.push_back({ki, pos, hpF, moveB, minR, maxR, fp.replacementCost});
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
            if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                hpF = it->second;
            addFriendlyResponder(ki, cand.destination, hpF);
        }
        for (int ki = 0; ki < static_cast<int>(m_local.units.size()); ++ki)
        {
            if (actorKiSeen[static_cast<std::size_t>(ki)] != 0) continue;
            const auto & fp = m_local.units[static_cast<std::size_t>(ki)];
            if (!fp.present || fp.enemy || fp.tile == INVALID_TILE) continue;
            double hpF = fp.realHp >= 0.0
                ? fp.realHp
                : static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(ki)].hpRounded);
            if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                hpF = it->second;
            addFriendlyResponder(ki, fp.tile, hpF);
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
        };
        std::vector<EnemyCapper> enemyCappers;
        for (int e = 0; e < static_cast<int>(m_local.units.size()); ++e)
        {
            const auto & ep = m_local.units[static_cast<std::size_t>(e)];
            if (!ep.present || !ep.enemy || !ep.capper || ep.movement <= 0) continue;
            const bool firedE0 = std::ranges::any_of(eval.shots, [&](const ReplyPassShot & s) {
                return s.shooterIndex == e;
            });
            if (firedE0) continue;
            double hpE = ep.realHp >= 0.0
                ? ep.realHp
                : static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(e)].hpRounded);
            if (const auto it = eval.enemyReplyHp.find(e); it != eval.enemyReplyHp.end())
                hpE = static_cast<double>(it->second);
            else if (const auto itOwn = eval.enemyAfterOwn.find(e); itOwn != eval.enemyAfterOwn.end())
                hpE = static_cast<double>(itOwn->second);
            if (hpE <= 0.0) continue;
            const int stepsE = ceilHpSteps(hpE);
            const auto & knownE = m_knowledge.units()[static_cast<std::size_t>(e)];
            const int rateE = replyCaptureRate(knownE.captureRate, std::max(0, knownE.hpRounded - stepsE), false);
            if (rateE <= 0) continue;
            enemyCappers.push_back({e, ep.tile, hpE, stepsE, rateE, knownE.capturePoints, ep.movement, pawnTravelGrid(ep)});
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
            return boundedCanReachGoal(ec.ki, ec.grid, ec.pos, goal, ec.movement,
                                       occFriendlyGen, INVALID_TILE, false);
        };

        std::stable_sort(responders.begin(), responders.end(), [](const FriendlyResponder & a, const FriendlyResponder & b) {
            const double sa = a.hp * static_cast<double>(std::max<MilliFunds>(1, a.cost));
            const double sb = b.hp * static_cast<double>(std::max<MilliFunds>(1, b.cost));
            return sa > sb;
        });

        std::vector<CaptureCoverActor> enemyDefenders;
        std::vector<std::uint8_t> enemyDefenderFiredE0;
        std::vector<std::pair<int, TilePoint>> survivingEnemies;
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
            if (const auto it = eval.enemyReplyHp.find(e); it != eval.enemyReplyHp.end())
                hpE = static_cast<double>(it->second);
            else if (const auto itOwn = eval.enemyAfterOwn.find(e); itOwn != eval.enemyAfterOwn.end())
                hpE = static_cast<double>(itOwn->second);
            if (hpE <= 0.0)
                continue;
            const bool firedE0 = std::ranges::any_of(eval.shots, [&](const ReplyPassShot & s) {
                return s.shooterIndex == e;
            });
            const TilePoint ePos = (firedE0 && e < static_cast<int>(eval.combatLocations.size()) &&
                                    eval.combatLocations[static_cast<std::size_t>(e)] != INVALID_TILE)
                ? eval.combatLocations[static_cast<std::size_t>(e)]
                : ep.tile;
            survivingEnemies.emplace_back(e, ePos);
            const auto [eMinR, eMaxR] = unitAttackRange(e);
            const int eMoveB = eMinR > 1 ? 0 : std::max(0, ep.movement);
            if (ep.replacementCost > 0)
            {
                enemyDefenders.push_back({e, ePos, hpE, eMoveB, eMinR, eMaxR, ep.replacementCost});
                enemyDefenderFiredE0.push_back(firedE0 ? 1 : 0);
            }
        }

        std::vector<std::uint8_t> usedResponders(responders.size(), 0);
        std::vector<TilePoint> globalClaimedMeleeAdj;
        bool hqCaptureStartSafe = true;
        MilliFunds totalRisk = 0;
        for (const auto & prop : m_ownCapturableProperties)
        {
            if (isFriendlyOccupied(prop.tile)) continue;
            const EnemyCapper * strongestThreat = nullptr;
            bool immediateE0Finish = false;
            for (const auto & ec : enemyCappers)
            {
                if (ec.pos == prop.tile && ec.capturePoints > 0 && ec.capturePoints + ec.rate >= capPts)
                {
                    strongestThreat = &ec;
                    immediateE0Finish = true;
                    break;
                }
                const int startPts = ec.pos == prop.tile ? ec.capturePoints : 0;
                if (startPts + ec.rate * std::max<std::int32_t>(1, horizon - 1) < capPts)
                    continue;
                if (!enemyCapperCanReach(ec, prop.tile)) continue;
                if (!strongestThreat || ec.rate > strongestThreat->rate ||
                    (ec.rate == strongestThreat->rate && ec.hp > strongestThreat->hp))
                    strongestThreat = &ec;
            }
            if (!strongestThreat) continue;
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
                const int startPts = strongestThreat->pos == prop.tile ? strongestThreat->capturePoints : 0;
                const int followCaps = strongestThreat->rate * 2 >= capPts
                    ? 1 : std::max<std::int32_t>(1, horizon - 2);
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
                    std::uint8_t adjMask = 0;
                    if (fr.strikeRange > 1)
                    {
                        const int dist = manhattanDistance(fr.pos, prop.tile);
                        if (dist < fr.strikeRange || dist > fr.maxRange)
                            continue;
                        if (std::ranges::any_of(enemyDefenders, [&](const CaptureCoverActor & ed) {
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
                        const CaptureCoverActor frActor{
                            fr.ki, fr.pos, fr.hp, fr.moveBudget, fr.strikeRange, fr.maxRange, fr.cost};
                        const bool blockedByDefender = std::ranges::any_of(enemyDefenders, [&](const CaptureCoverActor & ed) {
                            if (ed.ki == strongestThreat->ki)
                                return false;
                            if (!canEnemyReachAttackOccupied(
                                    ed.ki, ed.pos, prop.tile, ed.moveBudget, ed.strikeRange, ed.maxRange,
                                    occFriendlyGen))
                                return false;
                            return !isCaptureTileCovered(frActor, ed, prop.tile, occEnemyGen, occFriendlyGen);
                        });
                        if (blockedByDefender)
                            continue;
                    }
                    const double approxHit = engineShotDamage(terrainReducedDamage(
                        defRule, baseDmg, fr.hp, ceilHpSteps(strongestThreat->hp)));
                    if (approxHit <= 0.0) continue;
                    eligible.push_back({ri, baseDmg, adjMask, fr.strikeRange > 1});
                }
                const auto attemptInterrupt = [&](std::uint8_t blockedMask, std::vector<std::size_t> & spentOut,
                                                  std::vector<TilePoint> & adjOut) {
                    spentOut.clear();
                    adjOut.clear();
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
                        const double hit = engineShotDamage(terrainReducedDamage(
                            defRule, item.hit, fr.hp, ceilHpSteps(remHp)));
                        if (hit <= 0.0) continue;
                        remHp = engineHpAfterReply(remHp, hit);
                        usedAdjMask |= chosenDirMask;
                        spentOut.push_back(item.ri);
                        if (chosenAdj != INVALID_TILE)
                            adjOut.push_back(chosenAdj);
                        const int remSteps = ceilHpSteps(remHp);
                        const int nextRate = replyCaptureRate(
                            strongestThreat->rate, std::max(0, strongestThreat->steps - remSteps), remSteps <= 0);
                        if (startPts + strongestThreat->rate + nextRate * followCaps < capPts)
                            return true;
                    }
                    return false;
                };
                std::vector<std::size_t> spentHere;
                std::vector<TilePoint> adjHere;
                if (!prop.isHq)
                {
                    canInterrupt = attemptInterrupt(0, spentHere, adjHere);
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
                    constexpr int ADJ_SUBSET_LIMIT = 1 << 4;
                    bool adversariallyBlocked = false;
                    const std::uint8_t allRelevantAdj = std::accumulate(
                        eligible.begin(), eligible.end(), std::uint8_t{0},
                        [](std::uint8_t acc, const EligibleResponder & e) {
                            return static_cast<std::uint8_t>(acc | e.adjMask);
                        });
                    for (int sub = 0; sub < ADJ_SUBSET_LIMIT; ++sub)
                    {
                        const std::uint8_t subMask = static_cast<std::uint8_t>(sub);
                        if ((subMask & allRelevantAdj) != subMask)
                            continue;
                        if (subMask != 0)
                        {
                            std::vector<std::uint8_t> bits;
                            for (std::uint8_t d = 0; d < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++d)
                            {
                                if ((subMask & static_cast<std::uint8_t>(1u << d)) != 0)
                                    bits.push_back(d);
                            }
                            if (bits.size() > blockerDirMasks.size())
                                continue;
                            std::vector<int> matchBlocker(blockerDirMasks.size(), -1);
                            const auto canCover = [&](auto & self, std::size_t bitIdx,
                                                      std::vector<std::uint8_t> & seen) -> bool {
                                for (std::size_t bi = 0; bi < blockerDirMasks.size(); ++bi)
                                {
                                    if (seen[bi] != 0 || (blockerDirMasks[bi] & (1u << bits[bitIdx])) == 0)
                                        continue;
                                    seen[bi] = 1;
                                    if (matchBlocker[bi] < 0 || self(self, static_cast<std::size_t>(matchBlocker[bi]), seen))
                                    {
                                        matchBlocker[bi] = static_cast<int>(bitIdx);
                                        return true;
                                    }
                                }
                                return false;
                            };
                            bool matchedAll = true;
                            for (std::size_t bi = 0; bi < bits.size(); ++bi)
                            {
                                std::vector<std::uint8_t> seen(blockerDirMasks.size(), 0);
                                if (!canCover(canCover, bi, seen))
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
        struct ReadyRetaliator
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            int move{0};
            int minR{1};
            int maxR{1};
            MilliFunds cost{0};
            bool indirect{false};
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
            if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                hp = it->second;
            readyUnits.push_back({ki, cand.destination, hp, std::max(0, fp.movement), minR, maxR,
                                  fp.replacementCost, minR > 1, false});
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
            if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                hp = it->second;
            if (hp > 0.0)
                stampFriendlyOcc(ki, fp.tile);
        }
        std::unordered_map<int, double> enemyRealAfterOwn;
        std::unordered_map<int, MilliFunds> enemyE0CounterCap;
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
        const auto exactEnemyHpAfterReply = [&](int e, const CombatPawn & ep) -> double {
            double hpE = ep.realHp >= 0.0
                ? ep.realHp
                : (e < static_cast<int>(m_knowledge.units().size())
                       ? static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(e)].hpRounded)
                       : UNIFIED_HP_STEPS_DOUBLE);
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
            bool indirect{false};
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
            for (const auto & s : eval.shots)
            {
                if (s.shooterIndex == e && s.firingTile != INVALID_TILE)
                {
                    ePos = s.firingTile;
                    break;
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
                    const bool eInd = eMinR > 1 || (e < static_cast<int>(m_knowledge.units().size()) &&
                                                    !m_knowledge.units()[static_cast<std::size_t>(e)].canMoveAndFire);
                    liveEnemiesE1.push_back(LiveEnemyE1{
                        .ki = e, .pos = ePos, .hp = hpE, .grid = pawnTravelGrid(ep),
                        .move = std::max(0, ep.movement), .minR = eMinR, .maxR = eMaxR,
                        .indirect = eInd, .cost = ep.replacementCost,
                    });
                }
            }
        }

        std::map<int, MilliFunds> e0RealizedByShooter;
        std::vector<int> capperShooters;
        for (const auto & s : eval.shots)
        {
            if (s.shooterIndex < 0)
                continue;
            const MilliFunds realizedStake = std::max<MilliFunds>(0, s.targetCapital - s.counterCapital);
            if (realizedStake > 0)
                RelativeStockDetail::checkedAdd(e0RealizedByShooter[s.shooterIndex], realizedStake);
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
        std::map<int, double> shooterRemHp;
        // Exact E1 counter-exposure for a direct F1 retaliator stepping onto adj from all other living enemies.
        const auto computeE1CounterExposure = [&](int retKi, TilePoint adj, double rHpAfter, MilliFunds rCost,
                                                  int targetEnemyKi) -> MilliFunds {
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
                MilliFunds approxNet{0};
            };
            std::vector<E1Strike> strikes;
            for (const auto & oe : liveEnemiesE1)
            {
                if (oe.ki == targetEnemyKi)
                    continue;
                double oeHp = oe.hp;
                if (const auto itRem = shooterRemHp.find(oe.ki); itRem != shooterRemHp.end())
                    oeHp = std::min(oeHp, itRem->second);
                if (oeHp <= 0.0)
                    continue;
                TilePoint bestSq = INVALID_TILE;
                double baseD = 0.0;
                if (oe.indirect)
                {
                    const int d = manhattanDistance(oe.pos, adj);
                    if (d < oe.minR || d > oe.maxR)
                        continue;
                    baseD = maxWeaponBaseDamage(oe.ki, retKi, oe.minR);
                    if (baseD <= 0.0)
                        continue;
                    bestSq = oe.pos;
                }
                else
                {
                    baseD = maxWeaponBaseDamage(oe.ki, retKi, 1);
                    if (baseD <= 0.0 || oe.grid < 0 || oe.grid >= static_cast<int>(m_local.grids.size()))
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
                }
                const double rawH = terrainReducedDamage(rDef, baseD, oeHp, ceilHpSteps(rHpAfter));
                const double hit = engineShotDamage(rawH);
                if (hit <= 0.0)
                    continue;
                const double rNext = engineHpAfterReply(rHpAfter, hit);
                const MilliFunds rLossE1 = combatCapitalLoss(rCost, rHpAfter, rNext);
                const double ctrBase = (!oe.indirect && rNext > 0.0) ? maxWeaponBaseDamage(retKi, oe.ki, 1) : 0.0;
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
                        .enemyCost = oe.cost, .enemyHp = oeHp, .fireSq = oe.indirect ? INVALID_TILE : bestSq,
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
                if (st.counterBase > 0.0 && rNext > 0.0 && st.fireSq != INVALID_TILE)
                {
                    const TerrainDefenseRule oDef = m_local.defense
                        ? m_local.defense(st.enemyKi, st.fireSq) : TerrainDefenseRule{};
                    const double rawC = sameActionCounterDamage(
                        oDef, st.counterBase, remHp, st.rawHit, ceilHpSteps(st.enemyHp));
                    ctrLoss = combatCapitalLoss(
                        st.enemyCost, st.enemyHp, engineHpAfterReply(st.enemyHp, engineShotDamage(rawC)));
                }
                if (rLossE1 > ctrLoss)
                {
                    RelativeStockDetail::checkedAdd(totalE1Loss, rLossE1 - ctrLoss);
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
            auto [hpIt, inserted] = shooterRemHp.try_emplace(e, exactEnemyHpAfterReply(e, ep));
            (void)inserted;
            if (hpIt->second <= 0.0)
                return;

            const TerrainDefenseRule eDef = m_local.defense
                ? m_local.defense(e, firingTile) : TerrainDefenseRule{};
            int bestIdx = -1;
            MilliFunds bestNet = 0;
            double bestAfterE = hpIt->second;
            TilePoint bestMeleeSq = INVALID_TILE;
            for (std::size_t ri = 0; ri < readyUnits.size(); ++ri)
            {
                const auto & r = readyUnits[ri];
                if (r.used)
                    continue;
                const double baseDmg = maxWeaponBaseDamage(r.ki, e, r.minR);
                if (baseDmg <= 0.0)
                    continue;
                if (r.indirect)
                {
                    const int dist = manhattanDistance(r.pos, firingTile);
                    if (dist < r.minR || dist > r.maxR)
                        continue;
                    const double rawHit = terrainReducedDamage(eDef, baseDmg, r.hp, ceilHpSteps(hpIt->second));
                    const double hit = engineShotDamage(rawHit);
                    if (hit <= 0.0)
                        continue;
                    const double eAfter = engineHpAfterReply(hpIt->second, hit);
                    const MilliFunds eLoss = combatCapitalLoss(ep.replacementCost, hpIt->second, eAfter);
                    if (eLoss > bestNet)
                    {
                        bestNet = eLoss;
                        bestIdx = static_cast<int>(ri);
                        bestAfterE = eAfter;
                        bestMeleeSq = INVALID_TILE;
                    }
                    continue;
                }
                const double rawHit = terrainReducedDamage(eDef, baseDmg, r.hp, ceilHpSteps(hpIt->second));
                const double hit = engineShotDamage(rawHit);
                if (hit <= 0.0)
                    continue;
                const double eAfter = engineHpAfterReply(hpIt->second, hit);
                const MilliFunds eLoss = combatCapitalLoss(ep.replacementCost, hpIt->second, eAfter);
                const double cBase = eAfter > 0.0 ? maxWeaponBaseDamage(e, r.ki, 1) : 0.0;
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
                            rDef, cBase, hpIt->second, rawHit, ceilHpSteps(r.hp));
                        rAfterCtr = engineHpAfterReply(r.hp, engineShotDamage(rawC));
                        rLoss = combatCapitalLoss(r.cost, r.hp, rAfterCtr);
                    }
                    const MilliFunds e1Exposure = computeE1CounterExposure(r.ki, adj, rAfterCtr, r.cost, e);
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
                    hpIt->second = bestAfterE;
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
            if (shot.shooterIndex < 0)
                continue;
            retaliateAgainst(shot.shooterIndex, shot.firingTile, e0RealizedByShooter[shot.shooterIndex]);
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
        struct CapturingRepairPad
        {
            TilePoint tile{INVALID_TILE};
            int turnsUntilOwned{0};
            qint32 repairTypeMask{0};
        };
        std::vector<CapturingRepairPad> capturingPads;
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
            if (!cand.capture.has_value())
                continue;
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
            const int deployTurns = zeroFactoryMap ? 0 : deployTurnsFromFactory(ki, cand.source.bundle.origin);
            const MilliFunds embodiedCap = (cost * deployTurns) / horizon;
            const double hpStartReal = pawn.realHp >= 0.0
                ? pawn.realHp
                : static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(ki)].hpRounded);
            double preDeterredHp = -1.0;
            bool hitOnlyByDeterred = false;
            if (!deterredShooters.empty())
            {
                bool anyHit = false;
                bool allDet = true;
                for (const ReplyPassShot & s : eval.shots)
                {
                    if (s.targetKnowledge != ki)
                        continue;
                    if (std::ranges::find(deterredShooters, s.shooterIndex) == deterredShooters.end())
                    {
                        allDet = false;
                        break;
                    }
                    if (!anyHit)
                        preDeterredHp = s.realBefore;
                    anyHit = true;
                }
                hitOnlyByDeterred = anyHit && allDet && preDeterredHp > 0.0;
            }
            const bool dead = (!hitOnlyByDeterred && actor.stepsAfterReply <= 0) ||
                std::ranges::find(vacateKills, ki) != vacateKills.end();
            double hpAfter = 0.0;
            if (!dead)
            {
                hpAfter = hitOnlyByDeterred ? preDeterredHp : static_cast<double>(actor.stepsAfterReply);
                if (!hitOnlyByDeterred)
                {
                    if (const auto it = eval.realAfterReply.find(ki); it != eval.realAfterReply.end())
                        hpAfter = it->second;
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
            const bool hasFuelUpkeep = pawn.maxFuel > 0 && pawn.dailyFuelCost > 0;
            const bool needsHeal = hpAfter < UNIFIED_HP_STEPS_DOUBLE;
            if (!hasFuelUpkeep && ((m_friendlyRepairSites.empty() && capturingPads.empty()) || !needsHeal))
                continue;
            int minRepairDist = UNIFIED_UNREACHABLE_COST;
            bool canHealAtDest = false;
            if (!m_friendlyRepairSites.empty())
            {
                if (ki >= 0 && ki < static_cast<int>(m_repairPathDistByKi.size()) &&
                    cand.destination.x >= 0 && cand.destination.x < m_local.width &&
                    cand.destination.y >= 0 && cand.destination.y < m_local.height)
                {
                    const auto * distVec = m_repairPathDistByKi[static_cast<std::size_t>(ki)];
                    const auto * maskVec = m_repairSiteMaskByKi[static_cast<std::size_t>(ki)];
                    if (distVec != nullptr && maskVec != nullptr)
                    {
                        const std::size_t cIdx =
                            static_cast<std::size_t>(cand.destination.y) * static_cast<std::size_t>(m_local.width) +
                            static_cast<std::size_t>(cand.destination.x);
                        if (cIdx < maskVec->size() && (*maskVec)[cIdx] != 0)
                        {
                            minRepairDist = 0;
                            canHealAtDest = true;
                        }
                        else if (cIdx < distVec->size() && (*distVec)[cIdx] < std::numeric_limits<std::int32_t>::max())
                        {
                            minRepairDist = (*distVec)[cIdx];
                        }
                    }
                }
                else
                {
                    for (const TilePoint site : m_friendlyRepairSites)
                    {
                        if (m_local.canRepairOnTerrain && !m_local.canRepairOnTerrain(ki, site))
                            continue;
                        if (site == cand.destination)
                        {
                            minRepairDist = 0;
                            canHealAtDest = true;
                            break;
                        }
                        minRepairDist = std::min(minRepairDist, tilePathDistance(ki, cand.destination, site, false));
                    }
                }
            }
            const int move = std::max(1, pawn.movement);
            if (hasFuelUpkeep && !canHealAtDest)
            {
                const int fuelAfterMove = pawn.fuel - std::max(0, cand.source.movementCost);
                const int fuelNextTurn = fuelAfterMove - pawn.dailyFuelCost;
                bool fuelDoomed = fuelNextTurn < 0;
                if (!fuelDoomed && minRepairDist < UNIFIED_UNREACHABLE_COST)
                {
                    const int turnsHome = std::max(1, (minRepairDist + move - 1) / move);
                    const int minDaily = std::max(0, pawn.dailyFuelCost - (pawn.isStealthed ? pawn.stealthFuelExtra : 0));
                    const int requiredToReturn = minRepairDist + std::max(0, turnsHome - 1) * minDaily;
                    if (fuelNextTurn < requiredToReturn)
                        fuelDoomed = true;
                }
                if (fuelDoomed)
                {
                    const MilliFunds doomLoss = combatCapitalLoss(cost, hpAfter, 0.0) + pawn.loadedCargoCost;
                    if (doomLoss > 0)
                        RelativeStockDetail::checkedSubtract(total, doomLoss);
                    continue;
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
            const auto runFlood = [&](TilePoint ign, bool trackTouched) -> ReachBitEntry {
                const std::size_t reachOff = cache->bitPool.size();
                cache->bitPool.resize(reachOff + words * (trackTouched ? 2 : 1), 0ULL);
                const std::size_t touchedOff = trackTouched ? (reachOff + words) : 0;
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

            const ReachCacheKey baseKey{moverKi, effGrid, static_cast<int>(startIdx), moveBudget, -1};
            auto baseIt = cache->entries.find(baseKey);
            if (baseIt == cache->entries.end())
                baseIt = cache->entries.emplace(baseKey, runFlood(INVALID_TILE, true)).first;
            const ReachBitEntry baseEntry = baseIt->second;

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
        m_friendlyFerryPropEnd = 0;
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
            if (minR > 1)
            {
                const int mDist = manhattanDistance(up.tile, target);
                if (mDist >= minR && mDist <= maxR)
                    return maxTurns >= 1;
                if (maxTurns <= 1)
                    return false;
                const int ringCost = attackRingPathCost(uKi, up.tile, target, minR, maxR);
                return ringCost < UNIFIED_UNREACHABLE_COST && ((ringCost + mv - 1) / mv) < maxTurns;
            }
            const int adjCost = gridTileDistance(pawnTravelGrid(up), up.tile, target, true);
            if (adjCost >= UNIFIED_UNREACHABLE_COST)
                return false;
            const int turns = adjCost == 0 ? 1 : (adjCost + mv - 1) / mv;
            return turns <= maxTurns;
        };

        const auto isEnemyGuardedFerryProp = [&](TilePoint pt, Relation rel) -> bool {
            for (int fKi = 0; fKi < static_cast<int>(m_local.units.size()); ++fKi)
            {
                const auto & fp = m_local.units[static_cast<std::size_t>(fKi)];
                if (fp.present && !fp.enemy && fp.tile == pt &&
                    fKi < static_cast<int>(m_knowledge.units().size()) &&
                    m_knowledge.units()[static_cast<std::size_t>(fKi)].capturePoints > 0)
                {
                    return false;
                }
            }
            const int guardWindow = (rel == Relation::Enemy) ? FERRY_DEFAULT_CAP_TURNS : 1;
            MilliFunds enemyGuardCap = 0;
            for (int eKi = 0; eKi < static_cast<int>(m_local.units.size()); ++eKi)
            {
                const auto & ep = m_local.units[static_cast<std::size_t>(eKi)];
                if (!ep.present || !ep.enemy || ep.tile == INVALID_TILE)
                    continue;
                if (ep.tile == pt)
                {
                    enemyGuardCap += std::max<MilliFunds>(1, ep.replacementCost);
                    continue;
                }
                if (!ep.hasNativeWeapon)
                    continue;
                if (m_sampleCapperKi != NO_UNIT && (m_local.weapon || m_local.weaponSlots))
                {
                    const auto [minR, maxR] = unitAttackRange(eKi);
                    (void)maxR;
                    if (maxWeaponBaseDamage(eKi, m_sampleCapperKi, minR) <= 0.0)
                        continue;
                }
                if (canStrikeTileWithinTurns(eKi, pt, guardWindow))
                    enemyGuardCap += std::max<MilliFunds>(1, ep.replacementCost);
            }
            // An active enemy production site on the same landmass can spawn a defender before a 2-turn capture finishes.
            if (rel == Relation::Enemy && !m_enemyFactories.empty())
            {
                int capGrid = (m_sampleCapperKi >= 0 && m_sampleCapperKi < static_cast<int>(m_local.units.size()))
                    ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(m_sampleCapperKi)]) : -1;
                if (capGrid < 0)
                {
                    for (const auto & up : m_local.units)
                    {
                        if (!up.enemy && up.capper)
                        {
                            capGrid = pawnTravelGrid(up);
                            if (capGrid >= 0) break;
                        }
                    }
                }
                if (capGrid >= 0 && capGrid < static_cast<int>(m_local.grids.size()))
                {
                    for (const TilePoint ef : m_enemyFactories)
                    {
                        const int fd = gridTileDistance(capGrid, ef, pt, false);
                        if (fd < UNIFIED_UNREACHABLE_COST && fd <= MAP_HORIZON_CAPPER_SPEED * FERRY_DEFAULT_CAP_TURNS)
                        {
                            enemyGuardCap += UNIFIED_NEUTRAL_PROPERTY_INCOME;
                            break;
                        }
                    }
                }
            }
            if (enemyGuardCap <= 0)
                return false;
            MilliFunds friendlyEscortCap = 0;
            for (int fKi = 0; fKi < static_cast<int>(m_local.units.size()); ++fKi)
            {
                const auto & fp = m_local.units[static_cast<std::size_t>(fKi)];
                if (!fp.present || fp.enemy || fp.capper || !fp.hasNativeWeapon || fp.tile == INVALID_TILE)
                    continue;
                if (canStrikeTileWithinTurns(fKi, pt, FERRY_DEFAULT_CAP_TURNS))
                    friendlyEscortCap += std::max<MilliFunds>(1, fp.replacementCost);
            }
            return enemyGuardCap > friendlyEscortCap;
        };

        // Collect all unowned capturable properties for friendly transports [0, friendlyPropEnd).
        for (const auto & prop : m_properties)
        {
            if (!prop.capturable)
                continue;
            const Relation rel = m_knowledge.relation(prop.ownerId);
            if (rel == Relation::Own || rel == Relation::Allied)
                continue;
            const TilePoint pt{prop.x, prop.y};
            if (isEnemyGuardedFerryProp(pt, rel))
                continue;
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
            int bestWalkTurn = UNIFIED_UNREACHABLE_COST;
            for (int cKi = 0; cKi < static_cast<int>(m_local.units.size()); ++cKi)
            {
                const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
                if (!cp.present || cp.enemy || !cp.capper || cp.tile == INVALID_TILE)
                    continue;
                if (cp.tile == pt && cKi < static_cast<int>(m_knowledge.units().size()))
                {
                    const auto & ku = m_knowledge.units()[static_cast<std::size_t>(cKi)];
                    if (ku.capturePoints > 0)
                    {
                        const int rate = std::max(1, ku.captureRate > 0 ? ku.captureRate : UNIT_HP_STEPS);
                        const int remTurns = std::max(0, (capPts - ku.capturePoints + rate - 1) / rate);
                        bestWalkTurn = std::min(bestWalkTurn, remTurns);
                        continue;
                    }
                }
                const int cGrid = pawnTravelGrid(cp);
                if (cGrid < 0 || cGrid >= static_cast<int>(m_local.grids.size()))
                    continue;
                const int d = gridTileDistance(cGrid, cp.tile, pt, false);
                if (d >= UNIFIED_UNREACHABLE_COST)
                    continue;
                const int mv = std::max(1, cp.movement);
                // A capper within 1 move walks onto the property and starts capturing on the same turn.
                const int walkT = d <= mv ? 0 : (d - 1) / mv;
                bestWalkTurn = std::min(bestWalkTurn, walkT + FERRY_DEFAULT_CAP_TURNS);
            }
            m_ferryProperties.push_back({pt, swing, stratBonus, bestWalkTurn});
        }
        const std::size_t friendlyPropEnd = m_ferryProperties.size();
        m_friendlyFerryPropEnd = friendlyPropEnd;

        // Symmetrically collect enemy-targetable properties [friendlyPropEnd, end) and friendly unit positions for enemy transports.
        std::vector<TilePoint> friendlyUnitPositions;
        MilliFunds maxFriendlyUnitCap = 0;
        if (anyEnemyTransport)
        {
            for (const auto & prop : m_properties)
            {
                if (!prop.capturable)
                    continue;
                const Relation rel = m_knowledge.relation(prop.ownerId);
                if (rel == Relation::Enemy)
                    continue;
                const TilePoint pt{prop.x, prop.y};
                const MilliFunds swing = propertyOneTurnSwingAt(pt);
                MilliFunds stratBonus = 0;
                if (m_productionModel != nullptr && m_productionModel->valid())
                {
                    if (prop.canProduce)
                        stratBonus += m_productionModel->siteCaptureProductionSurplus(pt, 0, baseHorizon);
                    stratBonus += m_productionModel->combatBonusCaptureValue(pt, 0, baseHorizon);
                }
                if (prop.objective == ObjectiveKind::Headquarters && (rel == Relation::Own || rel == Relation::Allied))
                    stratBonus += UNIFIED_NEUTRAL_PROPERTY_INCOME * baseHorizon;
                if (swing <= 0 && stratBonus <= 0)
                    continue;
                int bestEnemyWalkTurn = UNIFIED_UNREACHABLE_COST;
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
                    bestEnemyWalkTurn = std::min(bestEnemyWalkTurn, walkT + FERRY_DEFAULT_CAP_TURNS);
                }
                m_ferryProperties.push_back({pt, swing, stratBonus, bestEnemyWalkTurn});
            }
            for (const auto & up : m_local.units)
            {
                if (!up.present || up.enemy || up.tile == INVALID_TILE)
                    continue;
                friendlyUnitPositions.push_back(up.tile);
                if (up.replacementCost > maxFriendlyUnitCap)
                    maxFriendlyUnitCap = up.replacementCost;
            }
        }

        // Precompute reverse distance tables from each ferry property and target front per unique passenger grid.
        std::map<int, std::vector<std::vector<std::int32_t>>> propDistByPGrid;
        std::map<int, std::vector<std::int32_t>> enemyDistByPGrid;
        std::map<int, std::vector<std::int32_t>> friendlyDistByPGrid;
        const auto ensurePassengerGridDists = [&](int pGridId, bool forCapper, bool isEnemyTr) {
            if (pGridId < 0 || pGridId >= static_cast<int>(m_local.grids.size()))
                return;
            if (forCapper && !propDistByPGrid.contains(pGridId))
            {
                auto & vec = propDistByPGrid[pGridId];
                vec.resize(m_ferryProperties.size());
                for (std::size_t pi = 0; pi < m_ferryProperties.size(); ++pi)
                {
                    const std::array<TilePoint, 1> t{m_ferryProperties[pi].tile};
                    vec[pi] = buildReversePathDistances(pGridId, t);
                }
            }
            if (!forCapper && !isEnemyTr && !enemyDistByPGrid.contains(pGridId) && !m_enemyPositions.empty())
            {
                enemyDistByPGrid[pGridId] = buildReversePathDistances(pGridId, m_enemyPositions, 1, 1);
            }
            if (!forCapper && isEnemyTr && !friendlyDistByPGrid.contains(pGridId) && !friendlyUnitPositions.empty())
            {
                friendlyDistByPGrid[pGridId] = buildReversePathDistances(pGridId, friendlyUnitPositions, 1, 1);
            }
        };

        int minIslandFerryEta = UNIFIED_UNREACHABLE_COST;
        const auto cellIdxOf = [&](TilePoint t) -> std::size_t {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_local.width) +
                   static_cast<std::size_t>(t.x);
        };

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
            if (passengerSpecs.empty())
                continue;

            const std::array<TilePoint, 1> trOriginArr{trPawn.tile};
            const auto trOriginFwd = buildReversePathDistances(trGridId, trOriginArr);
            const bool isEnemyTr = trPawn.enemy;
            const bool isNavalTr = (trPawn.unitType & GameEnums::UnitType_Naval) != 0;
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
                    int minEnemyWalkCost{UNIFIED_UNREACHABLE_COST};
                    MilliFunds maxEnemyCapAtDrop{0};
                };
                std::vector<CandidateDrop> rawDrops;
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
                                const auto & pDists = propDistByPGrid[pGridId];
                                for (std::size_t pi = propBegin; pi < propEnd; ++pi)
                                {
                                    if (uIdx >= pDists[pi].size() ||
                                        pDists[pi][uIdx] >= std::numeric_limits<std::int32_t>::max())
                                        continue;
                                    const int cost = pDists[pi][uIdx];
                                    const auto & fp = m_ferryProperties[pi];
                                    // Exact dominance prune: skip properties that cannot beat walkClaimTurn even at minimum actTurn.
                                    const int minWalkT = cost <= maxCapMoveForGrid ? 0 : (cost - 1) / maxCapMoveForGrid;
                                    const int minOwnT = minDropActTurn + minWalkT + FERRY_DEFAULT_CAP_TURNS;
                                    if (fp.walkClaimTurn >= UNIFIED_UNREACHABLE_COST || minOwnT < fp.walkClaimTurn)
                                    {
                                        cd.propWalkCosts.emplace_back(static_cast<int>(pi), cost);
                                        const MilliFunds propScore =
                                            fp.oneTurnSwing * baseHorizon + fp.strategicBonus;
                                        cd.rankValue += propScore / std::max(1, 1 + cost);
                                    }
                                }
                                if (cd.propWalkCosts.empty())
                                    continue;
                                std::ranges::sort(cd.propWalkCosts, [](const auto & a, const auto & b) {
                                    return a.second < b.second;
                                });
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
                                const auto & targetDistMap = isEnemyTr ? friendlyDistByPGrid : enemyDistByPGrid;
                                const auto eIt = targetDistMap.find(pGridId);
                                if (eIt == targetDistMap.end() || uIdx >= eIt->second.size() ||
                                    eIt->second[uIdx] >= std::numeric_limits<std::int32_t>::max())
                                    continue;
                                cd.minEnemyWalkCost = eIt->second[uIdx];
                                if (isEnemyTr)
                                {
                                    cd.maxEnemyCapAtDrop = maxFriendlyUnitCap;
                                }
                                else
                                {
                                    for (const auto & fe : m_forwardEnemies)
                                    {
                                        if (fe.cost > cd.maxEnemyCapAtDrop)
                                            cd.maxEnemyCapAtDrop = fe.cost;
                                    }
                                }
                                cd.rankValue = cd.maxEnemyCapAtDrop / std::max(1, 1 + cd.minEnemyWalkCost);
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
                    opt.minEnemyWalkCost = cd.minEnemyWalkCost;
                    opt.maxEnemyCapAtDrop = cd.maxEnemyCapAtDrop;
                    const std::array<TilePoint, 1> dArr{cd.dropTile};
                    opt.trDistToDrop = buildReversePathDistances(trGridId, dArr);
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

                // Precompute top embark tiles reachable by both transport and compatible passengers.
                if (info.drops.size() > dropStartIdx)
                {
                    struct CandidateEmbark
                    {
                        TilePoint tile{INVALID_TILE};
                        int bestDropIdx{-1};
                        int sailCost{UNIFIED_UNREACHABLE_COST};
                        int trOriginDist{UNIFIED_UNREACHABLE_COST};
                    };
                    std::vector<CandidateEmbark> rawEmbarks;
                    for (int y = 0; y < m_local.height; ++y)
                    {
                        for (int x = 0; x < m_local.width; ++x)
                        {
                            const TilePoint e{x, y};
                            if (!canLoadAt(e) || !tileEnterable(pGrid, e))
                                continue;
                            // Non-naval transports (APC/T-Copter) stage adjacent to factories instead of blocking own pads.
                            if (!isEnemyTr && !isNavalTr &&
                                std::ranges::find(m_friendlyFactories, e) != m_friendlyFactories.end())
                                continue;
                            const std::size_t eIdx = cellIdxOf(e);
                            const int trOriginDist = eIdx < trOriginFwd.size() &&
                                trOriginFwd[eIdx] < std::numeric_limits<std::int32_t>::max()
                                ? trOriginFwd[eIdx] : UNIFIED_UNREACHABLE_COST;
                            if (trOriginDist >= UNIFIED_UNREACHABLE_COST)
                                continue;
                            bool anyPassengerReaches = false;
                            for (const int pKi : trPawn.compatiblePassengerKis)
                            {
                                const auto & pp = m_local.units[static_cast<std::size_t>(pKi)];
                                if (pawnTravelGrid(pp) != pGridId || pp.tile == INVALID_TILE)
                                    continue;
                                if (gridTileDistance(pGridId, pp.tile, e, false) < UNIFIED_UNREACHABLE_COST)
                                {
                                    anyPassengerReaches = true;
                                    break;
                                }
                            }
                            if (!anyPassengerReaches)
                                continue;
                            int bestDIdx = -1;
                            int bestSail = UNIFIED_UNREACHABLE_COST;
                            for (std::size_t di = dropStartIdx; di < info.drops.size(); ++di)
                            {
                                const auto & drop = info.drops[di];
                                if (eIdx < drop.trDistToDrop.size() &&
                                    drop.trDistToDrop[eIdx] < bestSail)
                                {
                                    bestSail = drop.trDistToDrop[eIdx];
                                    bestDIdx = static_cast<int>(di);
                                }
                            }
                            if (bestDIdx >= 0 && bestSail < UNIFIED_UNREACHABLE_COST)
                                rawEmbarks.push_back({e, bestDIdx, bestSail, trOriginDist});
                        }
                    }
                    std::stable_sort(rawEmbarks.begin(), rawEmbarks.end(),
                                     [](const CandidateEmbark & a, const CandidateEmbark & b) {
                        return (a.trOriginDist + a.sailCost) < (b.trOriginDist + b.sailCost);
                    });
                    for (std::size_t ei = 0; ei < rawEmbarks.size() && ei < MAX_FERRY_EMBARK_OPTIONS; ++ei)
                    {
                        const auto & ce = rawEmbarks[ei];
                        FerryEmbarkOption eOpt;
                        eOpt.embarkTile = ce.tile;
                        eOpt.passengerGridId = pGridId;
                        eOpt.bestDropIdx = ce.bestDropIdx;
                        eOpt.sailCostToBestDrop = ce.sailCost;
                        const std::array<TilePoint, 1> eArr{ce.tile};
                        eOpt.trDistToEmbark = buildReversePathDistances(trGridId, eArr);
                        eOpt.pDistToEmbark = buildReversePathDistances(pGridId, eArr);
                        info.embarks.push_back(std::move(eOpt));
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

        if (minIslandFerryEta < UNIFIED_UNREACHABLE_COST)
        {
            const int needed = minIslandFerryEta + FERRY_DEFAULT_CAP_TURNS + FERRY_HORIZON_SLACK;
            m_ferryHorizon = std::clamp(std::max(baseHorizon, needed), baseHorizon, MAX_MAP_REACH_HORIZON);
        }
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
        static constexpr int FERRY_CAP_TURNS = 2;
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
        const auto propMarginalAtTurn = [&](std::size_t pi, int ownTurn) -> MilliFunds {
            const MilliFunds vNew = propValueAtTurn(pi, ownTurn);
            const MilliFunds vOld = propValueAtTurn(pi, m_ferryProperties[pi].walkClaimTurn);
            return std::max<MilliFunds>(0, vNew - vOld);
        };

        // Map actor post-action destinations, survival, load, and unload actions.
        std::map<int, TilePoint> actorDest;
        std::map<int, bool> actorAlive;
        std::map<int, std::vector<int>> loadingInto;
        std::map<int, std::pair<int, TilePoint>> unloadingFrom;
        std::set<int> loadingPassengers;
        std::set<int> capturingPassengers;
        std::map<int, int> capturingRemTurns;
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            double detHp = 0.0;
            const bool restored = isOnlyHitByDeterred(eval, ki, deterredShooters, detHp);
            const bool dead = (!restored && actor.stepsAfterReply <= 0) ||
                              std::ranges::find(vacateKills, ki) != vacateKills.end();
            actorDest[ki] = cand.destination;
            actorAlive[ki] = !dead;
            if (cand.capture.has_value())
            {
                capturingPassengers.insert(ki);
                capturingRemTurns[ki] = std::max(0, cand.capture->turnsUntilOwned);
            }
            if (const auto * comp = singleComponentOf(cand.source.bundle);
                comp != nullptr && comp->kind == ComponentKind::Service)
            {
                if (comp->service.serviceKind == ServiceActionKind::Load)
                {
                    loadingInto[comp->service.partnerUnitId].push_back(ki);
                    loadingPassengers.insert(ki);
                }
                else if (comp->service.serviceKind == ServiceActionKind::Unload)
                {
                    unloadingFrom[ki] = {comp->service.cargoKnowledgeIndex, comp->service.unloadTile};
                }
            }
        }

        static constexpr int MAX_NESTED_TRANSPORT_DEPTH = 4;
        const auto effectiveCargoOf = [&](int carrierKi) -> std::vector<int> {
            std::vector<int> cargo;
            if (carrierKi < 0 || carrierKi >= static_cast<int>(m_local.units.size()))
                return cargo;
            int skipKi = NO_UNIT;
            if (const auto uIt = unloadingFrom.find(carrierKi); uIt != unloadingFrom.end())
                skipKi = uIt->second.first;
            for (const int cKi : m_local.units[static_cast<std::size_t>(carrierKi)].loadedCargoKis)
            {
                if (cKi != skipKi)
                    cargo.push_back(cKi);
            }
            if (const auto lIt = loadingInto.find(carrierKi); lIt != loadingInto.end())
            {
                for (const int pKi : lIt->second)
                {
                    if (pKi != skipKi)
                        cargo.push_back(pKi);
                }
            }
            return cargo;
        };
        const auto recursiveCargoLossOnly = [&](auto && self, int carrierKi, int depth) -> MilliFunds {
            if (depth >= MAX_NESTED_TRANSPORT_DEPTH)
                return 0;
            MilliFunds loss = 0;
            for (const int cKi : effectiveCargoOf(carrierKi))
            {
                if (cKi < 0 || cKi >= static_cast<int>(m_local.units.size()))
                    continue;
                const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
                const double cHp = cp.realHp > 0.0 ? cp.realHp : static_cast<double>(UNIT_HP_STEPS);
                RelativeStockDetail::checkedAdd(loss, combatCapitalLoss(cp.replacementCost, cHp, 0.0));
                RelativeStockDetail::checkedAdd(loss, self(self, cKi, depth + 1));
            }
            return loss;
        };
        const auto hasNestedCapper = [&](auto && self, int uKi, int depth) -> bool {
            if (depth >= MAX_NESTED_TRANSPORT_DEPTH || uKi < 0 || uKi >= static_cast<int>(m_local.units.size()))
                return false;
            if (m_local.units[static_cast<std::size_t>(uKi)].capper)
                return true;
            for (const int cKi : effectiveCargoOf(uKi))
            {
                if (self(self, cKi, depth + 1))
                    return true;
            }
            return false;
        };
        const auto hasNestedCombat = [&](auto && self, int uKi, int depth) -> bool {
            if (depth >= MAX_NESTED_TRANSPORT_DEPTH || uKi < 0 || uKi >= static_cast<int>(m_local.units.size()))
                return false;
            if (m_local.units[static_cast<std::size_t>(uKi)].hasNativeWeapon)
                return true;
            for (const int cKi : effectiveCargoOf(uKi))
            {
                if (self(self, cKi, depth + 1))
                    return true;
            }
            return false;
        };

        // Exact E0 danger on a freshly unloaded cargo unit placed at unloadTile (including nested cargo on kill).
        const auto cargoE0ExposureAt = [&](int cargoKi, TilePoint uTile) -> MilliFunds {
            if (cargoKi < 0 || cargoKi >= static_cast<int>(m_local.units.size()) || uTile == INVALID_TILE)
                return 0;
            const auto & cp = m_local.units[static_cast<std::size_t>(cargoKi)];
            if (cp.replacementCost <= 0)
                return 0;
            const double cargoHp = cp.realHp > 0.0 ? cp.realHp : static_cast<double>(UNIT_HP_STEPS);
            const TerrainDefenseRule defRule = m_local.defense ? m_local.defense(cargoKi, uTile) : TerrainDefenseRule{};
            const MilliFunds nestedLossOnKill = recursiveCargoLossOnly(recursiveCargoLossOnly, cargoKi, 0);
            MilliFunds worstLoss = 0;
            for (const auto & fe : m_forwardEnemies)
            {
                if (const auto it = eval.enemyAfterOwn.find(fe.ki);
                    it != eval.enemyAfterOwn.end() && it->second <= 0)
                    continue;
                if (std::ranges::find(deterredShooters, fe.ki) != deterredShooters.end())
                    continue;
                const double baseDmg = maxWeaponBaseDamage(fe.ki, cargoKi, fe.minRange);
                if (baseDmg <= 0.0)
                    continue;
                const int eMove = fe.canMoveAndFire ? fe.move : 0;
                if (!canUnitReachAttack(fe.ki, fe.initialTile, uTile, eMove, fe.minRange, fe.maxRange))
                    continue;
                const auto & ep = m_local.units[static_cast<std::size_t>(fe.ki)];
                const double eHp = ep.realHp > 0.0 ? ep.realHp : static_cast<double>(UNIT_HP_STEPS);
                const double rawHit = terrainReducedDamage(defRule, baseDmg, eHp, ceilHpSteps(cargoHp));
                const double hit = engineShotDamage(rawHit);
                if (hit <= 0.0)
                    continue;
                const double afterC = engineHpAfterReply(cargoHp, hit);
                MilliFunds loss = combatCapitalLoss(cp.replacementCost, cargoHp, afterC);
                if (afterC <= 0.0 && nestedLossOnKill > 0)
                    RelativeStockDetail::checkedAdd(loss, nestedLossOnKill);
                if (loss > worstLoss)
                    worstLoss = loss;
            }
            return worstLoss;
        };

        // Sequential island capture or counterfactual combat speedup from dropping passenger pKi onto drop at actTurn.
        const auto dropValueForImpl = [&](auto && self, int pKi, const FerryDropOption & drop, int actTurn,
                                          std::span<const std::uint8_t> claimedProps,
                                          std::vector<int> * usedPropsOut, int depth) -> MilliFunds {
            if (pKi < 0 || pKi >= static_cast<int>(m_local.units.size()) || actTurn >= H ||
                depth >= MAX_NESTED_TRANSPORT_DEPTH)
                return 0;
            const auto & pp = m_local.units[static_cast<std::size_t>(pKi)];
            const int pMove = std::max(1, pp.movement);
            const int pGridId = pawnTravelGrid(pp);

            // Recursive nested transport (e.g. Infantry inside APC unloaded from Lander).
            if (pp.transportCapacity && pp.loadingPlace > 0)
            {
                const std::vector<int> nestedKis = effectiveCargoOf(pKi);
                if (nestedKis.empty())
                    return 0;
                const int unloadDelay = m_local.transporterRefresh ? 0 : 1;
                MilliFunds totalNested = 0;
                std::vector<std::uint8_t> localClaimed(claimedProps.begin(), claimedProps.end());
                for (const int nKi : nestedKis)
                {
                    if (nKi < 0 || nKi >= static_cast<int>(m_local.units.size()))
                        continue;
                    const auto & np = m_local.units[static_cast<std::size_t>(nKi)];
                    const int nMove = std::max(1, np.movement);
                    const int nGridId = pawnTravelGrid(np);
                    if (drop.forCapper && np.capper)
                    {
                        int curTurn = actTurn;
                        TilePoint curTile = drop.unloadTile;
                        for (const auto & [pi, firstDriveCost] : drop.propWalkCosts)
                        {
                            if (pi < 0 || static_cast<std::size_t>(pi) >= m_ferryProperties.size() ||
                                localClaimed[static_cast<std::size_t>(pi)] != 0)
                                continue;
                            const TilePoint propTile = m_ferryProperties[static_cast<std::size_t>(pi)].tile;
                            int bestOwnTurn = UNIFIED_UNREACHABLE_COST;
                            const int driveCost = (curTile == drop.unloadTile)
                                ? firstDriveCost
                                : gridTileDistance(pGridId, curTile, propTile, true);
                            if (driveCost < UNIFIED_UNREACHABLE_COST)
                            {
                                const int driveTurns = driveCost == 0 ? 0 : (driveCost + pMove - 1) / pMove;
                                bestOwnTurn = std::min(bestOwnTurn, curTurn + driveTurns + unloadDelay + FERRY_CAP_TURNS);
                            }
                            if (nGridId >= 0)
                            {
                                const int walkCost = gridTileDistance(nGridId, curTile, propTile, false);
                                if (walkCost < UNIFIED_UNREACHABLE_COST)
                                {
                                    const int walkTurns = walkCost <= nMove ? 0 : (walkCost - 1) / nMove;
                                    bestOwnTurn = std::min(bestOwnTurn, curTurn + unloadDelay + walkTurns + FERRY_CAP_TURNS);
                                }
                            }
                            if (bestOwnTurn >= H)
                                continue;
                            const MilliFunds marginal = propMarginalAtTurn(static_cast<std::size_t>(pi), bestOwnTurn);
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
                        const int driveTurns = drop.minEnemyWalkCost < UNIFIED_UNREACHABLE_COST
                            ? (drop.minEnemyWalkCost == 0 ? 0 : (drop.minEnemyWalkCost + pMove - 1) / pMove)
                            : UNIFIED_UNREACHABLE_COST;
                        const int arriveTurn = driveTurns < UNIFIED_UNREACHABLE_COST
                            ? actTurn + driveTurns + unloadDelay : H;
                        if (arriveTurn < H)
                        {
                            const double nHp = np.realHp > 0.0 ? np.realHp : static_cast<double>(UNIT_HP_STEPS);
                            const MilliFunds nCap = static_cast<MilliFunds>(
                                std::llround(static_cast<double>(np.replacementCost) * (nHp / UNIFIED_HP_STEPS_DOUBLE)));
                            const MilliFunds stake = drop.maxEnemyCapAtDrop > 0 ? std::min(nCap, drop.maxEnemyCapAtDrop) : nCap;
                            totalNested += (stake * static_cast<MilliFunds>(H - arriveTurn)) / H;
                        }
                    }
                    else if (np.transportCapacity && np.loadingPlace > 0)
                    {
                        totalNested += self(self, nKi, drop, actTurn + unloadDelay, localClaimed, usedPropsOut, depth + 1);
                    }
                }
                return totalNested;
            }

            if (drop.forCapper)
            {
                if (!pp.capper)
                    return 0;
                MilliFunds gain = 0;
                int curTurn = actTurn;
                TilePoint curTile = drop.unloadTile;
                std::vector<std::uint8_t> localClaimed(claimedProps.begin(), claimedProps.end());
                for (const auto & [pi, firstWalkCost] : drop.propWalkCosts)
                {
                    if (pi < 0 || static_cast<std::size_t>(pi) >= m_ferryProperties.size() ||
                        localClaimed[static_cast<std::size_t>(pi)] != 0)
                        continue;
                    const int stepCost = (curTile == drop.unloadTile)
                        ? firstWalkCost
                        : gridTileDistance(pGridId, curTile, m_ferryProperties[static_cast<std::size_t>(pi)].tile, false);
                    if (stepCost >= UNIFIED_UNREACHABLE_COST)
                        continue;
                    // A capper within 1 move walks onto the property and starts capturing on the same turn.
                    const int walkTurns = stepCost <= pMove ? 0 : (stepCost - 1) / pMove;
                    const int ownTurn = curTurn + walkTurns + FERRY_CAP_TURNS;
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
            if (!pp.hasNativeWeapon || pp.replacementCost <= 0 || drop.minEnemyWalkCost >= UNIFIED_UNREACHABLE_COST)
                return 0;
            const int eTurns = drop.minEnemyWalkCost == 0 ? 0 : (drop.minEnemyWalkCost + pMove - 1) / pMove;
            const int arriveTurn = actTurn + eTurns;
            if (arriveTurn >= H)
                return 0;
            int walkArriveTurn = H;
            if (pp.present && pp.tile != INVALID_TILE)
            {
                const int walkCost = enemyPathDistance(pKi, pp.tile);
                if (walkCost < UNIFIED_UNREACHABLE_COST)
                    walkArriveTurn = walkCost == 0 ? 0 : (walkCost + pMove - 1) / pMove;
            }
            if (arriveTurn >= walkArriveTurn)
                return 0;
            const double pHp = pp.realHp > 0.0 ? pp.realHp : static_cast<double>(UNIT_HP_STEPS);
            const MilliFunds pCap = static_cast<MilliFunds>(
                std::llround(static_cast<double>(pp.replacementCost) * (pHp / UNIFIED_HP_STEPS_DOUBLE)));
            const MilliFunds stake = drop.maxEnemyCapAtDrop > 0 ? std::min(pCap, drop.maxEnemyCapAtDrop) : pCap;
            const MilliFunds ferryVal = (stake * static_cast<MilliFunds>(H - arriveTurn)) / H;
            const MilliFunds walkVal = walkArriveTurn < H
                ? (stake * static_cast<MilliFunds>(H - walkArriveTurn)) / H
                : 0;
            return std::max<MilliFunds>(0, ferryVal - walkVal);
        };
        const auto dropValueFor = [&](int pKi, const FerryDropOption & drop, int actTurn,
                                      std::span<const std::uint8_t> claimedProps,
                                      std::vector<int> * usedPropsOut = nullptr) -> MilliFunds {
            return dropValueForImpl(dropValueForImpl, pKi, drop, actTurn, claimedProps, usedPropsOut, 0);
        };

        MilliFunds total = 0;
        std::vector<std::uint8_t> claimedProps(m_ferryProperties.size(), 0);
        for (const int capKi : capturingPassengers)
        {
            if (actorAlive.contains(capKi) && !actorAlive[capKi])
                continue;
            const auto dIt = actorDest.find(capKi);
            if (dIt == actorDest.end())
                continue;
            for (std::size_t pi = 0; pi < m_friendlyFerryPropEnd; ++pi)
            {
                if (m_ferryProperties[pi].tile == dIt->second)
                    claimedProps[pi] = 1;
            }
        }
        std::set<int> usedWaitingPassengers;
        std::set<int> claimedNestedTransports;
        std::vector<std::uint8_t> claimedEnemyProps(m_ferryProperties.size(), 0);
        std::set<int> usedEnemyWaitingPassengers;
        std::set<int> claimedEnemyNestedTransports;
        std::set<std::pair<int, int>> friendlyFinalTiles;
        for (int uKi = 0; uKi < static_cast<int>(m_local.units.size()); ++uKi)
        {
            const auto & up = m_local.units[static_cast<std::size_t>(uKi)];
            if (!up.present || up.enemy || loadingPassengers.contains(uKi))
                continue;
            if (actorAlive.contains(uKi) && !actorAlive[uKi])
                continue;
            const TilePoint dest = actorDest.contains(uKi) ? actorDest[uKi] : up.tile;
            if (dest != INVALID_TILE)
                friendlyFinalTiles.insert({dest.x, dest.y});
        }
        std::set<int> killedEnemies;
        for (const auto & [eKi, eHp] : eval.enemyAfterOwn)
        {
            if (eHp <= 0)
                killedEnemies.insert(eKi);
        }

        const auto standaloneTransportValue = [&](int innerTrKi) -> MilliFunds {
            for (const auto & innerInfo : m_friendlyTransports)
            {
                if (innerInfo.trKi != innerTrKi)
                    continue;
                const auto & innerPawn = m_local.units[static_cast<std::size_t>(innerTrKi)];
                const TilePoint innerDest = actorDest.contains(innerTrKi) ? actorDest[innerTrKi] : innerPawn.tile;
                if (innerDest.x < 0 || innerDest.x >= m_local.width || innerDest.y < 0 || innerDest.y >= m_local.height)
                    return 0;
                const std::size_t innerDestIdx = cellIdxOf(innerDest);
                MilliFunds sumVal = 0;
                for (const int cKi : effectiveCargoOf(innerTrKi))
                {
                    if (cKi < 0 || cKi >= static_cast<int>(m_local.units.size()))
                        continue;
                    const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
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
                        const int spentDelay = actorDest.contains(innerTrKi) ? 0 : 1;
                        const int sailTurns = spentDelay + (sailCost == 0 ? 0 : (sailCost + innerInfo.trMove - 1) / innerInfo.trMove);
                        const int actTurn = std::max(1, sailTurns) + (m_local.transporterRefresh ? 0 : 1);
                        bestC = std::max(bestC, dropValueFor(cKi, drop, actTurn, claimedProps, nullptr));
                    }
                    sumVal += bestC;
                }
                return sumVal;
            }
            return 0;
        };

        for (const auto & info : m_friendlyTransports)
        {
            const int trKi = info.trKi;
            const auto & trPawn = m_local.units[static_cast<std::size_t>(trKi)];

            // Symmetric enemy transport continuation (-D_enemy): killing the transport or blocking its drops prevents its threat.
            if (trPawn.enemy)
            {
                if (killedEnemies.contains(trKi) || claimedEnemyNestedTransports.contains(trKi))
                    continue;
                if (trPawn.tile.x < 0 || trPawn.tile.x >= m_local.width ||
                    trPawn.tile.y < 0 || trPawn.tile.y >= m_local.height)
                    continue;
                const std::size_t eTrIdx = cellIdxOf(trPawn.tile);
                const auto dropBlockedByUs = [&](const FerryDropOption & drop) -> bool {
                    return friendlyFinalTiles.contains({drop.dropTile.x, drop.dropTile.y}) ||
                           friendlyFinalTiles.contains({drop.unloadTile.x, drop.unloadTile.y});
                };
                if (!trPawn.loadedCargoKis.empty())
                {
                    for (const int cKi : trPawn.loadedCargoKis)
                    {
                        if (cKi < 0 || cKi >= static_cast<int>(m_local.units.size()))
                            continue;
                        const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
                        const int cGrid = pawnTravelGrid(cp);
                        const bool cargoAsCapper = hasNestedCapper(hasNestedCapper, cKi, 0);
                        MilliFunds bestVal = 0;
                        std::vector<int> bestProps;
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
                            std::vector<int> candProps;
                            const MilliFunds val = dropValueFor(cKi, drop, actTurn, claimedEnemyProps, &candProps);
                            if (val > bestVal)
                            {
                                bestVal = val;
                                bestProps = std::move(candProps);
                            }
                        }
                        if (bestVal > 0)
                        {
                            RelativeStockDetail::checkedSubtract(total, bestVal);
                            for (const int pi : bestProps)
                                claimedEnemyProps[static_cast<std::size_t>(pi)] = 1;
                        }
                    }
                    continue;
                }
                if (trPawn.loadedUnitCount > 0)
                    continue;
                MilliFunds bestEnemyStage = 0;
                int bestEnemyPass = NO_UNIT;
                std::vector<int> bestEnemyStageProps;
                for (const int pKi : trPawn.compatiblePassengerKis)
                {
                    if (killedEnemies.contains(pKi) || usedEnemyWaitingPassengers.contains(pKi))
                        continue;
                    const auto & pp = m_local.units[static_cast<std::size_t>(pKi)];
                    if (!pp.present || pp.carrying)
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
                        const int trMeetT = emb.trDistToEmbark[eTrIdx] == 0 ? 0
                            : (emb.trDistToEmbark[eTrIdx] + info.trMove - 1) / info.trMove;
                        const int pMeetT = emb.pDistToEmbark[pIdx] == 0 ? 0
                            : (emb.pDistToEmbark[pIdx] + pMove - 1) / pMove;
                        const int tLoad = std::max(trMeetT, pMeetT) + 1;
                        const int sailTurns = std::max(1, (emb.sailCostToBestDrop + info.trMove - 1) / info.trMove);
                        const int actTurn = tLoad + sailTurns + (m_local.transporterRefresh ? 0 : 1);
                        std::vector<int> candProps;
                        const MilliFunds val = dropValueFor(pKi, drop, actTurn, claimedEnemyProps, &candProps);
                        if (val > bestEnemyStage)
                        {
                            bestEnemyStage = val;
                            bestEnemyPass = pKi;
                            bestEnemyStageProps = std::move(candProps);
                        }
                    }
                }
                if (bestEnemyStage > 0 && bestEnemyPass != NO_UNIT)
                {
                    usedEnemyWaitingPassengers.insert(bestEnemyPass);
                    if (m_local.units[static_cast<std::size_t>(bestEnemyPass)].transportCapacity)
                        claimedEnemyNestedTransports.insert(bestEnemyPass);
                    RelativeStockDetail::checkedSubtract(total, bestEnemyStage);
                    for (const int pi : bestEnemyStageProps)
                        claimedEnemyProps[static_cast<std::size_t>(pi)] = 1;
                }
                continue;
            }

            if (loadingPassengers.contains(trKi) || claimedNestedTransports.contains(trKi))
                continue;
            const bool trSurvived = actorAlive.contains(trKi) ? actorAlive[trKi] : true;
            const TilePoint trDest = actorDest.contains(trKi) ? actorDest[trKi] : trPawn.tile;

            // Price newly-loaded passengers (and their nested cargo) killed if the transport itself dies in E0/vacate.
            const auto loadIt = loadingInto.find(trKi);
            if (!trSurvived)
            {
                if (loadIt != loadingInto.end())
                {
                    for (const int pKi : loadIt->second)
                    {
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

            // 1. Price ACTION_UNLOAD cargo delivered onto unloadTile this turn.
            int unloadedCargoKi = NO_UNIT;
            if (const auto uIt = unloadingFrom.find(trKi); uIt != unloadingFrom.end())
            {
                unloadedCargoKi = uIt->second.first;
                const TilePoint uTile = uIt->second.second;
                if (unloadedCargoKi >= 0 && unloadedCargoKi < static_cast<int>(m_local.units.size()))
                {
                    const auto & cp = m_local.units[static_cast<std::size_t>(unloadedCargoKi)];
                    const int cGrid = pawnTravelGrid(cp);
                    const bool newlyLoaded = loadingPassengers.contains(unloadedCargoKi);
                    const int actTurn = (m_local.transporterRefresh && !cp.cargoHasMoved && !newlyLoaded) ? 0 : 1;
                    const bool unloadAsCapper = hasNestedCapper(hasNestedCapper, unloadedCargoKi, 0);
                    // Build an on-the-spot drop entry for the exact chosen unloadTile.
                    FerryDropOption exactDrop;
                    exactDrop.dropTile = trDest;
                    exactDrop.unloadTile = uTile;
                    exactDrop.passengerGridId = cGrid;
                    exactDrop.forCapper = unloadAsCapper;
                    if (unloadAsCapper)
                    {
                        for (std::size_t pi = 0; pi < m_friendlyFerryPropEnd; ++pi)
                        {
                            const int d = gridTileDistance(
                                cGrid, uTile, m_ferryProperties[pi].tile, cp.transportCapacity && cp.loadingPlace > 0);
                            if (d < UNIFIED_UNREACHABLE_COST)
                                exactDrop.propWalkCosts.emplace_back(static_cast<int>(pi), d);
                        }
                        std::ranges::sort(exactDrop.propWalkCosts, [](const auto & a, const auto & b) {
                            return a.second < b.second;
                        });
                    }
                    else
                    {
                        int minE = UNIFIED_UNREACHABLE_COST;
                        for (const auto & fe : m_forwardEnemies)
                        {
                            const int d = gridTileDistance(cGrid, uTile, fe.initialTile, true);
                            if (d < minE) minE = d;
                            if (fe.cost > exactDrop.maxEnemyCapAtDrop) exactDrop.maxEnemyCapAtDrop = fe.cost;
                        }
                        exactDrop.minEnemyWalkCost = minE;
                    }
                    std::vector<int> usedProps;
                    const MilliFunds deliverVal = dropValueFor(
                        unloadedCargoKi, exactDrop, actTurn, claimedProps, &usedProps);
                    const MilliFunds e0Loss = cargoE0ExposureAt(unloadedCargoKi, uTile);
                    const MilliFunds netUnload = deliverVal - e0Loss;
                    RelativeStockDetail::checkedAdd(total, netUnload);
                    for (const int pi : usedProps)
                        claimedProps[static_cast<std::size_t>(pi)] = 1;
                }
            }

            // 2. Price carried cargo (pre-loaded and not unloaded, plus newly loaded this turn via ACTION_LOAD).
            const std::vector<int> aboardKis = effectiveCargoOf(trKi);

            if (!aboardKis.empty())
            {
                for (const int cKi : aboardKis)
                {
                    if (cKi < 0 || cKi >= static_cast<int>(m_local.units.size()))
                        continue;
                    const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
                    const int cGrid = pawnTravelGrid(cp);
                    const bool cargoAsCapper = hasNestedCapper(hasNestedCapper, cKi, 0);
                    const bool newlyLoaded = loadingPassengers.contains(cKi);
                    MilliFunds bestVal = 0;
                    std::vector<int> bestProps;
                    for (const auto & drop : info.drops)
                    {
                        if (drop.passengerGridId != cGrid || drop.forCapper != cargoAsCapper)
                            continue;
                        if (trDestIdx >= drop.trDistToDrop.size() ||
                            drop.trDistToDrop[trDestIdx] >= std::numeric_limits<std::int32_t>::max())
                            continue;
                        const int sailCost = drop.trDistToDrop[trDestIdx];
                        const int spentDelay = actorDest.contains(trKi) ? 0 : 1;
                        const int rawSailTurns = spentDelay + (sailCost == 0 ? 0 : (sailCost + info.trMove - 1) / info.trMove);
                        const int unloadTurn = std::max(1, rawSailTurns);
                        const bool canActSameTurn = m_local.transporterRefresh && !(unloadTurn == 0 && (newlyLoaded || cp.cargoHasMoved));
                        const int actTurn = unloadTurn + (canActSameTurn ? 0 : 1);
                        std::vector<int> candProps;
                        const MilliFunds val = dropValueFor(cKi, drop, actTurn, claimedProps, &candProps);
                        if (val > bestVal)
                        {
                            bestVal = val;
                            bestProps = std::move(candProps);
                        }
                    }
                    if (bestVal > 0)
                    {
                        RelativeStockDetail::checkedAdd(total, bestVal);
                        for (const int pi : bestProps)
                            claimedProps[static_cast<std::size_t>(pi)] = 1;
                    }
                }
                continue;
            }

            // 3. Empty transport staging: match best compatible waiting passenger (including nested transports & combat speedups).
            MilliFunds bestStageVal = 0;
            int bestPassengerKi = NO_UNIT;
            std::vector<int> bestStageProps;
            for (const int pKi : trPawn.compatiblePassengerKis)
            {
                if (usedWaitingPassengers.contains(pKi) || loadingPassengers.contains(pKi))
                    continue;
                if (actorAlive.contains(pKi) && !actorAlive[pKi])
                    continue;
                const auto & pp = m_local.units[static_cast<std::size_t>(pKi)];
                if (!pp.present || pp.carrying)
                    continue;
                const bool stageAsCapper = hasNestedCapper(hasNestedCapper, pKi, 0);
                const bool stageAsCombat = !stageAsCapper && hasNestedCombat(hasNestedCombat, pKi, 0);
                if (!stageAsCapper && !stageAsCombat)
                    continue;
                const TilePoint pDest = actorDest.contains(pKi) ? actorDest[pKi] : pp.tile;
                if (pDest.x < 0 || pDest.x >= m_local.width || pDest.y < 0 || pDest.y >= m_local.height)
                    continue;
                const int capWaitTurns = capturingRemTurns.contains(pKi) ? (capturingRemTurns[pKi] + 1) : 0;
                const int pGrid = pawnTravelGrid(pp);
                const int pMove = std::max(1, pp.movement);
                const std::size_t pDestIdx = cellIdxOf(pDest);
                const MilliFunds innerStandalone = (pp.transportCapacity && pp.loadingPlace > 0)
                    ? standaloneTransportValue(pKi) : 0;
                // Deduplicate embark choices by bestDropIdx keeping only minimum actTurn before scoring dropValueFor.
                std::vector<int> minActByDrop(info.drops.size(), UNIFIED_UNREACHABLE_COST);
                for (const auto & emb : info.embarks)
                {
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
                    const int trMeetT = trCost == 0 ? 0 : (trCost + info.trMove - 1) / info.trMove;
                    const int pMeetT = capWaitTurns + (pCost == 0 ? 0 : (pCost + pMove - 1) / pMove);
                    // Strictly 1+ turns behind loading on Turn 0 so ACTION_LOAD always dominates waiting at embark.
                    const int tLoad = std::max(trMeetT, pMeetT) + 1;
                    const int sailTurns = std::max(1, (emb.sailCostToBestDrop + info.trMove - 1) / info.trMove);
                    const int actTurn = tLoad + sailTurns + (m_local.transporterRefresh ? 0 : 1);
                    if (actTurn < H && actTurn < minActByDrop[dIdx])
                        minActByDrop[dIdx] = actTurn;
                }
                for (std::size_t dIdx = 0; dIdx < info.drops.size(); ++dIdx)
                {
                    if (minActByDrop[dIdx] >= H)
                        continue;
                    std::vector<int> candProps;
                    const MilliFunds val = dropValueFor(pKi, info.drops[dIdx], minActByDrop[dIdx], claimedProps, &candProps);
                    if (val > innerStandalone && val > bestStageVal)
                    {
                        bestStageVal = val;
                        bestPassengerKi = pKi;
                        bestStageProps = std::move(candProps);
                    }
                }
            }
            if (bestStageVal > 0 && bestPassengerKi != NO_UNIT)
            {
                usedWaitingPassengers.insert(bestPassengerKi);
                if (m_local.units[static_cast<std::size_t>(bestPassengerKi)].transportCapacity)
                    claimedNestedTransports.insert(bestPassengerKi);
                RelativeStockDetail::checkedAdd(total, bestStageVal);
                for (const int pi : bestStageProps)
                    claimedProps[static_cast<std::size_t>(pi)] = 1;
            }
        }
        return total;
    }

    UnifiedTeamEvaluator::~UnifiedTeamEvaluator()
    {
        if (!m_profileEnabled || m_evals <= 0)
            return;
        if (std::FILE * fp = std::fopen(m_profilePath, "a"))
        {
            const auto ms = [](std::int64_t ns) { return static_cast<double>(ns) / 1e6; };
            std::fprintf(fp,
                "evals=%d scored=%lld reused=%lld pruned=%d reply=%.1f hq=%.1f real=%.1f vac=%.1f f1=%.1f stock=%.1f fwd=%.1f den=%.1f own=%.1f trap=%.1f fac=%.1f rep=%.1f\n",
                m_evals, static_cast<long long>(m_profScored), static_cast<long long>(m_profReused), m_pruned,
                ms(m_profReplyNs), ms(m_profHqNs), ms(m_profRealizedNs), ms(m_profVacateNs),
                ms(m_profF1Ns), ms(m_profStockNs), ms(m_profFwdCovNs), ms(m_profDenialNs),
                ms(m_profOwnRiskNs), ms(m_profTrapNs), ms(m_profFactoryNs), ms(m_profRepairBrkNs));
            std::fclose(fp);
        }
    }

} // namespace Coordinator
