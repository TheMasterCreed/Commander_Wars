#include "ai/coordinator/unifiedteamvalue.h"
#include "ai/coordinator/coordinatorcommon.h"
#include "ai/coordinator/unifiedspecialactions.h"
#include <QFile>
#include <QLoggingCategory>
#include <QTextStream>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <limits>
#include <mutex>
#include <numeric>
#include <tuple>

namespace Coordinator
{
    namespace
    {
        constexpr double NO_SURVIVE_ZERO_HP = 0.0;
        constexpr std::size_t PREWARM_MAX_FLAT_DEFENSE_CELLS = 100'000;
        constexpr int MAX_WALLBREAK_FLOOR_TICKS = 1;
        constexpr int SILO_BLAST_HP_STEPS = UNIFIED_SILO_DAMAGE_STEPS;
        constexpr int SILO_BLAST_RADIUS = UNIFIED_SILO_BLAST_RADIUS;
        constexpr double NS_PER_MS = 1'000'000.0;
        constexpr std::size_t DEFAULT_ARENA_WORK_DECREMENT = 1;
        constexpr std::size_t MIN_POLICIES_RESERVED = 12;

        struct ScopedReplyModeGuard
        {
            CombatTerrain & local;
            TacticalReply prevPolicy;
            int prevTarget;
            std::int64_t * prevWorkLeft;
            int prevContainShooter;
            TilePoint prevContainFrom;

            ScopedReplyModeGuard(CombatTerrain & loc, TacticalReply pol, int tgt, std::int64_t * workPtr)
                : local(loc),
                  prevPolicy(loc.policy),
                  prevTarget(loc.replyTarget),
                  prevWorkLeft(loc.workLeft),
                  prevContainShooter(loc.containShooter),
                  prevContainFrom(loc.containFrom)
            {
                local.policy = pol;
                local.replyTarget = tgt;
                local.workLeft = workPtr;
                local.containShooter = NO_UNIT;
                local.containFrom = INVALID_TILE;
            }

            ~ScopedReplyModeGuard()
            {
                local.policy = prevPolicy;
                local.replyTarget = prevTarget;
                local.workLeft = prevWorkLeft;
                local.containShooter = prevContainShooter;
                local.containFrom = prevContainFrom;
            }
        };

        bool isLoadBundleAction(const ActionBundle & b)
        {
            return isTransportLoadBundle(b);
        }

        bool sameEvalOutcome(const ReplyPassEvaluation & a, const ReplyPassEvaluation & b)
        {
            if (a.actors.size() != b.actors.size() || a.shots.size() != b.shots.size() ||
                a.combatLocations.size() != b.combatLocations.size())
                return false;
            for (std::size_t i = 0; i < a.actors.size(); ++i)
            {
                if (a.actors[i].stepsAfterReply != b.actors[i].stepsAfterReply ||
                    a.actors[i].ownShot.target != b.actors[i].ownShot.target ||
                    a.actors[i].ownShot.targetAfter != b.actors[i].ownShot.targetAfter ||
                    a.actors[i].ownShot.counterCapital != b.actors[i].ownShot.counterCapital)
                    return false;
            }
            for (std::size_t i = 0; i < a.shots.size(); ++i)
            {
                if (a.shots[i].shooterIndex != b.shots[i].shooterIndex ||
                    a.shots[i].target != b.shots[i].target ||
                    a.shots[i].firingTile != b.shots[i].firingTile ||
                    a.shots[i].realBefore != b.shots[i].realBefore ||
                    a.shots[i].realAfter != b.shots[i].realAfter ||
                    a.shots[i].hpStepsAfter != b.shots[i].hpStepsAfter)
                    return false;
            }
            for (std::size_t i = 0; i < a.combatLocations.size(); ++i)
            {
                if (a.combatLocations[i] != b.combatLocations[i])
                    return false;
            }
            return a.realAfterReply == b.realAfterReply && a.enemyAfterOwn == b.enemyAfterOwn &&
                a.enemyReplyHp == b.enemyReplyHp;
        }
    } // namespace

    MilliFunds TeamEconomicLedger::total() const
    {
        MilliFunds sum = realizedMaterial;
        checkedAdd(sum, postReplyPropertyAndStrategicPhi);
        checkedAdd(sum, forwardCombatPhi);
        checkedAdd(sum, productionOpenSitePhi);
        checkedAdd(sum, repairAndFuelPhi);
        checkedAdd(sum, transportMarginalPhi);
        checkedAdd(sum, breakableTerrainPhi);
        checkedAdd(sum, stealthUncertaintyPhi);
        return sum;
    }

    std::tuple<TerminalClass, MilliFunds, std::int32_t, std::int64_t> UnifiedTeamScore::rankingKey() const
    {
        return {std::get<0>(worstHqRank), worstEconomicValue, -abandonedCapturePoints, geodesicProgress};
    }

    bool UnifiedTeamScore::strictlyBetterThan(const UnifiedTeamScore & other) const
    {
        if (!other.valid)
            return valid;
        if (!valid)
            return false;
        return rankingKey() > other.rankingKey();
    }

    bool UnifiedTeamScore::notBetterThan(const UnifiedTeamScore & floor) const
    {
        if (!valid || !floor.valid)
            return false;
        return rankingKey() <= floor.rankingKey();
    }

    std::vector<PlanRowAction> buildPostReplyStockActions(
        const MasterAssignmentProblem & problem,
        const BattlefieldKnowledge & knowledge,
        const ReplyPassEvaluation & eval)
    {
        (void)knowledge;
        std::vector<PlanRowAction> actions;
        actions.reserve(eval.actors.size());
        for (const auto & actor : eval.actors)
        {
            if (actor.stockRow == NO_STOCK_ROW)
                continue;
            const auto & member = problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            const bool alive = actor.stepsAfterReply > 0 && !isLoadBundleAction(cand.source.bundle);
            actions.push_back(PlanRowAction{
                .row = actor.stockRow,
                .destination = cand.destination,
                .captures = cand.capture.has_value(),
                .stepsLost = std::max(0, UNIT_HP_STEPS - std::max(0, actor.stepsAfterReply)),
                .destroyed = !alive,
            });
        }
        return actions;
    }

    int mostValuableExposedUnit(
        const MasterAssignmentProblem & problem,
        const CombatTerrain & local,
        std::span<const int> choices)
    {
        const std::vector<int> list = allExposedUnits(problem, local, choices);
        return list.empty() ? NO_UNIT : list.front();
    }

    std::vector<int> allExposedUnits(
        const MasterAssignmentProblem & problem,
        const CombatTerrain & local,
        std::span<const int> choices)
    {
        std::vector<std::pair<MilliFunds, int>> ranked;
        const auto & actors = problem.actors();
        ranked.reserve(actors.size());
        for (const auto & member : actors)
        {
            const int slot = member.canonicalSlot;
            if (slot < 0 || static_cast<std::size_t>(slot) >= choices.size())
                continue;
            const int opt = choices[static_cast<std::size_t>(slot)];
            if (opt < 0 || static_cast<std::size_t>(opt) >= member.candidates.size())
                continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
            if (!cand.source.replyFacts || !cand.source.replyFacts->tile ||
                cand.source.replyFacts->tile->shooters.empty())
                continue;
            const int ki = member.knowledgeUnitIndex;
            if (ki < 0 || static_cast<std::size_t>(ki) >= local.units.size())
                continue;
            ranked.emplace_back(local.units[static_cast<std::size_t>(ki)].replacementCost, member.engineUnitId);
        }
        for (const auto & obs : local.observedDefenders)
        {
            if (obs.facts && obs.facts->tile && !obs.facts->tile->shooters.empty())
                ranked.emplace_back(obs.cost, obs.engineUnitId);
        }
        std::stable_sort(ranked.begin(), ranked.end(), [](const auto & a, const auto & b) {
            if (a.first != b.first)
                return a.first > b.first;
            return a.second < b.second;
        });
        std::vector<int> out;
        out.reserve(ranked.size());
        for (const auto & [s, unitId] : ranked)
        {
            (void)s;
            out.push_back(unitId);
        }
        return out;
    }

    std::vector<int> allExposedActiveCappers(
        const MasterAssignmentProblem & problem,
        const BattlefieldKnowledge & knowledge,
        const CombatTerrain & local,
        std::span<const int> choices)
    {
        std::vector<std::pair<MilliFunds, int>> ranked;
        for (const auto & member : problem.actors())
        {
            if (member.stockRow == NO_STOCK_ROW)
                continue;
            const int slot = member.canonicalSlot;
            if (slot < 0 || static_cast<std::size_t>(slot) >= choices.size())
                continue;
            const int opt = choices[static_cast<std::size_t>(slot)];
            if (opt < 0 || static_cast<std::size_t>(opt) >= member.candidates.size())
                continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
            if (!cand.capture.has_value() || cand.capture->turnsUntilOwned <= 0 ||
                !cand.source.replyFacts || !cand.source.replyFacts->tile ||
                cand.source.replyFacts->tile->shooters.empty())
                continue;
            const int ki = member.knowledgeUnitIndex;
            const MilliFunds cost = (ki >= 0 && static_cast<std::size_t>(ki) < local.units.size())
                ? local.units[static_cast<std::size_t>(ki)].replacementCost
                : cand.source.actor.replacementCost;
            ranked.emplace_back(cost, member.engineUnitId);
        }
        for (const auto & obs : local.observedDefenders)
        {
            if (!obs.facts || !obs.facts->tile || obs.facts->tile->shooters.empty())
                continue;
            if (obs.knowledgeIndex >= 0 && static_cast<std::size_t>(obs.knowledgeIndex) < knowledge.units().size() &&
                knowledge.units()[static_cast<std::size_t>(obs.knowledgeIndex)].capturePoints > 0)
            {
                ranked.emplace_back(obs.cost, obs.engineUnitId);
            }
        }
        std::stable_sort(ranked.begin(), ranked.end(), [](const auto & a, const auto & b) {
            if (a.first != b.first)
                return a.first > b.first;
            return a.second < b.second;
        });
        std::vector<int> out;
        out.reserve(ranked.size());
        for (const auto & [s, unitId] : ranked)
        {
            (void)s;
            out.push_back(unitId);
        }
        return out;
    }

    namespace TeamValueDetail
    {
        int turnSteppedTurns(std::int32_t state, int movePoints)
        {
            if (state <= 0)
                return 0;
            const int mp = std::max(1, movePoints);
            return (state + mp - 1) / mp;
        }

        int turnSteppedExtraTurns(std::int32_t state, int movePoints)
        {
            const int t = turnSteppedTurns(state, movePoints);
            return t > 0 ? (t - 1) : 0;
        }

        int transportSailStartTurn(int trArriveTurn, int passArriveTurn)
        {
            if (trArriveTurn <= 0 && passArriveTurn <= 0)
                return 0;
            return std::max(trArriveTurn + 1, passArriveTurn);
        }

        MilliFunds ProjectedArmyCapacity::deployedCombatCapAt(bool enemySide, int turn) const noexcept
        {
            const MilliFunds live = enemySide ? enemyLiveCombatCap : ownLiveCombatCap;
            const MilliFunds rate = enemySide ? enemyPerTurnProd : ownPerTurnProd;
            const MilliFunds cap = live + rate * static_cast<MilliFunds>(std::max(0, turn));
            return std::max<MilliFunds>(0, cap);
        }

        MilliFunds ProjectedArmyCapacity::projectedSiloSwingAt(bool attackerIsEnemy, int arrivalTurn) const noexcept
        {
            (void)attackerIsEnemy;
            (void)arrivalTurn;
            return 0;
        }

        ProjectedArmyCapacity buildProjectedArmyCapacity(
            const CombatTerrain & local,
            const BattlefieldKnowledge & knowledge,
            std::span<const PropertyFacts> properties,
            const UnifiedProductionModel * prodModel)
        {
            ProjectedArmyCapacity cap;
            for (const auto & u : local.units)
            {
                if (!u.present || u.replacementCost <= 0)
                    continue;
                const double hp = u.realHp >= 0.0 ? u.realHp : UNIFIED_HP_STEPS_DOUBLE;
                const MilliFunds c = combatCapitalLoss(u.replacementCost, hp, NO_SURVIVE_ZERO_HP);
                if (u.enemy)
                    checkedAdd(cap.enemyLiveCombatCap, c);
                else
                    checkedAdd(cap.ownLiveCombatCap, c);
            }
            for (const auto & prop : properties)
            {
                if (!prop.canProduce)
                    continue;
                const Relation rel = knowledge.relation(prop.ownerId);
                const MilliFunds inc = std::max<MilliFunds>(0, toMilliFunds(prop.rawIncomePerTurn));
                if (rel == Relation::Enemy)
                {
                    ++cap.enemySiteCap;
                    checkedAdd(cap.enemyPerTurnProd, inc);
                }
                else if (rel == Relation::Own || rel == Relation::Allied)
                {
                    ++cap.ownSiteCap;
                    checkedAdd(cap.ownPerTurnProd, inc);
                }
            }
            if (prodModel != nullptr && prodModel->valid())
            {
                cap.ownInitFunds = prodModel->input().currentFunds;
                for (const auto & t : prodModel->input().templates)
                {
                    if (t.cost > cap.ownMaxBuildCost)
                        cap.ownMaxBuildCost = t.cost;
                }
            }
            cap.enemyInitFunds = std::max<MilliFunds>(0, local.enemyFunds);
            return cap;
        }

        namespace
        {
            void prepareBipartiteFlowGraph(std::size_t leftCount, std::size_t rightCount,
                                           std::span<const BipartiteFlowArc> arcs, BipartiteFlowScratch & scratch)
            {
                constexpr int source = 0;
                constexpr int leftBase = 1;
                const int rightBase = leftBase + static_cast<int>(leftCount);
                const int sink = rightBase + static_cast<int>(rightCount);
                const auto nodeCount = static_cast<std::size_t>(sink) + 1;
                scratch.adjacencyOffsets.assign(nodeCount + 1, 0);
                scratch.edges.clear();
                scratch.tracked.clear();
                scratch.pot.assign(nodeCount, BIPARTITE_FLOW_INF);
                scratch.pot[source] = 0;
                const auto pushArc = [&](int u, int v, std::int64_t cap, std::int64_t cost) {
                    const int fwd = static_cast<int>(scratch.edges.size());
                    const int rev = fwd + 1;
                    scratch.edges.push_back({v, rev, cap, cost});
                    scratch.edges.push_back({u, fwd, 0, -cost});
                    ++scratch.adjacencyOffsets[static_cast<std::size_t>(u) + 1];
                    ++scratch.adjacencyOffsets[static_cast<std::size_t>(v) + 1];
                    return static_cast<std::size_t>(fwd);
                };
                // The initial positive-capacity graph is a DAG ordered by layer.
                // Its shortest-path potentials take one pass over the forward arcs.
                for (std::size_t li = 0; li < leftCount; ++li)
                {
                    const int left = leftBase + static_cast<int>(li);
                    pushArc(source, left, BIPARTITE_FLOW_SCALE, 0);
                    scratch.pot[static_cast<std::size_t>(left)] = 0;
                }
                for (const auto & a : arcs)
                {
                    if (a.left >= leftCount || a.right >= rightCount || a.cap <= 0 || a.unitProfitFull <= 0)
                        continue;
                    const int right = rightBase + static_cast<int>(a.right);
                    const auto edge = pushArc(leftBase + static_cast<int>(a.left), right, a.cap, -a.unitProfitFull);
                    scratch.tracked.push_back({edge, a.left, a.right, a.cap, a.unitProfitFull});
                    auto & potential = scratch.pot[static_cast<std::size_t>(right)];
                    potential = std::min(potential, -a.unitProfitFull);
                }
                auto & sinkPotential = scratch.pot[static_cast<std::size_t>(sink)];
                for (std::size_t ri = 0; ri < rightCount; ++ri)
                {
                    const int right = rightBase + static_cast<int>(ri);
                    pushArc(right, sink, BIPARTITE_FLOW_SCALE, 0);
                    sinkPotential = std::min(sinkPotential, scratch.pot[static_cast<std::size_t>(right)]);
                }
                for (auto & potential : scratch.pot)
                {
                    if (potential >= BIPARTITE_FLOW_INF)
                        potential = 0;
                }
                std::partial_sum(scratch.adjacencyOffsets.begin(), scratch.adjacencyOffsets.end(),
                                 scratch.adjacencyOffsets.begin());
                scratch.adjacencyCursor = scratch.adjacencyOffsets;
                scratch.adjacencyEdges.resize(scratch.edges.size());
                // The old adjacency lists visited each node's edges in insertion order.
                for (std::size_t i = 0; i < scratch.edges.size(); ++i)
                {
                    const auto reverse = static_cast<std::size_t>(scratch.edges[i].rev);
                    const auto sourceNode = static_cast<std::size_t>(scratch.edges[reverse].to);
                    scratch.adjacencyEdges[scratch.adjacencyCursor[sourceNode]++] = static_cast<int>(i);
                }
            }

            constexpr std::size_t FLOW_FRONTIER_WORD_BITS = std::numeric_limits<std::uint64_t>::digits;

            int takeBipartiteFrontierNode(BipartiteFlowScratch & scratch)
            {
                std::int64_t nearest = BIPARTITE_FLOW_INF;
                std::size_t next = scratch.dist.size();
                for (std::size_t word = 0; word < scratch.frontierWords.size(); ++word)
                {
                    auto active = scratch.frontierWords[word];
                    while (active != 0)
                    {
                        const auto node = word * FLOW_FRONTIER_WORD_BITS + static_cast<std::size_t>(std::countr_zero(active));
                        if (scratch.dist[node] < nearest)
                        {
                            nearest = scratch.dist[node];
                            next = node;
                        }
                        active &= active - 1;
                    }
                }
                if (next == scratch.dist.size())
                    return -1;
                scratch.frontierWords[next / FLOW_FRONTIER_WORD_BITS] &=
                    ~(std::uint64_t{1} << (next % FLOW_FRONTIER_WORD_BITS));
                return static_cast<int>(next);
            }

            void findBipartiteShortestPaths(BipartiteFlowScratch & scratch)
            {
                const auto nodeCount = scratch.pot.size();
                scratch.dist.assign(nodeCount, BIPARTITE_FLOW_INF);
                scratch.parentNode.assign(nodeCount, -1);
                scratch.parentEdge.assign(nodeCount, -1);
                scratch.visited.assign(nodeCount, 0);
                scratch.frontierWords.assign((nodeCount + FLOW_FRONTIER_WORD_BITS - 1) / FLOW_FRONTIER_WORD_BITS, 0);
                scratch.dist.front() = 0;
                scratch.frontierWords.front() = 1;
                // Visit only discovered, unsettled nodes in their original tie order.
                for (int next = takeBipartiteFrontierNode(scratch); next >= 0;
                     next = takeBipartiteFrontierNode(scratch))
                {
                    const auto u = static_cast<std::size_t>(next);
                    const auto distance = scratch.dist[u];
                    scratch.visited[u] = 1;
                    for (auto i = scratch.adjacencyOffsets[u]; i < scratch.adjacencyOffsets[u + 1]; ++i)
                    {
                        const auto edgeIndex = scratch.adjacencyEdges[i];
                        const auto & edge = scratch.edges[static_cast<std::size_t>(edgeIndex)];
                        const auto target = static_cast<std::size_t>(edge.to);
                        if (edge.cap <= 0 || scratch.visited[target] != 0)
                            continue;
                        const auto reduced = distance + edge.cost + scratch.pot[u] - scratch.pot[target];
                        if (reduced < scratch.dist[target])
                        {
                            scratch.dist[target] = reduced;
                            scratch.parentNode[target] = next;
                            scratch.parentEdge[target] = edgeIndex;
                            scratch.frontierWords[target / FLOW_FRONTIER_WORD_BITS] |=
                                std::uint64_t{1} << (target % FLOW_FRONTIER_WORD_BITS);
                        }
                    }
                }
            }
        }

        MilliFunds solveMaxWeightBipartiteFlowWithScratch(
            std::size_t leftCount,
            std::size_t rightCount,
            std::span<const BipartiteFlowArc> arcs,
            BipartiteFlowScratch & scratch)
        {
            scratch.leftProfit.assign(leftCount, 0);
            scratch.rightProfit.assign(rightCount, 0);
            scratch.leftUsedFlow.assign(leftCount, 0);
            scratch.rightUsedFlow.assign(rightCount, 0);
            scratch.leftPrimaryRight.assign(leftCount, -1);
            scratch.leftPrimaryFlow.assign(leftCount, 0);
            if (leftCount == 0 || rightCount == 0 || arcs.empty())
                return 0;

            constexpr int source = 0;
            const int sink = 1 + static_cast<int>(leftCount) + static_cast<int>(rightCount);
            const int nodeCount = sink + 1;
            prepareBipartiteFlowGraph(leftCount, rightCount, arcs, scratch);
            MilliFunds totalProfit = 0;
            for (;;)
            {
                findBipartiteShortestPaths(scratch);
                if (scratch.parentNode[static_cast<std::size_t>(sink)] < 0)
                    break;
                for (int u = 0; u < nodeCount; ++u)
                {
                    if (scratch.dist[static_cast<std::size_t>(u)] < BIPARTITE_FLOW_INF)
                        scratch.pot[static_cast<std::size_t>(u)] += scratch.dist[static_cast<std::size_t>(u)];
                }
                if (scratch.pot[static_cast<std::size_t>(sink)] - scratch.pot[static_cast<std::size_t>(source)] >= 0)
                    break;

                std::int64_t push = BIPARTITE_FLOW_INF;
                for (int v = sink; v != source; v = scratch.parentNode[static_cast<std::size_t>(v)])
                {
                    const int ei = scratch.parentEdge[static_cast<std::size_t>(v)];
                    push = std::min(push, scratch.edges[static_cast<std::size_t>(ei)].cap);
                }
                if (push <= 0 || push >= BIPARTITE_FLOW_INF)
                    break;
                for (int v = sink; v != source; v = scratch.parentNode[static_cast<std::size_t>(v)])
                {
                    const int ei = scratch.parentEdge[static_cast<std::size_t>(v)];
                    const int rev = scratch.edges[static_cast<std::size_t>(ei)].rev;
                    scratch.edges[static_cast<std::size_t>(ei)].cap -= push;
                    scratch.edges[static_cast<std::size_t>(rev)].cap += push;
                }
            }

            for (const auto & tr : scratch.tracked)
            {
                const std::int64_t flow = tr.initCap - scratch.edges[tr.edgeIdx].cap;
                if (flow <= 0)
                    continue;
                const MilliFunds contrib = (tr.unitProfitFull * flow) / BIPARTITE_FLOW_SCALE;
                checkedAdd(totalProfit, contrib);
                checkedAdd(scratch.leftProfit[tr.left], contrib);
                checkedAdd(scratch.rightProfit[tr.right], contrib);
                scratch.leftUsedFlow[tr.left] += flow;
                scratch.rightUsedFlow[tr.right] += flow;
                if (flow > scratch.leftPrimaryFlow[tr.left])
                {
                    scratch.leftPrimaryFlow[tr.left] = flow;
                    scratch.leftPrimaryRight[tr.left] = static_cast<int>(tr.right);
                }
            }
            return totalProfit;
        }

        MilliFunds hqEliminationCascadeValue(
            const std::vector<CombatPawn> & units,
            const BattlefieldKnowledge & knowledge,
            std::span<const PropertyFacts> properties,
            const PropertyFacts & prop,
            int horizon)
        {
            if (prop.objective != ObjectiveKind::Headquarters || prop.ownerId == NO_OWNER || horizon <= 0)
                return 0;
            const Relation rel = knowledge.relation(prop.ownerId);
            if (rel == Relation::Neutral)
                return 0;
            int ownerHqs = 0;
            MilliFunds ownerPropIncome = 0;
            for (const auto & p : properties)
            {
                if (p.ownerId != prop.ownerId)
                    continue;
                if (p.objective == ObjectiveKind::Headquarters)
                    ++ownerHqs;
                if (p.buildingId != QLatin1String(SILO_ROCKET_BUILDING_ID))
                    checkedAdd(ownerPropIncome, std::max<MilliFunds>(0, toMilliFunds(p.rawIncomePerTurn)));
            }
            if (ownerHqs != 1)
                return 0;
            const bool enemyOwner = (rel == Relation::Enemy);
            MilliFunds unitCap = 0;
            for (const auto & u : units)
            {
                if (!u.present || u.enemy != enemyOwner || u.replacementCost <= 0)
                    continue;
                const double hp = u.realHp >= 0.0 ? u.realHp : UNIFIED_HP_STEPS_DOUBLE;
                checkedAdd(
                    unitCap, combatCapitalLoss(u.replacementCost, hp, NO_SURVIVE_ZERO_HP) + u.loadedCargoCost);
            }
            // Fix Class-2 Horizon Conservation leak: scale property income stream via scalePaybackToRelevanceHorizon.
            const MilliFunds scaledPropCascade = scalePaybackToRelevanceHorizon(ownerPropIncome * horizon, horizon);
            return unitCap + scaledPropCascade;
        }

        bool resolveActorPlanFlags(const CandidateBundle & cand, bool & isLoadBundleOut, bool & firedWeaponOut)
        {
            isLoadBundleOut = isLoadBundleAction(cand.bundle);
            firedWeaponOut = false;
            for (const auto & c : cand.bundle.components)
            {
                if (c.kind == ComponentKind::Fire)
                    firedWeaponOut = true;
            }
            return !isLoadBundleOut;
        }
    } // namespace TeamValueDetail

    struct UnifiedTeamEvaluator::EvaluationProfile
    {
        enum class Phase
        {
            Construct,
            InitFastCache,
            InitStaticCache,
            CombatCallbacks,
            OwnFireWarm,
            CombatTableFinish,
            ProductionWarm,
            PathCachePublish,
            ReplacementPaths,
            WorkerConstruct,
            Reply,
            Realized,
            Vacate,
            F1,
            Forward,
            Stock,
            StrategicRisk,
            Headquarters,
            Factory,
            Repair,
            Transport,
            Breakable,
            Stealth,
            Count
        };

        using Clock = std::chrono::steady_clock;
        using Durations = std::array<std::int64_t, static_cast<std::size_t>(Phase::Count)>;

        struct WorkerTotals
        {
            std::mutex mutex;
            Durations durations{};
        };

        struct Timer
        {
            Timer(EvaluationProfile * profile, Phase phase)
                : m_profile(profile), m_phase(phase)
            {
                if (m_profile != nullptr)
                    m_start = Clock::now();
            }

            ~Timer()
            {
                finish();
            }

            Timer(const Timer &) = delete;
            Timer & operator=(const Timer &) = delete;

            void next(Phase phase)
            {
                if (m_profile == nullptr)
                    return;
                const auto now = Clock::now();
                record(now);
                m_phase = phase;
                m_start = now;
            }

            void finish()
            {
                if (m_profile == nullptr)
                    return;
                record(Clock::now());
                m_profile = nullptr;
            }

        private:
            void record(Clock::time_point now) const
            {
                m_profile->record(m_phase, now - m_start);
            }

            EvaluationProfile * m_profile;
            Phase m_phase;
            Clock::time_point m_start{};
        };

        struct UnprofiledTimer
        {
            void next(Phase) const noexcept {}
            void finish() const noexcept {}
        };

        explicit EvaluationProfile(QString outputPath)
            : path(std::move(outputPath)), workers(std::make_shared<WorkerTotals>())
        {
        }

        explicit EvaluationProfile(std::shared_ptr<WorkerTotals> totals)
            : workers(std::move(totals))
        {
        }

        void record(Phase phase, Clock::duration time)
        {
            durations[static_cast<std::size_t>(phase)] +=
                std::chrono::duration_cast<std::chrono::nanoseconds>(time).count();
        }

        void mergeWorker() const
        {
            const std::lock_guard lock(workers->mutex);
            for (std::size_t i = 0; i < durations.size(); ++i)
                workers->durations[i] += durations[i];
        }

        void write(int evals, int pruned, bool repairReplacementBudgetExhausted) const
        {
            QFile file(path);
            if (!file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text))
            {
                qWarning("Failed to open unified evaluator profile file %s: %s",
                         qPrintable(path), qPrintable(file.errorString()));
                return;
            }
            static constexpr std::array phases{
                std::pair{Phase::Construct, "ctor_body_inclusive"},
                std::pair{Phase::InitFastCache, "ctor_fast_cache"}, std::pair{Phase::InitStaticCache, "ctor_static_cache"},
                std::pair{Phase::CombatCallbacks, "warm_callbacks"}, std::pair{Phase::OwnFireWarm, "warm_own_fire"},
                std::pair{Phase::CombatTableFinish, "warm_combat_finish"}, std::pair{Phase::ProductionWarm, "warm_production"},
                std::pair{Phase::PathCachePublish, "warm_path_publish"}, std::pair{Phase::ReplacementPaths, "warm_replacement_paths"},
                std::pair{Phase::WorkerConstruct, "clone_setup"},
                std::pair{Phase::Reply, "reply"}, std::pair{Phase::Realized, "realized"},
                std::pair{Phase::Vacate, "vacate"}, std::pair{Phase::F1, "f1"},
                std::pair{Phase::Forward, "fwd"}, std::pair{Phase::Stock, "stock"},
                std::pair{Phase::StrategicRisk, "strategic_risk"}, std::pair{Phase::Headquarters, "hq"},
                std::pair{Phase::Factory, "factory"}, std::pair{Phase::Repair, "repair"},
                std::pair{Phase::Transport, "transport"}, std::pair{Phase::Breakable, "breakable"},
                std::pair{Phase::Stealth, "stealth"}};
            static_assert(phases.size() == std::tuple_size_v<Durations>);
            Durations workerDurations;
            {
                const std::lock_guard lock(workers->mutex);
                workerDurations = workers->durations;
            }
            QTextStream out(&file);
            // Worker columns are attributed to worker evaluators, including clone setup on
            // the dispatch thread. Evaluation intervals can overlap and include discarded trials.
            out << "profile_version=3 accepted_evals=" << evals << " accepted_pruned=" << pruned
                << " repair_replacement_budget_exhausted=" << static_cast<int>(repairReplacementBudgetExhausted);
            for (const auto & [phase, name] : phases)
            {
                const auto index = static_cast<std::size_t>(phase);
                out << " main_" << name << "_elapsed_ms="
                    << static_cast<double>(durations[index]) / NS_PER_MS;
                out << " worker_" << name << "_elapsed_sum_ms="
                    << static_cast<double>(workerDurations[index]) / NS_PER_MS;
            }
            out << '\n';
            file.flush();
        }

        QString path;
        std::shared_ptr<WorkerTotals> workers;
        Durations durations{};
    };

    struct EvalCoreHelper
    {
        static std::optional<MilliFunds> realizedUnderDeterrence(
            const UnifiedTeamEvaluator & self,
            const ReplyPassEvaluation & eval,
            const VacateRetaliationResult & vacate,
            const F1RetaliationResult & f1Res,
            std::span<const int> deterredShooters)
        {
            std::optional<MilliFunds> realized = self.computeUnifiedRealizedMaterial(eval);
            if (!realized.has_value())
                return std::nullopt;
            MilliFunds total = *realized;
            checkedSubtract(total, vacate.totalLoss);
            if (deterredShooters.empty())
            {
                checkedAdd(total, f1Res.minimaxTotal);
                return total;
            }
            MilliFunds detE0SumAll = 0;
            for (const auto & [e, cap] : f1Res.deterredE0RealizedByShooter)
                checkedAdd(detE0SumAll, cap);
            checkedAdd(total, std::max<MilliFunds>(0, f1Res.minimaxTotal - detE0SumAll));
            for (const int e : deterredShooters)
            {
                if (const auto it = f1Res.deterredE0RealizedByShooter.find(e);
                    it != f1Res.deterredE0RealizedByShooter.end())
                    checkedAdd(total, it->second);
            }
            for (const auto & [e, f1Net] : f1Res.deterredF1NetByShooter)
            {
                if (std::ranges::find(deterredShooters, e) == deterredShooters.end())
                    checkedAdd(total, f1Net);
            }
            return total;
        }

        static MilliFunds computeBestSiloValue(
            const UnifiedTeamEvaluator & self, bool forEnemySide)
        {
            MilliFunds best = 0;
            for (std::size_t ti = 0; ti < self.m_local.units.size(); ++ti)
            {
                const auto & tp = self.m_local.units[ti];
                if (!tp.present || tp.enemy == forEnemySide || tp.tile == INVALID_TILE)
                    continue;
                for (int dy = -SILO_BLAST_RADIUS; dy <= SILO_BLAST_RADIUS; ++dy)
                {
                    for (int dx = -SILO_BLAST_RADIUS; dx <= SILO_BLAST_RADIUS; ++dx)
                    {
                        if (std::abs(dx) + std::abs(dy) > SILO_BLAST_RADIUS)
                            continue;
                        const TilePoint center{tp.tile.x + dx, tp.tile.y + dy};
                        if (center.x < 0 || center.x >= self.m_local.width || center.y < 0 || center.y >= self.m_local.height)
                            continue;
                        MilliFunds net = 0;
                        for (const auto & u : self.m_local.units)
                        {
                            if (!u.present || u.replacementCost <= 0 || u.tile == INVALID_TILE)
                                continue;
                            if (manhattanDistance(center, u.tile) > SILO_BLAST_RADIUS)
                                continue;
                            const double curHp = u.realHp >= 0.0 ? u.realHp : UNIFIED_HP_STEPS_DOUBLE;
                            const double afterHp = self.m_local.specialDestruction
                                ? std::max(0.0, curHp - static_cast<double>(SILO_BLAST_HP_STEPS))
                                : std::max(1.0, curHp - static_cast<double>(SILO_BLAST_HP_STEPS));
                            const MilliFunds loss = combatCapitalLoss(u.replacementCost, curHp, afterHp);
                            if (u.enemy != forEnemySide)
                                checkedAdd(net, loss);
                            else
                                checkedSubtract(net, loss);
                        }
                        best = std::max(best, net);
                    }
                }
            }
            return best;
        }

        template <typename PhaseTimer>
        static UnifiedTeamScore evaluateOutcomeWithTiming(
            PhaseTimer & profile,
            UnifiedTeamEvaluator & self,
            const ReplyPassEvaluation & eval,
            std::span<const int> vacateKills,
            const VacateRetaliationResult & vacate,
            const F1RetaliationResult & f1Res,
            std::span<const int> deterredShooters,
            std::int32_t abandonedCapPts,
            std::int64_t geoProgress)
        {
            UnifiedTeamScore score;
            score.valid = true;
            using Profile = UnifiedTeamEvaluator::EvaluationProfile;

            const auto realizedOpt = realizedUnderDeterrence(self, eval, vacate, f1Res, deterredShooters);
            if (!realizedOpt.has_value())
            {
                score.valid = false;
                return score;
            }
            profile.next(Profile::Phase::Forward);
            const auto state = self.buildPostReplyBoardState(eval, vacateKills, deterredShooters);
            const F1RetaliationResult * fwdF1 = deterredShooters.empty() ? &f1Res : nullptr;
            // Compute forward combat first so m_fast->overmatch reflects the current outcome for stock/risk/transport.
            const MilliFunds fwdCov = self.computeSideForwardCombat(eval, state, fwdF1, vacateKills, false, false);

            profile.next(Profile::Phase::Stock);
            self.m_strategicTravelBudgetExhausted = false;
            const MilliFunds postStock = self.cachedPostReplyStock(eval, vacateKills, deterredShooters);
            if (self.m_strategicTravelBudgetExhausted)
                return {};
            profile.next(Profile::Phase::StrategicRisk);
            MilliFunds enemyDenialTelemetry = 0;
            const auto [hqSafe, enemyStratRisk] = self.computeEnemyStrategicPropertyRisk(
                eval, state, vacateKills, &enemyDenialTelemetry);
            if (self.m_strategicTravelBudgetExhausted)
                return {};
            profile.next(Profile::Phase::Headquarters);
            score.worstHqRank = {TerminalClass::Unresolved, 0, 0, 0};
            if (deterredShooters.empty() && self.m_hqRankFn)
            {
                const auto hqRank = self.m_hqRankFn(eval);
                if (hqRank.has_value())
                    score.worstHqRank = *hqRank;
            }
            auto & terminal = std::get<0>(score.worstHqRank);
            if (!hqSafe)
                terminal = TerminalClass::ForcedLoss;
            else if (terminal != TerminalClass::ForcedLoss && terminal != TerminalClass::ForcedWin)
                terminal = TerminalClass::Unresolved;

            profile.next(Profile::Phase::Factory);
            const MilliFunds openSites = self.computeSideOpenSiteValue(eval, state, false) -
                self.computeSideOpenSiteValue(eval, state, true);
            profile.next(Profile::Phase::Repair);
            const MilliFunds repFuel = self.computeSideRepairAndFuelValue(eval, state, false) -
                self.computeSideRepairAndFuelValue(eval, state, true);
            profile.next(Profile::Phase::Transport);
            const MilliFunds transportVal = self.computeTransportContinuationValue(eval, vacateKills, deterredShooters);
            profile.next(Profile::Phase::Breakable);
            const MilliFunds breakableVal = self.computeBreakableTerrainValue(eval);
            profile.next(Profile::Phase::Stealth);
            const MilliFunds stealthVal = self.computeSideStealthUncertainty(eval, state, false) -
                self.computeSideStealthUncertainty(eval, state, true);
            profile.finish();
            if (self.m_workerNeedsMainThread)
                return UnifiedTeamScore{};

            score.ledger.realizedMaterial = *realizedOpt;
            score.ledger.postReplyPropertyAndStrategicPhi = postStock - enemyStratRisk;
            score.ledger.forwardCombatPhi = fwdCov;
            score.ledger.productionOpenSitePhi = openSites;
            score.ledger.repairAndFuelPhi = repFuel;
            score.ledger.transportMarginalPhi = transportVal;
            score.ledger.breakableTerrainPhi = breakableVal;
            score.ledger.stealthUncertaintyPhi = stealthVal;

            score.worstEconomicValue = score.ledger.total();
            score.abandonedCapturePoints = abandonedCapPts;
            score.geodesicProgress = geoProgress;
            score.realizedMaterial = *realizedOpt;
            score.postReplyStock = postStock - enemyStratRisk;
            score.forwardCoverage = fwdCov;
            score.factoryValue = openSites;
            score.transportValue = transportVal;
            // WAVE1-TEST-SHIM: telemetry mirrors for test visibility without altering worstEconomicValue.
            score.enemyDenial = enemyDenialTelemetry;
            score.ownCaptureRisk = enemyStratRisk;
            return score;
        }

        static UnifiedTeamScore evaluateOutcome(
            UnifiedTeamEvaluator & self,
            const ReplyPassEvaluation & eval,
            std::span<const int> vacateKills,
            const VacateRetaliationResult & vacate,
            const F1RetaliationResult & f1Res,
            std::span<const int> deterredShooters,
            std::int32_t abandonedCapPts,
            std::int64_t geoProgress)
        {
            using Profile = UnifiedTeamEvaluator::EvaluationProfile;
            if (self.m_evaluationProfile != nullptr)
            {
                Profile::Timer profile(self.m_evaluationProfile.get(), Profile::Phase::Realized);
                return evaluateOutcomeWithTiming(profile, self, eval, vacateKills, vacate, f1Res,
                                                 deterredShooters, abandonedCapPts, geoProgress);
            }
            Profile::UnprofiledTimer profile;
            return evaluateOutcomeWithTiming(profile, self, eval, vacateKills, vacate, f1Res,
                                             deterredShooters, abandonedCapPts, geoProgress);
        }

        static VacateRetaliationResult evaluateVacate(
            UnifiedTeamEvaluator & self, const ReplyPassEvaluation & eval,
            std::span<const int> deterredShooters)
        {
            using Profile = UnifiedTeamEvaluator::EvaluationProfile;
            Profile::Timer profile(self.m_evaluationProfile.get(), Profile::Phase::Vacate);
            return self.computeVacateRetaliationLoss(eval, deterredShooters, false);
        }
    };

    UnifiedTeamEvaluator::UnifiedTeamEvaluator(
        const MasterAssignmentProblem & problem,
        const BattlefieldKnowledge & knowledge,
        const PropertyStockField & field,
        std::span<const PropertyFacts> properties,
        CombatTerrain & local,
        const ReplyBoard & actingBoard,
        std::int64_t replayTariff,
        std::int64_t & work,
        UnifiedHqRankFn hqRankFn,
        UnifiedBuildSlotsFn buildSlotsFn,
        const UnifiedProductionModel * productionModel,
        UnifiedHqRankWorkerFactory hqRankWorkerFactory)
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
          m_hqRankWorkerFactory(std::move(hqRankWorkerFactory)),
          m_buildSlotsFn(std::move(buildSlotsFn)),
          m_productionModel(productionModel),
          m_unitCount(local.units.size()),
          m_cellCount(local.width > 0 && local.height > 0
                          ? static_cast<std::size_t>(local.width) * static_cast<std::size_t>(local.height)
                          : 0)
    {
        const QString profilePath = qEnvironmentVariable("COW_UNIFIED_EVAL_PROFILE");
        if (!profilePath.isEmpty())
            m_evaluationProfile = std::make_unique<EvaluationProfile>(profilePath);
        EvaluationProfile::Timer profile(m_evaluationProfile.get(), EvaluationProfile::Phase::Construct);

        m_bfsDist.assign(m_cellCount, -1);
        m_bfsGen.assign(m_cellCount, 0);
        m_occFriendlyGen.assign(m_cellCount, 0);
        m_occFriendlyKi.assign(m_cellCount, NO_UNIT);
        m_occEnemyGen.assign(m_cellCount, 0);
        m_occEnemyKi.assign(m_cellCount, NO_UNIT);
        EvaluationProfile::Timer prepProfile(m_evaluationProfile.get(), EvaluationProfile::Phase::InitFastCache);
        initSharedPathCache();
        ensureFastCache();

        prepProfile.next(EvaluationProfile::Phase::InitStaticCache);
        auto mutableStatic = std::make_shared<StaticCache>();
        initStaticCache(*mutableStatic);
        m_static = mutableStatic;
        prepProfile.finish();
        prewarmCombatTables();
        EvaluationProfile::Timer pathsProfile(m_evaluationProfile.get(), EvaluationProfile::Phase::PathCachePublish);
        prewarmSharedPathTables();
        pathsProfile.next(EvaluationProfile::Phase::ReplacementPaths);
        prewarmRepairReplacementPaths(*mutableStatic);
    }

    UnifiedTeamEvaluator::UnifiedTeamEvaluator(const UnifiedTeamEvaluator & master, WorkerCloneTag)
        : m_workerOwnedLocal(std::make_shared<CombatTerrain>(master.m_local)),
          m_workerOwnedBoard(std::make_unique<ReplyBoard>(master.m_actingBoard)),
          m_workerOwnedWork(0),
          m_isWorkerClone(true),
          m_allowMainThreadCallbacks(false),
          m_masterOwner(&master),
          m_problem(master.m_problem),
          m_knowledge(master.m_knowledge),
          m_stockField(master.m_stockField),
          m_stockContext(master.m_stockField),
          m_stockTuned(master.m_stockTuned),
          m_baselineFloor(master.m_baselineFloor),
          m_properties(master.m_properties),
          m_local(*m_workerOwnedLocal),
          m_actingBoard(*m_workerOwnedBoard),
          m_replayTariff(master.m_replayTariff),
          m_work(m_workerOwnedWork),
          m_productionModel(master.m_productionModel),
          m_unitCount(master.m_unitCount),
          m_cellCount(master.m_cellCount),
          m_static(master.m_static),
          m_prewarmed(master.m_prewarmed),
          m_sharedPathCache(master.m_sharedPathCache),
          m_combatTablesPrewarmed(master.m_combatTablesPrewarmed),
          m_stockBaselineVersion(master.m_stockBaselineVersion)
    {
        if (master.m_evaluationProfile != nullptr)
            m_evaluationProfile = std::make_unique<EvaluationProfile>(master.m_evaluationProfile->workers);
        m_workerOwnedLocal->workLeft = &m_workerOwnedWork;
        m_workerOwnedBoard->combat = m_workerOwnedLocal;
        if (master.m_local.movementCache)
        {
            auto wCache = std::make_shared<CombatMovementCache>();
            for (std::size_t g = 0; g < master.m_local.grids.size() && g < m_workerOwnedLocal->grids.size(); ++g)
            {
                if (const auto it = master.m_local.movementCache->minimumEntryCost.find(&master.m_local.grids[g]);
                    it != master.m_local.movementCache->minimumEntryCost.end())
                {
                    wCache->minimumEntryCost.emplace(&m_workerOwnedLocal->grids[g], it->second);
                }
            }
            wCache->unblockedFields = master.m_local.movementCache->unblockedFields;
            wCache->fields = master.m_local.movementCache->fields;
            m_syncedUnblockedCount = master.m_local.movementCache->unblockedFields.size();
            m_workerOwnedLocal->movementCache = std::move(wCache);
        }
        if (m_stockContext.valid())
        {
            const auto prices = master.m_stockContext.installedPrices();
            if (!prices.empty())
                m_stockContext.installPrices(prices);
        }
        m_bfsDist.assign(m_cellCount, -1);
        m_bfsGen.assign(m_cellCount, 0);
        m_occFriendlyGen.assign(m_cellCount, 0);
        m_occFriendlyKi.assign(m_cellCount, NO_UNIT);
        m_occEnemyGen.assign(m_cellCount, 0);
        m_occEnemyKi.assign(m_cellCount, NO_UNIT);
        if (master.m_hqRankWorkerFactory)
        {
            m_hqRankFn = master.m_hqRankWorkerFactory(&m_workerOwnedWork);
        }
        else if (master.m_hqRankFn)
        {
            m_hqRankFn = [this](const ReplyPassEvaluation &) -> UnifiedHqRankFn::result_type {
                m_workerNeedsMainThread = true;
                return std::nullopt;
            };
        }
        ensureFastCache();
        if (master.m_fast && m_fast)
            m_fast->openSiteValueCache = master.m_fast->openSiteValueCache;
        bindWorkerCallbacks(false);
    }

    UnifiedTeamEvaluator::~UnifiedTeamEvaluator()
    {
        if (m_evaluationProfile == nullptr)
            return;
        if (m_isWorkerClone)
            m_evaluationProfile->mergeWorker();
        else if (m_evals > 0 || repairReplacementBudgetExhausted())
            m_evaluationProfile->write(m_evals, m_pruned, repairReplacementBudgetExhausted());
    }

    void UnifiedTeamEvaluator::ensureFastCache() const
    {
        if (m_fast)
            return;
        auto fc = std::make_shared<FastCache>();
        fc->vacFriendlyIdxGen.assign(m_cellCount, 0);
        fc->vacFriendlyIdx.assign(m_cellCount, 0);
        fc->vacEnemyIdxGen.assign(m_cellCount, 0);
        fc->vacEnemyIdx.assign(m_cellCount, 0);
        fc->killedDmgGen.assign(m_unitCount, 0);
        fc->killedDmgByKi.assign(m_unitCount, 0);
        fc->stratWitnessGen.assign(m_cellCount, 0);
        fc->stratWitnessTurn.assign(m_cellCount, 0);
        fc->stratWitnessRow.assign(m_cellCount, NO_STOCK_ROW);
        fc->stratEnemyOccGen.assign(m_cellCount, 0);
        fc->indSeenActor.assign(m_unitCount, 0);
        fc->geoKilledScratch.assign(m_unitCount, 0);
        fc->geoLoadGen.assign(m_unitCount, 0);
        fc->geoUnloadGen.assign(m_unitCount, 0);
        fc->geoUnloadedCargoGen.assign(m_unitCount, 0);
        fc->geoUnloadedCargoTile.assign(m_unitCount, INVALID_TILE);
        fc->repairTileBlockedGen.assign(m_cellCount, 0);
        fc->friendlyReach = createOccReachState(m_unitCount);
        fc->enemyReach = createOccReachState(m_unitCount);
        fc->transportMemo = createTransportMemoState();
        fc->stockMemo = createStockMemoState();
        fc->gridMinStepCost.assign(m_local.grids.size(), -1);
        fc->gridMaxFiniteCost.assign(m_local.grids.size(), 1);
        for (std::size_t g = 0; g < m_local.grids.size(); ++g)
        {
            int minC = std::numeric_limits<int>::max();
            int maxC = 1;
            const auto & grid = m_local.grids[g];
            for (int y = 0; y < m_local.height; ++y)
            {
                for (int x = 0; x < m_local.width; ++x)
                {
                    for (const EntryDirection d : ENTRY_DIRECTIONS)
                    {
                        const std::int32_t c = grid.cost(x, y, d);
                        if (c >= 0 && c != IMPASSABLE_COST)
                        {
                            minC = std::min(minC, c);
                            maxC = std::max(maxC, c);
                        }
                    }
                }
            }
            fc->gridMinStepCost[g] = minC < std::numeric_limits<int>::max() ? minC : 1;
            fc->gridMaxFiniteCost[g] = maxC;
        }
        m_fast = std::move(fc);
    }

    void UnifiedTeamEvaluator::initStaticCache(StaticCache & cache)
    {
        cache.unitCount = m_unitCount;
        cache.cellCount = m_cellCount;
        cache.maxDist = std::max(1, m_local.width + m_local.height);
        cache.isOwnActorKi.assign(m_unitCount, 0);
        cache.actorSlotByKi.assign(m_unitCount, NO_UNIT);
        cache.actorHasSafeCandidate.assign(m_problem.actors().size(), 0);
        cache.actorHasSafeStayCapture.assign(m_problem.actors().size(), 0);
        cache.nodeIndexByCell.assign(m_cellCount, -1);
        cache.propIdxByCell.assign(m_cellCount, -1);
        cache.propRepairMaskByCell.assign(m_cellCount, 0);
        cache.friendlyFactoryIdxByCell.assign(m_cellCount, -1);
        cache.enemyFactoryIdxByCell.assign(m_cellCount, -1);
        cache.hazardCellAny.assign(m_cellCount, 0);
        const int baseFerryH = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        cache.ferryHorizon = m_local.maxFerryHorizon > 0
            ? m_local.maxFerryHorizon
            : std::max(DEFAULT_ECONOMIC_RELEVANCE_HORIZON, baseFerryH);

        for (std::size_t s = 0; s < m_problem.actors().size(); ++s)
        {
            const auto & member = m_problem.actors()[s];
            if (member.knowledgeUnitIndex >= 0 && static_cast<std::size_t>(member.knowledgeUnitIndex) < m_unitCount)
            {
                cache.isOwnActorKi[static_cast<std::size_t>(member.knowledgeUnitIndex)] = 1;
                cache.actorSlotByKi[static_cast<std::size_t>(member.knowledgeUnitIndex)] = static_cast<int>(s);
            }
            for (const auto & cand : member.candidates)
            {
                if (!cand.plannable)
                    continue;
                cache.actorHasSafeCandidate[s] = 1;
                if (cand.capture.has_value() && cand.destination == cand.origin)
                    cache.actorHasSafeStayCapture[s] = 1;
            }
        }

        if (m_stockContext.valid() && m_local.width > 0 && m_local.height > 0)
        {
            for (std::size_t n = 0; n < m_stockContext.nodeCount(); ++n)
            {
                const TilePoint t = m_stockContext.nodeTile(n);
                if (t.x >= 0 && t.x < m_local.width && t.y >= 0 && t.y < m_local.height)
                {
                    cache.nodeIndexByCell[static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_local.width) +
                                          static_cast<std::size_t>(t.x)] = static_cast<std::int32_t>(n);
                }
            }
        }

        for (const auto & bt : m_local.breakableTerrains)
        {
            if (bt.hazardDamageSteps > 0 && !bt.hazardTiles.empty())
            {
                cache.hasActiveBreakableHazard = true;
                for (const TilePoint ht : bt.hazardTiles)
                {
                    if (ht.x >= 0 && ht.x < m_local.width && ht.y >= 0 && ht.y < m_local.height)
                    {
                        cache.hazardCellAny[static_cast<std::size_t>(ht.y) * static_cast<std::size_t>(m_local.width) +
                                            static_cast<std::size_t>(ht.x)] = 1;
                    }
                }
            }
        }

        for (const auto & obs : m_local.observedDefenders)
        {
            if (obs.knowledgeIndex >= 0 && static_cast<std::size_t>(obs.knowledgeIndex) < m_knowledge.units().size() &&
                m_knowledge.units()[static_cast<std::size_t>(obs.knowledgeIndex)].capturePoints > 0)
            {
                cache.hasObservedExposedCapper = true;
                break;
            }
        }

        cache.unitRanges.resize(m_unitCount);
        std::vector<std::pair<qint32, int>> enemyIdPairs;
        for (int ki = 0; ki < static_cast<int>(m_local.units.size()); ++ki)
        {
            const std::size_t u = static_cast<std::size_t>(ki);
            const auto & up = m_local.units[u];
            cache.unitRanges[u] = unitAttackRangeUncached(ki);
            if (!up.present)
                continue;
            const bool hasWep = unitHasNativeWeapon(ki);
            if (up.enemy)
            {
                if (up.engineUnitId != NO_UNIT)
                    enemyIdPairs.emplace_back(up.engineUnitId, ki);
                if (up.tile != INVALID_TILE)
                {
                    cache.enemyPositions.push_back(up.tile);
                    cache.enemyUnits.emplace_back(ki, up.tile);
                }
                if (hasWep)
                {
                    cache.armedEnemyKis.push_back(ki);
                    if (cache.unitRanges[u].first > 1)
                        cache.enemyIndirectKis.push_back(ki);
                }
                if (up.capper)
                    cache.enemyCappers.push_back(ki);
                if (up.transportCapacity && up.loadedUnitCount > 0)
                    cache.enemyLoadedTransports.push_back(ki);
            }
            else
            {
                if (up.tile != INVALID_TILE)
                    cache.friendlyUnits.emplace_back(ki, up.tile);
                if (hasWep)
                {
                    cache.armedFriendlyKis.push_back(ki);
                    if (cache.unitRanges[u].first > 1)
                        cache.friendlyIndirectKis.push_back(ki);
                }
                if (up.capper)
                    cache.friendlyCappers.push_back(ki);
            }
        }
        std::stable_sort(enemyIdPairs.begin(), enemyIdPairs.end());
        cache.enemyEngineIdsSorted.reserve(enemyIdPairs.size());
        cache.enemyKiByEngineId.reserve(enemyIdPairs.size());
        for (const auto & [eid, eki] : enemyIdPairs)
        {
            cache.enemyEngineIdsSorted.push_back(eid);
            cache.enemyKiByEngineId.push_back(eki);
        }

        const int baseHorizon = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        const auto armyCap = TeamValueDetail::buildProjectedArmyCapacity(m_local, m_knowledge, m_properties, m_productionModel);

        // Compute symmetric Silo launch values from all tiles within live SILO_BLAST_RADIUS.
        cache.siloLaunchValueOwn = EvalCoreHelper::computeBestSiloValue(*this, false);
        cache.siloLaunchValueEnemy = EvalCoreHelper::computeBestSiloValue(*this, true);
        cache.siloFerrySwingOwn = cache.siloLaunchValueOwn;
        cache.siloFerrySwingEnemy = cache.siloLaunchValueEnemy;

        for (std::size_t pi = 0; pi < m_properties.size(); ++pi)
        {
            const auto & prop = m_properties[pi];
            const TilePoint pt{prop.x, prop.y};
            if (pt.x >= 0 && pt.x < m_local.width && pt.y >= 0 && pt.y < m_local.height)
            {
                const std::size_t cell = static_cast<std::size_t>(pt.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(pt.x);
                cache.propIdxByCell[cell] = static_cast<std::int32_t>(pi);
                cache.propRepairMaskByCell[cell] = prop.repairTypeMask;
            }
            const Relation rel = m_knowledge.relation(prop.ownerId);
            const bool isOwn = (prop.ownerId == m_knowledge.observerId() && m_knowledge.observerId() != NO_OWNER) ||
                rel == Relation::Own || rel == Relation::Allied;
            const bool isEnemy = prop.ownerId != NO_OWNER &&
                (m_knowledge.observerId() == NO_OWNER ? true : rel == Relation::Enemy);
            const bool isSilo = (prop.buildingId == QLatin1String(SILO_ROCKET_BUILDING_ID));
            if (isSilo)
                cache.siloRocketTiles.push_back(pt);
            if (isOwn)
                cache.friendlyRepairSites.push_back(pt);
            if (isEnemy)
                cache.enemyRepairSites.push_back(pt);
            if (prop.canProduce)
            {
                if (isOwn)
                {
                    if (pt.x >= 0 && pt.x < m_local.width && pt.y >= 0 && pt.y < m_local.height)
                    {
                        cache.friendlyFactoryIdxByCell[static_cast<std::size_t>(pt.y) * static_cast<std::size_t>(m_local.width) +
                                                       static_cast<std::size_t>(pt.x)] =
                            static_cast<std::int32_t>(cache.friendlyFactories.size());
                    }
                    cache.friendlyFactories.push_back(pt);
                    if (prop.canProduceCapper)
                        cache.friendlyCapperFactories.push_back(pt);
                }
                else if (isEnemy)
                {
                    if (pt.x >= 0 && pt.x < m_local.width && pt.y >= 0 && pt.y < m_local.height)
                    {
                        cache.enemyFactoryIdxByCell[static_cast<std::size_t>(pt.y) * static_cast<std::size_t>(m_local.width) +
                                                    static_cast<std::size_t>(pt.x)] =
                            static_cast<std::int32_t>(cache.enemyFactories.size());
                    }
                    cache.enemyFactories.push_back(pt);
                    if (prop.canProduceCapper)
                        cache.enemyCapperFactories.push_back(pt);
                }
            }
            if (!prop.capturable && !isSilo)
                continue;
            const PropertyIncome inc{toMilliFunds(prop.incomePerTurn), toMilliFunds(prop.rawIncomePerTurn)};
            if (isOwn)
            {
                cache.ownCapturableProperties.push_back({pt, inc, prop.objective == ObjectiveKind::Headquarters});
            }
            else
            {
                cache.unownedProperties.push_back(pt);
                if (isEnemy)
                {
                    cache.enemyOwnedProperties.push_back(pt);
                    cache.enemyCapturableProperties.push_back({pt, inc, prop.objective == ObjectiveKind::Headquarters});
                }
                else
                {
                    cache.unownedNeutralProperties.push_back(pt);
                    cache.deliverableNeutralProperties.push_back(pt);
                }
                if (prop.canProduce)
                    cache.unownedFactories.push_back(pt);
            }
            const bool hasProdStrategic = m_productionModel != nullptr && m_productionModel->valid() &&
                (prop.canProduce ||
                 (isOwn ? m_productionModel->ownStrategicCaptureLoss(pt, 0, baseHorizon) > 0
                        : (m_productionModel->combatBonusCaptureValue(pt, 0, baseHorizon, false, false) > 0 ||
                           m_productionModel->combatBonusCaptureValue(pt, 0, baseHorizon, true, false) > 0)));
            if (prop.objective == ObjectiveKind::Headquarters || isSilo || prop.canProduce || hasProdStrategic)
            {
                EvalStrategicProperty esp;
                esp.tile = pt;
                if (isOwn)
                    esp.owner = OwnerSign::Ours;
                else if (isEnemy)
                    esp.owner = OwnerSign::Enemy;
                else
                    esp.owner = OwnerSign::Neutral;
                esp.isHq = (prop.objective == ObjectiveKind::Headquarters);
                esp.isSilo = isSilo;
                esp.isFromProductionModel = hasProdStrategic;
                if (esp.isHq)
                {
                    const MilliFunds cascade = TeamValueDetail::hqEliminationCascadeValue(
                        m_local.units, m_knowledge, m_properties, prop, baseHorizon);
                    esp.hqStrategicBonus = isEnemy ? cascade : 0;
                    esp.enemyHqStrategicBonus = isOwn ? cascade : 0;
                }
                if (isSilo)
                {
                    esp.siloBonus = cache.siloLaunchValueOwn;
                    esp.enemySiloBonus = cache.siloLaunchValueEnemy;
                }
                cache.evalStrategicProps.push_back(esp);
                cache.strategicBonusTiles.emplace_back(pt, esp.owner);
            }
        }
        (void)armyCap;

        ContinuationKey initCapKey;
        for (const auto & member : m_problem.actors())
        {
            if (!m_stockContext.valid() || member.stockRow == NO_STOCK_ROW ||
                member.stockRow < 0 || static_cast<std::size_t>(member.stockRow) >= m_stockContext.rowCount() ||
                member.candidates.empty())
                continue;
            const MasterCandidate * chosenInit = nullptr;
            for (const auto & cand : member.candidates)
            {
                if (!cand.plannable || !cand.capture.has_value())
                    continue;
                const bool safe = !cand.source.replyFacts || !cand.source.replyFacts->tile ||
                    cand.source.replyFacts->tile->shooters.empty();
                if (cand.capture->turnsUntilOwned <= 0 || safe)
                {
                    chosenInit = &cand;
                    if (cand.capture->turnsUntilOwned <= 0)
                        break;
                }
            }
            if (chosenInit != nullptr)
            {
                if (const auto k = CanonicalPlanActionKey::checkedFromAction(
                        member.stockRow, chosenInit->destination.x, chosenInit->destination.y, true, 0, false))
                    initCapKey.push_back(*k);
            }
            else if (const auto k = CanonicalPlanActionKey::checkedFromAction(
                         member.stockRow, member.candidates.front().origin.x, member.candidates.front().origin.y,
                         false, 0, false))
            {
                initCapKey.push_back(*k);
            }
        }
        if (m_stockContext.valid() && m_stockContext.rowCount() > 0 && !initCapKey.empty())
        {
            std::stable_sort(initCapKey.begin(), initCapKey.end());
            const auto tuned = m_stockContext.tune(initCapKey, UNIFIED_STOCK_TUNE_ROUNDS);
            m_stockTuned = true;
            ++m_stockBaselineVersion;
            if (tuned.status == ReplyStockStatus::Valid && tuned.floor.status == ReplyStockStatus::Valid)
                m_baselineFloor = tuned.floor;
            if (m_stockContext.priceVersion() == 0)
            {
                const std::vector<MilliFunds> zeroPrices(m_stockContext.nodeCount(), 0);
                m_stockContext.installPrices(zeroPrices);
            }
        }
        else if (m_stockContext.valid())
        {
            m_stockTuned = true;
            if (m_stockContext.priceVersion() == 0)
            {
                const std::vector<MilliFunds> zeroPrices(m_stockContext.nodeCount(), 0);
                m_stockContext.installPrices(zeroPrices);
            }
        }

        precomputeWeaponTables(cache);
        computeBreakableProfiles(cache, false);
        computeBreakableProfiles(cache, true);
        buildPathDistances(cache);
        precomputeForwardEnemies(cache, false);
        precomputeForwardEnemies(cache, true);
        precomputeSideDailyFuel(cache, false);
        precomputeSideDailyFuel(cache, true);
        precomputeTransportFerry(cache, initCapKey);
        precomputeContestedNeutrals(cache);
    }

    bool UnifiedTeamEvaluator::PrewarmedCombatTables::tryDefense(
        int ki, TilePoint at, TerrainDefenseRule & out) const
    {
        if (defenseGrid)
        {
            out = defenseGrid->lookup(ki, at);
            return true;
        }
        if (!hasFlatDefense || ki < 0 || static_cast<std::size_t>(ki) >= unitCount ||
            at.x < 0 || at.x >= width || at.y < 0 || at.y >= height)
        {
            return false;
        }
        const std::size_t cell = static_cast<std::size_t>(at.y) * static_cast<std::size_t>(width) +
            static_cast<std::size_t>(at.x);
        out = flatDefense[static_cast<std::size_t>(ki) * cellCount + cell];
        return true;
    }

    bool UnifiedTeamEvaluator::PrewarmedCombatTables::tryCanRepair(int ki, TilePoint tile, bool & out) const
    {
        if (!hasCanRepairTable || ki < 0 || static_cast<std::size_t>(ki) >= unitCount ||
            tile.x < 0 || tile.x >= width || tile.y < 0 || tile.y >= height)
        {
            return false;
        }
        const std::size_t cell = static_cast<std::size_t>(tile.y) * static_cast<std::size_t>(width) +
            static_cast<std::size_t>(tile.x);
        if (cell >= propIdxByCell.size())
            return false;
        const std::int32_t pIdx = propIdxByCell[cell];
        if (pIdx < 0)
        {
            out = false;
            return true;
        }
        out = canRepairByUnitProp[static_cast<std::size_t>(ki) * propCount + static_cast<std::size_t>(pIdx)] != 0;
        return true;
    }

    bool UnifiedTeamEvaluator::PrewarmedCombatTables::tryRepairSteps(
        int ki, TilePoint tile, std::int32_t & out) const
    {
        if (!hasRepairStepsTable || ki < 0 || static_cast<std::size_t>(ki) >= unitCount ||
            tile.x < 0 || tile.x >= width || tile.y < 0 || tile.y >= height)
        {
            return false;
        }
        const std::size_t cell = static_cast<std::size_t>(tile.y) * static_cast<std::size_t>(width) +
            static_cast<std::size_t>(tile.x);
        if (cell >= propIdxByCell.size())
            return false;
        const std::int32_t pIdx = propIdxByCell[cell];
        if (pIdx < 0)
        {
            out = 0;
            return true;
        }
        out = static_cast<std::int32_t>(
            repairStepsByUnitProp[static_cast<std::size_t>(ki) * propCount + static_cast<std::size_t>(pIdx)]);
        return true;
    }

    bool UnifiedTeamEvaluator::PrewarmedCombatTables::tryWeapon(int a, int b, int dist, double & out) const
    {
        if (a < 0 || b < 0 || static_cast<std::size_t>(a) >= unitCount || static_cast<std::size_t>(b) >= unitCount)
            return false;
        if (dist == 1)
        {
            const std::size_t idx = static_cast<std::size_t>(a) * unitCount + static_cast<std::size_t>(b);
            if (idx < weaponRange1Valid.size() && weaponRange1Valid[idx] != 0)
            {
                out = weaponRange1[idx];
                return true;
            }
            return false;
        }
        if (static_cast<std::size_t>(a) < indirectSpans.size())
        {
            const IndirectSpan & sp = indirectSpans[static_cast<std::size_t>(a)];
            if (sp.minR > 0 && sp.maxR >= sp.minR && dist >= sp.minR && dist <= sp.maxR)
            {
                const std::size_t slot =
                    (sp.offset + static_cast<std::size_t>(dist - sp.minR)) * unitCount + static_cast<std::size_t>(b);
                if (slot < weaponIndirectValid.size() && weaponIndirectValid[slot] != 0)
                {
                    out = weaponIndirect[slot];
                    return true;
                }
            }
        }
        return false;
    }

    bool UnifiedTeamEvaluator::PrewarmedCombatTables::tryWeaponSlots(
        int a, int b, int dist, std::array<double, 2> & out) const
    {
        if (a < 0 || b < 0 || static_cast<std::size_t>(a) >= unitCount || static_cast<std::size_t>(b) >= unitCount)
            return false;
        if (dist == 1)
        {
            const std::size_t idx = static_cast<std::size_t>(a) * unitCount + static_cast<std::size_t>(b);
            if (idx < weaponSlotsRange1Valid.size() && weaponSlotsRange1Valid[idx] != 0)
            {
                out = weaponSlotsRange1[idx];
                return true;
            }
            return false;
        }
        if (static_cast<std::size_t>(a) < indirectSpans.size())
        {
            const IndirectSpan & sp = indirectSpans[static_cast<std::size_t>(a)];
            if (sp.minR > 0 && sp.maxR >= sp.minR && dist >= sp.minR && dist <= sp.maxR)
            {
                const std::size_t slot =
                    (sp.offset + static_cast<std::size_t>(dist - sp.minR)) * unitCount + static_cast<std::size_t>(b);
                if (slot < weaponSlotsIndirectValid.size() && weaponSlotsIndirectValid[slot] != 0)
                {
                    out = weaponSlotsIndirect[slot];
                    return true;
                }
            }
        }
        return false;
    }

    bool UnifiedTeamEvaluator::PrewarmedCombatTables::tryEnvWeapon(int ki, TilePoint tile, double & out) const
    {
        if (ki < 0 || static_cast<std::size_t>(ki) >= unitCount ||
            tile.x < 0 || tile.x >= width || tile.y < 0 || tile.y >= height)
        {
            return false;
        }
        const std::size_t cell = static_cast<std::size_t>(tile.y) * static_cast<std::size_t>(width) +
            static_cast<std::size_t>(tile.x);
        if (cell >= terrainIdxByCell.size())
            return false;
        const int tIdx = terrainIdxByCell[cell];
        if (tIdx < 0)
        {
            out = 0.0;
            return true;
        }
        const std::size_t slot = static_cast<std::size_t>(ki) * breakableTerrainCount + static_cast<std::size_t>(tIdx);
        if (slot >= envWeaponByAttackerTerrain.size())
            return false;
        out = envWeaponByAttackerTerrain[slot];
        return true;
    }

    bool UnifiedTeamEvaluator::PrewarmedCombatTables::tryOwnFire(
        int a, TilePoint from, int b, double actorHp,
        double targetHp, std::array<int, 2> targetAmmo, OwnFireReport & out) const
    {
        const OwnFireCacheKey key = makeOwnFireKey(a, from, b, actorHp, targetHp, targetAmmo);
        if (!prewarmedOwnFire.empty())
        {
            const auto it = std::lower_bound(
                prewarmedOwnFire.begin(), prewarmedOwnFire.end(), key,
                [](const auto & entry, const OwnFireCacheKey & k) { return entry.first < k; });
            if (it != prewarmedOwnFire.end() && it->first == key)
            {
                out = it->second;
                return true;
            }
        }
        std::shared_lock<std::shared_mutex> lock(ownFireMutex);
        if (const auto it = ownFireCache.find(key); it != ownFireCache.end())
        {
            out = it->second;
            return true;
        }
        return false;
    }

    void UnifiedTeamEvaluator::PrewarmedCombatTables::storeOwnFire(
        int a, TilePoint from, int b, double actorHp,
        double targetHp, std::array<int, 2> targetAmmo, const OwnFireReport & report) const
    {
        const OwnFireCacheKey key = makeOwnFireKey(a, from, b, actorHp, targetHp, targetAmmo);
        std::unique_lock<std::shared_mutex> lock(ownFireMutex);
        ownFireCache.try_emplace(key, report);
    }

    void UnifiedTeamEvaluator::prewarmCombatTables()
    {
        if (m_combatTablesPrewarmed || !m_static)
            return;
        EvaluationProfile::Timer profile(m_evaluationProfile.get(), EvaluationProfile::Phase::CombatCallbacks);
        auto tables = std::make_shared<PrewarmedCombatTables>();
        tables->unitCount = m_unitCount;
        tables->cellCount = m_cellCount;
        tables->width = m_local.width;
        tables->height = m_local.height;
        tables->flatGridCount = m_local.grids.size();
        tables->breakableTerrainCount = m_local.breakableTerrains.size();
        tables->terrainIdxByCell.assign(m_cellCount, -1);
        for (std::size_t ti = 0; ti < m_local.breakableTerrains.size(); ++ti)
        {
            const TilePoint t = m_local.breakableTerrains[ti].tile;
            if (t.x >= 0 && t.x < m_local.width && t.y >= 0 && t.y < m_local.height)
            {
                tables->terrainIdxByCell[static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_local.width) +
                                         static_cast<std::size_t>(t.x)] = static_cast<int>(ti);
            }
        }
        // Prewarm main-thread Qt/JS tables before worker fork so worker threads run 100% lock-free and JS-free.
        if (m_local.envWeapon && m_unitCount > 0 && tables->breakableTerrainCount > 0)
        {
            tables->envWeaponByAttackerTerrain.assign(m_unitCount * tables->breakableTerrainCount, 0.0);
            for (int ki = 0; ki < static_cast<int>(m_unitCount); ++ki)
            {
                for (std::size_t ti = 0; ti < tables->breakableTerrainCount; ++ti)
                {
                    const std::size_t slot = static_cast<std::size_t>(ki) * tables->breakableTerrainCount + ti;
                    tables->envWeaponByAttackerTerrain[slot] = m_local.envWeapon(ki, m_local.breakableTerrains[ti].tile);
                }
            }
        }
        if (m_local.defense)
        {
            if (const auto * tsd = m_local.defense.target<TownStockDefense>(); tsd != nullptr && tsd->grid != nullptr)
            {
                tables->defenseGrid = tsd->grid;
            }
            else if (m_unitCount > 0 && m_cellCount > 0 &&
                     m_unitCount * m_cellCount <= PREWARM_MAX_FLAT_DEFENSE_CELLS)
            {
                tables->flatDefense.resize(m_unitCount * m_cellCount);
                for (std::size_t u = 0; u < m_unitCount; ++u)
                {
                    for (int y = 0; y < m_local.height; ++y)
                    {
                        for (int x = 0; x < m_local.width; ++x)
                        {
                            const std::size_t cell =
                                static_cast<std::size_t>(y) * static_cast<std::size_t>(m_local.width) +
                                static_cast<std::size_t>(x);
                            tables->flatDefense[u * m_cellCount + cell] =
                                m_local.defense(static_cast<int>(u), TilePoint{x, y});
                        }
                    }
                }
                tables->hasFlatDefense = true;
            }
        }
        if ((m_local.canRepairOnTerrain || m_local.repairStepsOnTerrain) &&
            m_unitCount > 0 && m_cellCount > 0 && !m_properties.empty())
        {
            tables->propIdxByCell.assign(m_cellCount, -1);
            tables->propCount = m_properties.size();
            for (std::size_t p = 0; p < m_properties.size(); ++p)
            {
                const auto & prop = m_properties[p];
                if (prop.x >= 0 && prop.x < m_local.width && prop.y >= 0 && prop.y < m_local.height)
                {
                    const std::size_t cell =
                        static_cast<std::size_t>(prop.y) * static_cast<std::size_t>(m_local.width) +
                        static_cast<std::size_t>(prop.x);
                    if (tables->propIdxByCell[cell] < 0)
                        tables->propIdxByCell[cell] = static_cast<std::int32_t>(p);
                }
            }
            if (m_local.canRepairOnTerrain)
            {
                tables->canRepairByUnitProp.assign(m_unitCount * tables->propCount, 0);
                for (std::size_t u = 0; u < m_unitCount; ++u)
                {
                    for (std::size_t p = 0; p < m_properties.size(); ++p)
                    {
                        const auto & prop = m_properties[p];
                        if (m_local.canRepairOnTerrain(static_cast<int>(u), TilePoint{prop.x, prop.y}))
                            tables->canRepairByUnitProp[u * tables->propCount + p] = 1;
                    }
                }
                tables->hasCanRepairTable = true;
            }
            if (m_local.repairStepsOnTerrain)
            {
                tables->repairStepsByUnitProp.assign(m_unitCount * tables->propCount, 0);
                for (std::size_t u = 0; u < m_unitCount; ++u)
                {
                    for (std::size_t p = 0; p < m_properties.size(); ++p)
                    {
                        const auto & prop = m_properties[p];
                        const std::int32_t steps = std::clamp<std::int32_t>(
                            m_local.repairStepsOnTerrain(static_cast<int>(u), TilePoint{prop.x, prop.y}),
                            0, UNIT_HP_STEPS);
                        tables->repairStepsByUnitProp[u * tables->propCount + p] = static_cast<std::uint8_t>(steps);
                    }
                }
                tables->hasRepairStepsTable = true;
            }
        }
        if ((m_local.weapon || m_local.weaponSlots) && m_unitCount > 0)
        {
            const auto unitHasLiveHandle = [&](std::size_t ki) -> bool {
                const auto & p = m_local.units[ki];
                return p.present ||
                    (p.carrierKnowledgeIndex != KnownUnit::NO_CARRIER &&
                     (p.engineUnitId != NO_UNIT || p.realHp > 0.0));
            };
            const std::size_t pairCount = m_unitCount * m_unitCount;
            if (m_local.weapon)
            {
                tables->weaponRange1.assign(pairCount, 0.0);
                tables->weaponRange1Valid.assign(pairCount, 0);
            }
            if (m_local.weaponSlots)
            {
                tables->weaponSlotsRange1.assign(pairCount, {0.0, 0.0});
                tables->weaponSlotsRange1Valid.assign(pairCount, 0);
            }
            tables->indirectSpans.resize(m_unitCount);
            std::size_t totalIndirectDists = 0;
            for (std::size_t a = 0; a < m_unitCount; ++a)
            {
                if (!unitHasLiveHandle(a))
                    continue;
                const int minR = std::max(1, m_static->unitRanges[a].first);
                const int maxR = std::max(minR, m_static->unitRanges[a].second);
                if (maxR > 1)
                {
                    const int spanMin = std::max(2, minR);
                    tables->indirectSpans[a] = {spanMin, maxR, totalIndirectDists};
                    totalIndirectDists += static_cast<std::size_t>(maxR - spanMin + 1);
                }
            }
            if (totalIndirectDists > 0)
            {
                if (m_local.weapon)
                {
                    tables->weaponIndirect.assign(totalIndirectDists * m_unitCount, 0.0);
                    tables->weaponIndirectValid.assign(totalIndirectDists * m_unitCount, 0);
                }
                if (m_local.weaponSlots)
                {
                    tables->weaponSlotsIndirect.assign(totalIndirectDists * m_unitCount, {0.0, 0.0});
                    tables->weaponSlotsIndirectValid.assign(totalIndirectDists * m_unitCount, 0);
                }
            }
            for (std::size_t a = 0; a < m_unitCount; ++a)
            {
                if (!unitHasLiveHandle(a))
                    continue;
                const auto & pa = m_local.units[a];
                const auto & sp = tables->indirectSpans[a];
                for (std::size_t b = 0; b < m_unitCount; ++b)
                {
                    if (!unitHasLiveHandle(b) || pa.enemy == m_local.units[b].enemy)
                        continue;
                    const std::size_t flat = a * m_unitCount + b;
                    if (m_local.weapon)
                    {
                        tables->weaponRange1[flat] = m_local.weapon(static_cast<int>(a), static_cast<int>(b), 1);
                        tables->weaponRange1Valid[flat] = 1;
                    }
                    if (m_local.weaponSlots)
                    {
                        tables->weaponSlotsRange1[flat] = m_local.weaponSlots(static_cast<int>(a), static_cast<int>(b), 1);
                        tables->weaponSlotsRange1Valid[flat] = 1;
                    }
                    if (sp.minR > 0 && sp.maxR >= sp.minR)
                    {
                        for (int d = sp.minR; d <= sp.maxR; ++d)
                        {
                            const std::size_t slot =
                                (sp.offset + static_cast<std::size_t>(d - sp.minR)) * m_unitCount + b;
                            if (m_local.weapon)
                            {
                                tables->weaponIndirect[slot] = m_local.weapon(static_cast<int>(a), static_cast<int>(b), d);
                                tables->weaponIndirectValid[slot] = 1;
                            }
                            if (m_local.weaponSlots)
                            {
                                tables->weaponSlotsIndirect[slot] =
                                    m_local.weaponSlots(static_cast<int>(a), static_cast<int>(b), d);
                                tables->weaponSlotsIndirectValid[slot] = 1;
                            }
                        }
                    }
                }
            }
        }
        profile.next(EvaluationProfile::Phase::OwnFireWarm);
        if (m_local.ownFire)
        {
            struct PostShot1State
            {
                int shooterSlot{-1};
                double targetHpAfter{0.0};
                std::array<int, 2> targetAmmoAfter{0, 0};
            };
            struct SecondShooterSite
            {
                int slot{-1};
                int bundleUnitId{NO_UNIT};
                TilePoint dest{INVALID_TILE};
                double actorRealHp{0.0};
            };
            std::unordered_map<std::int32_t, std::vector<PostShot1State>> statesByTarget;
            std::unordered_map<std::int32_t, std::vector<SecondShooterSite>> sitesByTarget;
            for (const auto & member : m_problem.actors())
            {
                for (const auto & cand : member.candidates)
                {
                    if (!cand.plannable || !cand.source.replyFacts ||
                        cand.source.bundle.components.size() != 1)
                    {
                        continue;
                    }
                    const auto & comp = cand.source.bundle.components.front();
                    if (comp.kind != ComponentKind::Fire)
                        continue;
                    const FireFacts & fire = comp.fire;
                    if (isTerrainTargetId(fire.targetUnitId) || !std::isfinite(fire.targetRealHp) ||
                        fire.targetRealHp <= 0.0)
                    {
                        continue;
                    }
                    const double hpAfter = engineHpAfterReply(
                        fire.targetRealHp, engineShotDamage(fire.isolated.damage));
                    if (hpAfter > 0.0)
                    {
                        std::array<int, 2> ammoAfter = fire.targetAmmo;
                        if (fire.isolated.counter >= 0.0 && fire.isolated.counterWeapon >= 0 &&
                            fire.isolated.counterWeapon < 2 && ammoAfter[fire.isolated.counterWeapon] > 0)
                        {
                            --ammoAfter[fire.isolated.counterWeapon];
                        }
                        auto & stVec = statesByTarget[fire.targetUnitId];
                        const bool dupSt = std::ranges::any_of(stVec, [&](const PostShot1State & s) {
                            return s.shooterSlot == member.canonicalSlot &&
                                   std::bit_cast<std::uint64_t>(s.targetHpAfter) == std::bit_cast<std::uint64_t>(hpAfter) &&
                                   s.targetAmmoAfter == ammoAfter;
                        });
                        if (!dupSt)
                            stVec.push_back({member.canonicalSlot, hpAfter, ammoAfter});
                    }
                    auto & siteVec = sitesByTarget[fire.targetUnitId];
                    const double aHp = cand.source.replyFacts->actorRealHp;
                    const bool dupSite = std::ranges::any_of(siteVec, [&](const SecondShooterSite & s) {
                        return s.slot == member.canonicalSlot && s.dest == cand.source.bundle.destination &&
                               std::bit_cast<std::uint64_t>(s.actorRealHp) == std::bit_cast<std::uint64_t>(aHp);
                    });
                    if (!dupSite)
                        siteVec.push_back({member.canonicalSlot, cand.source.bundle.unitId, cand.source.bundle.destination, aHp});
                }
            }
            for (const auto & [tgtId, stVec] : statesByTarget)
            {
                const auto sIt = sitesByTarget.find(tgtId);
                if (sIt == sitesByTarget.end())
                    continue;
                std::vector<int> distinctSlots;
                for (const auto & site : sIt->second)
                {
                    if (std::ranges::find(distinctSlots, site.slot) == distinctSlots.end())
                        distinctSlots.push_back(site.slot);
                }
                static constexpr std::size_t THIRD_SHOOTER_COUNT = 3;
                const bool hasThirdShooter = distinctSlots.size() >= THIRD_SHOOTER_COUNT;
                struct PostShot2State
                {
                    int slot1{-1};
                    int slot2{-1};
                    double targetHpAfter{0.0};
                    std::array<int, 2> targetAmmoAfter{0, 0};
                };
                std::vector<PostShot2State> shot2States;
                for (const auto & site : sIt->second)
                {
                    for (const auto & st : stVec)
                    {
                        if (st.shooterSlot == site.slot)
                            continue;
                        const auto key = PrewarmedCombatTables::makeOwnFireKey(
                            site.bundleUnitId, site.dest, tgtId, site.actorRealHp, st.targetHpAfter, st.targetAmmoAfter);
                        const OwnFireReport rep = m_local.ownFire(
                            site.bundleUnitId, site.dest, tgtId, site.actorRealHp, st.targetHpAfter, st.targetAmmoAfter);
                        tables->prewarmedOwnFire.emplace_back(key, rep);
                        if (hasThirdShooter && rep.damage > 0.0)
                        {
                            const double hpAfter2 = engineHpAfterReply(st.targetHpAfter, engineShotDamage(rep.damage));
                            if (hpAfter2 > 0.0)
                            {
                                std::array<int, 2> ammoAfter2 = st.targetAmmoAfter;
                                if (rep.counter >= 0.0 && rep.counterWeapon >= 0 && rep.counterWeapon < 2 &&
                                    ammoAfter2[rep.counterWeapon] > 0)
                                {
                                    --ammoAfter2[rep.counterWeapon];
                                }
                                const int sLo = std::min(st.shooterSlot, site.slot);
                                const int sHi = std::max(st.shooterSlot, site.slot);
                                const bool dup2 = std::ranges::any_of(shot2States, [&](const PostShot2State & s2) {
                                    return s2.slot1 == sLo && s2.slot2 == sHi &&
                                           std::bit_cast<std::uint64_t>(s2.targetHpAfter) == std::bit_cast<std::uint64_t>(hpAfter2) &&
                                           s2.targetAmmoAfter == ammoAfter2;
                                });
                                if (!dup2)
                                    shot2States.push_back({sLo, sHi, hpAfter2, ammoAfter2});
                            }
                        }
                    }
                }
                for (const auto & site : sIt->second)
                {
                    for (const auto & s2 : shot2States)
                    {
                        if (site.slot == s2.slot1 || site.slot == s2.slot2)
                            continue;
                        const auto key = PrewarmedCombatTables::makeOwnFireKey(
                            site.bundleUnitId, site.dest, tgtId, site.actorRealHp, s2.targetHpAfter, s2.targetAmmoAfter);
                        const OwnFireReport rep = m_local.ownFire(
                            site.bundleUnitId, site.dest, tgtId, site.actorRealHp, s2.targetHpAfter, s2.targetAmmoAfter);
                        tables->prewarmedOwnFire.emplace_back(key, rep);
                    }
                }
            }
            std::sort(tables->prewarmedOwnFire.begin(), tables->prewarmedOwnFire.end(),
                      [](const auto & a, const auto & b) { return a.first < b.first; });
            tables->prewarmedOwnFire.erase(
                std::unique(tables->prewarmedOwnFire.begin(), tables->prewarmedOwnFire.end(),
                            [](const auto & a, const auto & b) { return a.first == b.first; }),
                tables->prewarmedOwnFire.end());
        }
        profile.next(EvaluationProfile::Phase::CombatTableFinish);
        if (m_fast)
        {
            tables->gridMinStepCost = m_fast->gridMinStepCost;
            tables->gridMaxFiniteCost = m_fast->gridMaxFiniteCost;
        }
        // Prewarm ALL ring and step turn profiles without artificial weapon-range cap.
        for (std::size_t u = 0; u < m_local.units.size(); ++u)
        {
            const auto & p = m_local.units[u];
            if (!p.present)
                continue;
            const int g = pawnTravelGrid(p);
            if (g < 0 || static_cast<std::size_t>(g) >= m_local.grids.size())
                continue;
            const int mv = std::max(1, p.movement);
            const auto [minR, maxR] = m_static->unitRanges[u];
            const PrewarmedCombatTables::StepProfile sp{g, mv};
            if (std::ranges::find(tables->stepProfiles, sp) == tables->stepProfiles.end())
                tables->stepProfiles.push_back(sp);
            const PrewarmedCombatTables::RingProfile rp{g, std::max(1, minR), std::max(std::max(1, minR), maxR)};
            if (std::ranges::find(tables->ringProfiles, rp) == tables->ringProfiles.end())
                tables->ringProfiles.push_back(rp);
        }
        m_prewarmed = std::move(tables);
        if (m_local.ownFire && m_prewarmed)
        {
            auto rawOwnFire = m_local.ownFire;
            const auto prewarmedOwnFire = m_prewarmed;
            m_local.ownFire = [rawOwnFire = std::move(rawOwnFire), prewarmedOwnFire](
                                  int a, TilePoint from, int b, double actorHp,
                                  double targetHp, std::array<int, 2> targetAmmo) -> OwnFireReport {
                OwnFireReport cached{};
                if (prewarmedOwnFire->tryOwnFire(a, from, b, actorHp, targetHp, targetAmmo, cached))
                    return cached;
                const OwnFireReport computed = rawOwnFire(a, from, b, actorHp, targetHp, targetAmmo);
                prewarmedOwnFire->storeOwnFire(a, from, b, actorHp, targetHp, targetAmmo, computed);
                return computed;
            };
        }
        profile.next(EvaluationProfile::Phase::ProductionWarm);
        if (m_productionModel != nullptr && m_productionModel->valid())
        {
            m_productionModel->prewarmForParallelEval(true, &m_work);
            static constexpr std::size_t OPEN_SITE_PREWARM_BITS = 64;
            const auto buildMaskSites = [](const std::vector<TilePoint> & factories, std::uint64_t mask) {
                std::vector<TilePoint> openSites;
                openSites.reserve(factories.size());
                for (std::size_t i = 0; i < factories.size(); ++i)
                {
                    if ((mask & (std::uint64_t{1} << i)) != 0ULL)
                        openSites.push_back(factories[i]);
                }
                return openSites;
            };
            const auto planBuiltAtTile = [](const ProductionPlan & p, TilePoint t) {
                return std::ranges::any_of(p.orders, [t](const ProductionBuildOrder & o) { return o.tile == t; });
            };
            if (m_fast && !m_static->friendlyFactories.empty() &&
                m_static->friendlyFactories.size() <= OPEN_SITE_PREWARM_BITS)
            {
                const MilliFunds spendable = m_productionModel->currentFunds();
                if (spendable > 0)
                {
                    const std::uint64_t allMask = m_static->friendlyFactories.size() == OPEN_SITE_PREWARM_BITS
                        ? ~std::uint64_t{0}
                        : ((std::uint64_t{1} << m_static->friendlyFactories.size()) - 1ULL);
                    const auto factoryBitAt = [&](TilePoint tile) -> std::uint64_t {
                        if (tile.x < 0 || tile.x >= m_local.width || tile.y < 0 || tile.y >= m_local.height)
                            return 0;
                        const std::size_t cell = static_cast<std::size_t>(tile.y) * static_cast<std::size_t>(m_local.width) +
                            static_cast<std::size_t>(tile.x);
                        const auto & factoryByCell = m_static->friendlyFactoryIdxByCell;
                        const auto site = cell < factoryByCell.size() ? factoryByCell[cell] : -1;
                        return site < 0 ? 0 : std::uint64_t{1} << static_cast<std::size_t>(site);
                    };
                    std::uint64_t possibleOccupancy = 0;
                    std::uint64_t fixedOccMask = 0;
                    for (std::size_t ki = 0; ki < m_local.units.size(); ++ki)
                    {
                        const auto & pawn = m_local.units[ki];
                        if (!pawn.present)
                            continue;
                        const auto bit = factoryBitAt(pawn.tile);
                        possibleOccupancy |= bit;
                        if (!pawn.enemy && m_static->isOwnActorKi[ki] == 0)
                            fixedOccMask |= bit;
                    }
                    // Before reply, positions can only come from the existing units,
                    // selected destinations, or transported units' unload tiles.
                    for (const auto & actor : m_problem.actors())
                    {
                        for (const auto & candidate : actor.candidates)
                        {
                            possibleOccupancy |= factoryBitAt(candidate.destination);
                            for (const auto & component : candidate.source.bundle.components)
                            {
                                if (component.kind == ComponentKind::Service &&
                                    component.service.serviceKind == ServiceActionKind::Unload)
                                    possibleOccupancy |= factoryBitAt(component.service.unloadTile);
                            }
                        }
                        if (possibleOccupancy == allMask)
                            break;
                    }
                    const std::uint64_t baseMask = allMask & ~fixedOccMask;
                    if (baseMask != 0ULL && m_work > 0)
                    {
                        const ProductionPlan basePlan = m_productionModel->planBuilds(
                            buildMaskSites(m_static->friendlyFactories, baseMask), spendable, {}, &m_work);
                        const MilliFunds baseVal = std::max<MilliFunds>(0, basePlan.totalValue - basePlan.saveOnlyValue);
                        m_fast->openSiteValueCache.emplace(FastCache::OpenSiteCacheKey{baseMask, spendable, false}, baseVal);
                        for (std::size_t i = 0; i < m_static->friendlyFactories.size() && m_work > 0; ++i)
                        {
                            const std::uint64_t bit = std::uint64_t{1} << i;
                            const std::uint64_t subMask = baseMask & ~bit;
                            if ((baseMask & possibleOccupancy & bit) == 0ULL || subMask == 0ULL)
                                continue;
                            const FastCache::OpenSiteCacheKey subKey{subMask, spendable, false};
                            if (m_fast->openSiteValueCache.contains(subKey))
                                continue;
                            // Exact monotonicity: an untruncated optimum that skips site i stays optimal without site i.
                            if (!basePlan.budgetExhausted && !planBuiltAtTile(basePlan, m_static->friendlyFactories[i]))
                            {
                                m_fast->openSiteValueCache.emplace(subKey, baseVal);
                                continue;
                            }
                            m_fast->openSiteValueCache.emplace(
                                subKey,
                                m_productionModel->marginalOpenSitesValue(
                                    buildMaskSites(m_static->friendlyFactories, subMask), spendable, {}, &m_work));
                        }
                    }
                }
            }
            if (m_fast && !m_static->enemyFactories.empty() &&
                m_static->enemyFactories.size() <= OPEN_SITE_PREWARM_BITS)
            {
                const MilliFunds eModelFunds = m_productionModel->enemySpendableFunds();
                const MilliFunds eSpendable = eModelFunds > 0 ? eModelFunds : std::max<MilliFunds>(0, m_local.enemyFunds);
                const std::uint64_t eAllMask = m_static->enemyFactories.size() == OPEN_SITE_PREWARM_BITS
                    ? ~std::uint64_t{0}
                    : ((std::uint64_t{1} << m_static->enemyFactories.size()) - 1ULL);
                std::uint64_t eFixedOccMask = 0;
                for (std::size_t ki = 0; ki < m_local.units.size(); ++ki)
                {
                    const auto & up = m_local.units[ki];
                    if (!up.present || !up.enemy || up.movement > 0 ||
                        up.tile.x < 0 || up.tile.x >= m_local.width ||
                        up.tile.y < 0 || up.tile.y >= m_local.height)
                    {
                        continue;
                    }
                    const std::size_t cIdx = static_cast<std::size_t>(up.tile.y) * static_cast<std::size_t>(m_local.width) +
                        static_cast<std::size_t>(up.tile.x);
                    const std::int32_t fi = cIdx < m_static->enemyFactoryIdxByCell.size()
                        ? m_static->enemyFactoryIdxByCell[cIdx] : -1;
                    if (fi >= 0)
                        eFixedOccMask |= (std::uint64_t{1} << static_cast<std::size_t>(fi));
                }
                const bool hasEnemyBuildable = !m_productionModel->input().templates.empty() &&
                    std::ranges::any_of(m_productionModel->input().sites, [](const UnifiedProductionSite & s) {
                        return s.owner == OwnerSign::Enemy && !s.buildableTemplateIndices.empty();
                    });
                const std::uint64_t eBaseMask = eAllMask & ~eFixedOccMask;
                if (eBaseMask != 0ULL && m_work > 0)
                {
                    if (hasEnemyBuildable)
                    {
                        const ProductionPlan eBasePlan = m_productionModel->enemyPlanBuilds(
                            buildMaskSites(m_static->enemyFactories, eBaseMask), eSpendable, &m_work);
                        const MilliFunds eBaseVal = std::max<MilliFunds>(0, eBasePlan.totalValue - eBasePlan.saveOnlyValue);
                        m_fast->openSiteValueCache.emplace(FastCache::OpenSiteCacheKey{eBaseMask, eSpendable, true}, eBaseVal);
                        for (std::size_t i = 0; i < m_static->enemyFactories.size() && m_work > 0; ++i)
                        {
                            const std::uint64_t bit = std::uint64_t{1} << i;
                            const std::uint64_t subMask = eBaseMask & ~bit;
                            if ((eBaseMask & bit) == 0ULL || subMask == 0ULL)
                                continue;
                            const FastCache::OpenSiteCacheKey subKey{subMask, eSpendable, true};
                            if (m_fast->openSiteValueCache.contains(subKey))
                                continue;
                            if (!eBasePlan.budgetExhausted && !planBuiltAtTile(eBasePlan, m_static->enemyFactories[i]))
                            {
                                m_fast->openSiteValueCache.emplace(subKey, eBaseVal);
                                continue;
                            }
                            m_fast->openSiteValueCache.emplace(
                                subKey,
                                m_productionModel->enemyMarginalOpenSitesValue(
                                    buildMaskSites(m_static->enemyFactories, subMask), eSpendable, &m_work));
                        }
                    }
                    else
                    {
                        const auto prewarmStaticEnemyMask = [&](std::uint64_t mask) {
                            const FastCache::OpenSiteCacheKey eKey{mask, eSpendable, true};
                            if (mask == 0ULL || m_work <= 0 || m_fast->openSiteValueCache.contains(eKey))
                                return;
                            m_fast->openSiteValueCache.emplace(
                                eKey,
                                m_productionModel->enemyMarginalOpenSitesValue(
                                    buildMaskSites(m_static->enemyFactories, mask), eSpendable, &m_work));
                        };
                        prewarmStaticEnemyMask(eBaseMask);
                        for (std::size_t i = 0; i < m_static->enemyFactories.size(); ++i)
                        {
                            const std::uint64_t bit = std::uint64_t{1} << i;
                            if ((eBaseMask & bit) != 0ULL)
                                prewarmStaticEnemyMask(eBaseMask & ~bit);
                        }
                    }
                }
            }
        }
        m_combatTablesPrewarmed = true;
    }

    void UnifiedTeamEvaluator::bindWorkerCallbacks(bool allowMainThreadCallbacks)
    {
        if (!m_isWorkerClone || m_masterOwner == nullptr || !m_workerOwnedLocal)
            return;
        m_allowMainThreadCallbacks = allowMainThreadCallbacks;
        const UnifiedTeamEvaluator & master = *m_masterOwner;
        const auto prewarmed = m_prewarmed;

        if (master.m_local.weapon)
        {
            m_workerOwnedLocal->weapon =
                [this, &master, prewarmed, allowMainThreadCallbacks](int a, int b, int dist) -> double {
                double val = 0.0;
                if (prewarmed && prewarmed->tryWeapon(a, b, dist, val))
                    return val;
                if (allowMainThreadCallbacks)
                    return master.m_local.weapon(a, b, dist);
                m_workerNeedsMainThread = true;
                return 0.0;
            };
        }
        else
        {
            m_workerOwnedLocal->weapon = {};
        }

        if (master.m_local.weaponSlots)
        {
            m_workerOwnedLocal->weaponSlots =
                [this, &master, prewarmed, allowMainThreadCallbacks](int a, int b, int dist) -> std::array<double, 2> {
                std::array<double, 2> val{0.0, 0.0};
                if (prewarmed && prewarmed->tryWeaponSlots(a, b, dist, val))
                    return val;
                if (allowMainThreadCallbacks)
                    return master.m_local.weaponSlots(a, b, dist);
                m_workerNeedsMainThread = true;
                return {0.0, 0.0};
            };
        }
        else
        {
            m_workerOwnedLocal->weaponSlots = {};
        }

        if (master.m_local.defense)
        {
            m_workerOwnedLocal->defense =
                [this, &master, prewarmed, allowMainThreadCallbacks](int ki, TilePoint at) -> TerrainDefenseRule {
                TerrainDefenseRule rule{};
                if (prewarmed && prewarmed->tryDefense(ki, at, rule))
                    return rule;
                if (allowMainThreadCallbacks)
                    return master.m_local.defense(ki, at);
                m_workerNeedsMainThread = true;
                return TerrainDefenseRule{};
            };
        }
        else
        {
            m_workerOwnedLocal->defense = {};
        }

        if (master.m_local.canRepairOnTerrain)
        {
            m_workerOwnedLocal->canRepairOnTerrain =
                [this, &master, prewarmed, allowMainThreadCallbacks](int ki, TilePoint at) -> bool {
                bool ok = false;
                if (prewarmed && prewarmed->tryCanRepair(ki, at, ok))
                    return ok;
                if (allowMainThreadCallbacks)
                    return master.m_local.canRepairOnTerrain(ki, at);
                m_workerNeedsMainThread = true;
                return false;
            };
        }
        else
        {
            m_workerOwnedLocal->canRepairOnTerrain = {};
        }

        if (master.m_local.repairStepsOnTerrain)
        {
            m_workerOwnedLocal->repairStepsOnTerrain =
                [this, &master, prewarmed, allowMainThreadCallbacks](int ki, TilePoint at) -> std::int32_t {
                std::int32_t steps = 0;
                if (prewarmed && prewarmed->tryRepairSteps(ki, at, steps))
                    return steps;
                if (allowMainThreadCallbacks)
                    return master.m_local.repairStepsOnTerrain(ki, at);
                m_workerNeedsMainThread = true;
                return 0;
            };
        }
        else
        {
            m_workerOwnedLocal->repairStepsOnTerrain = {};
        }

        if (master.m_local.ownFire)
        {
            m_workerOwnedLocal->ownFire =
                [this, &master, prewarmed, allowMainThreadCallbacks](
                    int a, TilePoint from, int b, double actorHp,
                    double targetHp, std::array<int, 2> targetAmmo) -> OwnFireReport {
                OwnFireReport cached{};
                if (prewarmed && prewarmed->tryOwnFire(a, from, b, actorHp, targetHp, targetAmmo, cached))
                    return cached;
                if (allowMainThreadCallbacks)
                    return master.m_local.ownFire(a, from, b, actorHp, targetHp, targetAmmo);
                m_workerNeedsMainThread = true;
                OwnFireReport abortReport{};
                abortReport.damage = -1.0;
                return abortReport;
            };
        }
        else
        {
            m_workerOwnedLocal->ownFire = {};
        }

        if (master.m_local.envWeapon)
        {
            m_workerOwnedLocal->envWeapon =
                [this, &master, prewarmed, allowMainThreadCallbacks](int ki, TilePoint at) -> double {
                double val = 0.0;
                if (prewarmed && prewarmed->tryEnvWeapon(ki, at, val))
                    return val;
                if (allowMainThreadCallbacks)
                    return master.m_local.envWeapon(ki, at);
                m_workerNeedsMainThread = true;
                return 0.0;
            };
        }
        else
        {
            m_workerOwnedLocal->envWeapon = {};
        }
    }

    bool UnifiedTeamEvaluator::supportsParallelEval() const
    {
        return m_static != nullptr && m_combatTablesPrewarmed &&
            (!m_stockContext.valid() || m_stockTuned) &&
            m_local.orderedOpening == nullptr &&
            (!m_hqRankFn || static_cast<bool>(m_hqRankWorkerFactory));
    }

    UnifiedTeamEvaluator::WorkerEvalScratch::WorkerEvalScratch() = default;
    UnifiedTeamEvaluator::WorkerEvalScratch::~WorkerEvalScratch() = default;
    UnifiedTeamEvaluator::WorkerEvalScratch::WorkerEvalScratch(WorkerEvalScratch &&) noexcept = default;
    UnifiedTeamEvaluator::WorkerEvalScratch & UnifiedTeamEvaluator::WorkerEvalScratch::operator=(WorkerEvalScratch &&) noexcept = default;

    UnifiedTeamEvaluator::WorkerEvalScratch UnifiedTeamEvaluator::createWorkerScratch() const
    {
        EvaluationProfile::Clock::time_point start{};
        if (m_evaluationProfile != nullptr)
            start = EvaluationProfile::Clock::now();
        WorkerEvalScratch s;
        s.owner = this;
        s.worker = std::unique_ptr<UnifiedTeamEvaluator>(new UnifiedTeamEvaluator(*this, WorkerCloneTag{}));
        if (s.worker->m_evaluationProfile != nullptr)
        {
            s.worker->m_evaluationProfile->record(
                EvaluationProfile::Phase::WorkerConstruct, EvaluationProfile::Clock::now() - start);
        }
        return s;
    }

    UnifiedTeamEvaluator::WorkerEvalResult UnifiedTeamEvaluator::evaluateTeamConst(
        std::span<const int> choices,
        WorkerEvalScratch & scratch,
        bool allowMainThreadCallbacks,
        const UnifiedTeamScore * pruneFloor,
        bool captureEconomicEval,
        std::span<const CombatFireOrder> fireOrdersOverride,
        bool useDefaultFireOrders,
        std::int64_t workBudget,
        bool recordPolicyTrace) const
    {
        WorkerEvalResult res;
        if (!allowMainThreadCallbacks &&
            (!m_combatTablesPrewarmed || (m_stockContext.valid() && !m_stockTuned) ||
             m_local.orderedOpening != nullptr))
        {
            res.needsMainThreadEval = true;
            return res;
        }
        if (scratch.owner != this || !scratch.worker)
            scratch = createWorkerScratch();
        UnifiedTeamEvaluator & w = *scratch.worker;
        if (w.m_allowMainThreadCallbacks != allowMainThreadCallbacks)
            w.bindWorkerCallbacks(allowMainThreadCallbacks);
        if (w.m_syncedBaselineVersion != m_stockBaselineVersion)
        {
            w.m_stockTuned = m_stockTuned;
            w.m_baselineFloor = m_baselineFloor;
            if (w.m_stockContext.valid())
            {
                const auto prices = m_stockContext.installedPrices();
                if (!prices.empty())
                    w.m_stockContext.installPrices(prices);
            }
            if (w.m_fast && w.m_fast->stockMemo)
                clearStockMemoState(w.m_fast->stockMemo.get());
            w.m_syncedBaselineVersion = m_stockBaselineVersion;
        }
        if (m_local.movementCache && w.m_workerOwnedLocal->movementCache &&
            w.m_syncedUnblockedCount != m_local.movementCache->unblockedFields.size())
        {
            for (const auto & [k, v] : m_local.movementCache->unblockedFields)
                w.m_workerOwnedLocal->movementCache->unblockedFields.try_emplace(k, v);
            w.m_syncedUnblockedCount = m_local.movementCache->unblockedFields.size();
        }
        const std::int64_t startWork = workBudget >= 0 ? workBudget : m_work;
        w.m_workerNeedsMainThread = false;
        w.m_workerOwnedWork = startWork;
        w.m_evals = 0;
        w.m_pruned = 0;
        w.m_committedTrWinTargets = m_committedTrWinTargets;
        w.m_committedConcededMask = m_committedConcededMask;
        w.m_hasCommittedConcededMask = m_hasCommittedConcededMask;

        ReplyPassEvaluation econEval;
        ReplyPassEvaluation * econPtr = captureEconomicEval ? &econEval : nullptr;
        std::vector<WorkerEvalResult::PolicyStep> trace;
        bool hasGeo = false;
        std::int64_t geoVal = 0;

        res.score = w.evaluateCore(
            choices, pruneFloor, econPtr, fireOrdersOverride, useDefaultFireOrders,
            recordPolicyTrace ? &trace : nullptr, &hasGeo, &geoVal);
        res.needsMainThreadEval = w.m_workerNeedsMainThread;
        if (!res.needsMainThreadEval)
        {
            res.workUsed = std::max<std::int64_t>(0, startWork - w.m_workerOwnedWork);
            res.evalsUsed = w.m_evals;
            res.prunedUsed = w.m_pruned;
            res.hasGeodesicProgress = hasGeo;
            res.geodesicProgress = geoVal;
            res.policyTrace = std::move(trace);
            if (captureEconomicEval)
                res.economicEval = std::move(econEval);
            res.transportWinTargets = w.m_lastEconTrWinEntries;
            res.econConcededMask = w.m_lastEconConcededMask;
        }
        return res;
    }

    // P0-3: replay recorded worker steps in canonical order against tightened floor so parallel pruning matches 1T.
    bool UnifiedTeamEvaluator::replayWorkerResultAgainstFloor(
        const WorkerEvalResult & res,
        const UnifiedTeamScore * currentFloor,
        const UnifiedTeamScore * batchFloor,
        UnifiedTeamScore & outScore,
        std::int64_t & outWorkUsed,
        int & outEvalsUsed,
        int & outPrunedUsed) const
    {
        outScore = UnifiedTeamScore{};
        outWorkUsed = 0;
        outEvalsUsed = 0;
        outPrunedUsed = 0;
        if (res.needsMainThreadEval)
            return false;
        const bool floorUnchanged =
            (currentFloor == nullptr && batchFloor == nullptr) ||
            (currentFloor != nullptr && batchFloor != nullptr &&
             currentFloor->valid == batchFloor->valid &&
             currentFloor->worstHqRank == batchFloor->worstHqRank &&
             currentFloor->worstEconomicValue == batchFloor->worstEconomicValue &&
             currentFloor->abandonedCapturePoints == batchFloor->abandonedCapturePoints &&
             currentFloor->geodesicProgress == batchFloor->geodesicProgress &&
             currentFloor->bindingPolicy == batchFloor->bindingPolicy &&
             currentFloor->bindingTargetUnit == batchFloor->bindingTargetUnit);
        if (floorUnchanged)
        {
            outScore = res.score;
            outWorkUsed = res.workUsed;
            outEvalsUsed = res.evalsUsed;
            outPrunedUsed = res.prunedUsed;
            return true;
        }
        if (currentFloor == nullptr || !currentFloor->valid || batchFloor == nullptr || !batchFloor->valid)
            return false;
        if (res.policyTrace.empty())
            return false;
        const bool bindingChanged = res.policyTrace.size() > 1 &&
            (currentFloor->bindingPolicy != batchFloor->bindingPolicy ||
             currentFloor->bindingTargetUnit != batchFloor->bindingTargetUnit);
        if (bindingChanged && !res.score.valid)
            return false;
        std::vector<std::size_t> replayOrder;
        replayOrder.reserve(res.policyTrace.size());
        for (std::size_t i = 0; i < res.policyTrace.size(); ++i)
            replayOrder.push_back(i);
        if (bindingChanged && currentFloor->bindingPolicy != TacticalReply::Economic)
        {
            for (std::size_t pi = 1; pi < replayOrder.size(); ++pi)
            {
                const auto & st = res.policyTrace[replayOrder[pi]];
                if (st.policy == currentFloor->bindingPolicy && st.targetId == currentFloor->bindingTargetUnit)
                {
                    if (pi > 1)
                    {
                        std::rotate(
                            replayOrder.begin() + 1,
                            replayOrder.begin() + static_cast<std::ptrdiff_t>(pi),
                            replayOrder.begin() + static_cast<std::ptrdiff_t>(pi + 1));
                    }
                    break;
                }
            }
        }
        UnifiedTeamScore summary;
        bool hasAny = false;
        std::int64_t accWork = 0;
        int accEvals = 0;
        const auto floorPrefix = std::tuple{
            std::get<0>(currentFloor->worstHqRank), currentFloor->worstEconomicValue,
            -currentFloor->abandonedCapturePoints};
        for (const std::size_t rIdx : replayOrder)
        {
            const auto & step = res.policyTrace[rIdx];
            accWork += step.workDelta;
            ++accEvals;
            const auto & pt = step.score;
            if (!pt.valid)
            {
                outScore = UnifiedTeamScore{};
                outWorkUsed = accWork;
                outEvalsUsed = accEvals;
                outPrunedUsed = 0;
                return true;
            }
            const auto pointPrefix = std::tuple{
                std::get<0>(pt.worstHqRank), pt.worstEconomicValue, -pt.abandonedCapturePoints};
            if (pointPrefix < floorPrefix)
            {
                outScore = UnifiedTeamScore{};
                outWorkUsed = accWork;
                outEvalsUsed = accEvals;
                outPrunedUsed = 1;
                return true;
            }
            if (pointPrefix == floorPrefix)
            {
                if (!res.hasGeodesicProgress)
                    return false;
                if (res.geodesicProgress <= currentFloor->geodesicProgress)
                {
                    outScore = UnifiedTeamScore{};
                    outWorkUsed = accWork;
                    outEvalsUsed = accEvals;
                    outPrunedUsed = 1;
                    return true;
                }
            }
            if (!hasAny || summary.strictlyBetterThan(pt))
            {
                summary = pt;
                hasAny = true;
            }
        }
        if (hasAny && res.score.valid)
        {
            summary.geodesicProgress = res.score.geodesicProgress;
            outScore = summary;
            outWorkUsed = res.workUsed;
            outEvalsUsed = res.evalsUsed;
            outPrunedUsed = res.prunedUsed;
            return true;
        }
        return false;
    }

    void UnifiedTeamEvaluator::commitWorkerMetrics(std::int64_t workUsed, int evalsUsed, int prunedUsed)
    {
        if (workUsed > 0)
            m_work = std::max<std::int64_t>(0, m_work - workUsed);
        m_evals += evalsUsed;
        m_pruned += prunedUsed;
    }

    void UnifiedTeamEvaluator::commitWorkerTransportTargets(const WorkerEvalResult & res)
    {
        m_committedTrWinTargets = res.transportWinTargets;
        m_committedConcededMask = res.econConcededMask;
        m_hasCommittedConcededMask = !res.econConcededMask.empty();
    }

    void UnifiedTeamEvaluator::commitLastEvalTransportTargets()
    {
        m_committedTrWinTargets = m_lastEconTrWinEntries;
        m_committedConcededMask = m_lastEconConcededMask;
        m_hasCommittedConcededMask = !m_lastEconConcededMask.empty();
    }

    void UnifiedTeamEvaluator::refreshStockBaseline(const ReplyPassEvaluation & eval)
    {
        if (!m_stockContext.valid())
            return;
        // Tuning can install prices before floor verification fails.
        ++m_stockBaselineVersion;
        if (m_fast && m_fast->stockMemo)
            clearStockMemoState(m_fast->stockMemo.get());
        const auto tuned = m_stockContext.tune(eval.afterReply, UNIFIED_STOCK_TUNE_ROUNDS);
        m_stockTuned = true;
        if (tuned.status == ReplyStockStatus::Valid && tuned.floor.status == ReplyStockStatus::Valid)
            m_baselineFloor = tuned.floor;
    }

    std::vector<TilePoint> UnifiedTeamEvaluator::liveEnemyPositionsFor(int, std::span<const int> choices) const
    {
        return liveEnemyPositions(choices);
    }

    std::vector<TilePoint> UnifiedTeamEvaluator::liveEnemyPositions(std::span<const int> choices) const
    {
        if (!m_static)
            return {};
        const auto killed = killedEnemiesInChoices(choices);
        std::vector<TilePoint> out;
        out.reserve(m_static->enemyUnits.size());
        for (const auto & [eKi, eTile] : m_static->enemyUnits)
        {
            if (eKi >= 0 && static_cast<std::size_t>(eKi) < killed.size() &&
                killed[static_cast<std::size_t>(eKi)] != 0)
                continue;
            out.push_back(eTile);
        }
        return out;
    }

    bool UnifiedTeamEvaluator::hasFriendlyTransports() const
    {
        return m_static && m_static->hasOwnFriendlyTransport;
    }

    bool UnifiedTeamEvaluator::hasAnyExposedActiveCapper(std::span<const int> choices) const
    {
        if (m_static && m_static->hasObservedExposedCapper)
            return true;
        for (const auto & member : m_problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (slot < 0 || static_cast<std::size_t>(slot) >= choices.size())
                continue;
            const int opt = choices[static_cast<std::size_t>(slot)];
            if (opt < 0 || static_cast<std::size_t>(opt) >= member.candidates.size())
                continue;
            if (member.candidates[static_cast<std::size_t>(opt)].capture.has_value())
                return true;
        }
        return false;
    }

    void UnifiedTeamEvaluator::fillKilledEnemiesInChoices(
        std::span<const int> choices, std::vector<std::uint8_t> & killed, bool & anyKilled) const
    {
        killed.assign(m_unitCount, 0);
        anyKilled = false;
        if (!m_fast)
            return;
        auto & fc = *m_fast;
        if (++fc.curKilledDmgGen == 0)
        {
            std::fill(fc.killedDmgGen.begin(), fc.killedDmgGen.end(), 0);
            fc.curKilledDmgGen = 1;
        }
        const std::uint32_t gen = fc.curKilledDmgGen;
        for (const auto & member : m_problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (slot < 0 || static_cast<std::size_t>(slot) >= choices.size())
                continue;
            const int opt = choices[static_cast<std::size_t>(slot)];
            if (opt < 0 || static_cast<std::size_t>(opt) >= member.candidates.size())
                continue;
            for (const auto & comp : member.candidates[static_cast<std::size_t>(opt)].source.bundle.components)
            {
                if (comp.kind != ComponentKind::Fire || comp.fire.targetUnitId == NO_UNIT || !m_static)
                    continue;
                const auto & sortedIds = m_static->enemyEngineIdsSorted;
                const auto it = std::lower_bound(sortedIds.begin(), sortedIds.end(), comp.fire.targetUnitId);
                int rawKi = NO_UNIT;
                if (it != sortedIds.end() && *it == comp.fire.targetUnitId)
                {
                    rawKi = m_static->enemyKiByEngineId[static_cast<std::size_t>(it - sortedIds.begin())];
                }
                else if (comp.fire.targetUnitId >= 0 &&
                         static_cast<std::size_t>(comp.fire.targetUnitId) < m_unitCount &&
                         m_local.units[static_cast<std::size_t>(comp.fire.targetUnitId)].enemy)
                {
                    rawKi = comp.fire.targetUnitId;
                }
                if (rawKi < 0 || static_cast<std::size_t>(rawKi) >= m_unitCount)
                    continue;
                const std::size_t tk = static_cast<std::size_t>(rawKi);
                if (fc.killedDmgGen[tk] != gen)
                {
                    fc.killedDmgGen[tk] = gen;
                    fc.killedDmgByKi[tk] = 0;
                }
                fc.killedDmgByKi[tk] += comp.fire.damageSteps;
                const int eHp = tk < m_knowledge.units().size() ? m_knowledge.units()[tk].hpRounded : UNIT_HP_STEPS;
                if (fc.killedDmgByKi[tk] >= eHp)
                {
                    killed[tk] = 1;
                    anyKilled = true;
                }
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

    namespace
    {
        struct DefaultFireAttackerInfo
        {
            int targetId{NO_UNIT};
            int unitId{NO_UNIT};
            MilliFunds counterCapital{0};
            std::int32_t damageSteps{0};
            bool diesToCounter{false};
        };

        bool compareDefaultFireAttackers(const DefaultFireAttackerInfo & a, const DefaultFireAttackerInfo & b)
        {
            const bool aDraws = a.counterCapital > 0;
            const bool bDraws = b.counterCapital > 0;
            if (aDraws != bDraws)
                return !aDraws;
            if (a.diesToCounter != b.diesToCounter)
                return !a.diesToCounter;
            if (aDraws && bDraws)
            {
                const std::int64_t aEff = static_cast<std::int64_t>(a.damageSteps) * b.counterCapital;
                const std::int64_t bEff = static_cast<std::int64_t>(b.damageSteps) * a.counterCapital;
                if (aEff != bEff)
                    return aEff > bEff;
            }
            if (a.damageSteps != b.damageSteps)
                return a.damageSteps > b.damageSteps;
            if (a.counterCapital != b.counterCapital)
                return a.counterCapital < b.counterCapital;
            return a.unitId < b.unitId;
        }
    } // namespace

    std::vector<CombatFireOrder> UnifiedTeamEvaluator::buildDefaultFireOrders(std::span<const int> choices) const
    {
        std::vector<DefaultFireAttackerInfo> firing;
        for (const auto & member : m_problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (slot < 0 || static_cast<std::size_t>(slot) >= choices.size())
                continue;
            const int opt = choices[static_cast<std::size_t>(slot)];
            if (opt < 0 || static_cast<std::size_t>(opt) >= member.candidates.size())
                continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
            if (cand.targetUnitId == NO_UNIT)
                continue;
            const auto * comp = singleComponentOf(cand.source.bundle);
            MilliFunds counterCap = 0;
            std::int32_t dmgSteps = 0;
            bool dies = false;
            if (comp != nullptr && comp->kind == ComponentKind::Fire)
            {
                dmgSteps = comp->fire.damageSteps;
                const bool hasKnown = member.knowledgeUnitIndex >= 0 &&
                    static_cast<std::size_t>(member.knowledgeUnitIndex) < m_knowledge.units().size();
                const bool indirect = hasKnown &&
                    m_knowledge.units()[static_cast<std::size_t>(member.knowledgeUnitIndex)].minRange > 1;
                bool targetCountersRanged = false;
                if (indirect && (comp->fire.counterSteps > 0 || comp->fire.isolated.counter > 0.0))
                {
                    const std::size_t bound = std::min(m_knowledge.units().size(), m_local.units.size());
                    for (std::size_t tKi = 0; tKi < bound; ++tKi)
                    {
                        if (m_local.units[tKi].engineUnitId == cand.targetUnitId)
                        {
                            targetCountersRanged = unitCanCounterOnRangeAttacks(static_cast<int>(tKi));
                            break;
                        }
                    }
                }
                if ((!indirect || targetCountersRanged) &&
                    (comp->fire.counterSteps > 0 || comp->fire.isolated.counter > 0.0))
                {
                    const MilliFunds cost = member.knowledgeUnitIndex >= 0 &&
                        static_cast<std::size_t>(member.knowledgeUnitIndex) < m_local.units.size()
                        ? m_local.units[static_cast<std::size_t>(member.knowledgeUnitIndex)].replacementCost
                        : cand.source.actor.replacementCost;
                    const double realHp = (member.knowledgeUnitIndex >= 0 &&
                        static_cast<std::size_t>(member.knowledgeUnitIndex) < m_local.units.size() &&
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
        std::stable_sort(firing.begin(), firing.end(), [](const DefaultFireAttackerInfo & a, const DefaultFireAttackerInfo & b) {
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
                    compareDefaultFireAttackers);
                for (std::size_t i = runBegin; i + 1 < runEnd; ++i)
                    orders.push_back(CombatFireOrder{firing[i].unitId, firing[i + 1].unitId});
            }
            runBegin = runEnd;
        }
        return orders;
    }

    UnifiedTeamScore UnifiedTeamEvaluator::evaluate(
        std::span<const int> choices,
        const UnifiedTeamScore * pruneFloor,
        ReplyPassEvaluation * economicOut,
        std::span<const CombatFireOrder> fireOrdersOverride,
        bool useDefaultFireOrders)
    {
        return evaluateCore(choices, pruneFloor, economicOut, fireOrdersOverride, useDefaultFireOrders, nullptr, nullptr, nullptr);
    }

    UnifiedTeamScore UnifiedTeamEvaluator::evaluateCore(
        std::span<const int> choices,
        const UnifiedTeamScore * pruneFloor,
        ReplyPassEvaluation * economicOut,
        std::span<const CombatFireOrder> fireOrdersOverride,
        bool useDefaultFireOrders,
        std::vector<WorkerEvalResult::PolicyStep> * policyTraceOut,
        bool * hasGeoOut,
        std::int64_t * geoOut)
    {
        UnifiedTeamScore worstScore;
        if (hasGeoOut != nullptr)
            *hasGeoOut = false;
        m_lastEconTrWinEntries.clear();
        m_lastEconConcededMask.clear();
        if (!m_static || !m_static->repairReplacementFieldsComplete)
            return worstScore;

        std::vector<CombatFireOrder> defaultOrders;
        if (fireOrdersOverride.empty() && useDefaultFireOrders)
            defaultOrders = buildDefaultFireOrders(choices);
        const std::span<const CombatFireOrder> orders = fireOrdersOverride.empty()
            ? std::span<const CombatFireOrder>(defaultOrders) : fireOrdersOverride;

        bool hasComputedGeo = false;
        std::int64_t cachedGeo = 0;
        bool hasEconGeoSnapshot = false;

        std::int32_t abandonedCapPts = 0;
        for (const auto & member : m_problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (slot < 0 || static_cast<std::size_t>(slot) >= choices.size())
                continue;
            const int ki = member.knowledgeUnitIndex;
            if (ki < 0 || static_cast<std::size_t>(ki) >= m_knowledge.units().size())
                continue;
            const auto & known = m_knowledge.units()[static_cast<std::size_t>(ki)];
            if (known.capturePoints <= 0)
                continue;
            const int opt = choices[static_cast<std::size_t>(slot)];
            if (opt < 0 || static_cast<std::size_t>(opt) >= member.candidates.size())
                continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
            if (cand.destination != cand.origin || !cand.capture.has_value())
                abandonedCapPts += known.capturePoints;
        }

        const std::vector<int> exposed = allExposedUnits(m_problem, m_local, choices);
        const std::vector<int> cappers = allExposedActiveCappers(m_problem, m_knowledge, m_local, choices);

        std::vector<std::pair<TacticalReply, int>> localPolicies;
        auto & policies = m_fast ? m_fast->policiesScratch : localPolicies;
        policies.clear();
        policies.emplace_back(TacticalReply::Economic, NO_UNIT);
        for (const int cKi : cappers)
            policies.emplace_back(TacticalReply::InterruptCapture, cKi);
        for (const int uKi : exposed)
            policies.emplace_back(TacticalReply::TargetUnit, uKi);

        std::vector<ReplyPassEvaluation> seenOutcomes;
        PreparedReplyPassPlan sharedPrep;
        bool hasPrepared = false;
        bool hasEconomic = false;
        UnifiedTeamScore bestPolicyWorst;
        bestPolicyWorst.valid = false;

        for (std::size_t pi = 0; pi < policies.size(); ++pi)
        {
            const auto [pol, tgt] = policies[pi];
            const std::int64_t workBefore = m_work;
            if (m_work < m_replayTariff)
                return worstScore;
            m_work -= m_replayTariff;
            ++m_evals;

            ReplyPassEvaluation eval;
            {
                EvaluationProfile::Timer profile(m_evaluationProfile.get(), EvaluationProfile::Phase::Reply);
                ScopedReplyModeGuard modeGuard(m_local, pol, tgt, &m_work);
                if (!hasPrepared)
                {
                    sharedPrep = prepareReplyPassPlan(
                        m_problem, choices, m_actingBoard, {}, orders, economicOut != nullptr);
                    hasPrepared = true;
                }
                if (!sharedPrep.ready())
                {
                    if (pi == 0)
                        return worstScore;
                    continue;
                }
                eval = finishReplyPassPlan(sharedPrep, m_problem, m_actingBoard, true);
            }
            if (!eval.valued())
                return worstScore;

            if (pi == 0 && economicOut != nullptr)
                *economicOut = eval;

            bool dupOutcome = false;
            if (pi > 0)
            {
                for (const auto & prev : seenOutcomes)
                {
                    if (sameEvalOutcome(prev, eval))
                    {
                        dupOutcome = true;
                        break;
                    }
                }
            }
            if (dupOutcome)
                continue;
            seenOutcomes.push_back(eval);
            populateEvalSnapshot(eval);

            const VacateRetaliationResult vacRes = EvalCoreHelper::evaluateVacate(*this, eval, {});
            EvaluationProfile::Timer profile(m_evaluationProfile.get(), EvaluationProfile::Phase::F1);
            const F1RetaliationResult f1Res = computeF1RetaliationValue(eval, vacRes.kills, vacRes.strikes, false);
            profile.finish();

            // Evaluate Execute outcome under unified single-owner ledger.
            UnifiedTeamScore polScore = EvalCoreHelper::evaluateOutcome(
                *this, eval, vacRes.kills, vacRes, f1Res, {}, abandonedCapPts, 0);

            // P0-4: if any enemy E0 shooter is deterred, re-evaluate full deterred counterfactual preserving HQ safety & all caches.
            if (polScore.valid && !f1Res.deterredShooters.empty())
            {
                const VacateRetaliationResult detVac = EvalCoreHelper::evaluateVacate(*this, eval, f1Res.deterredShooters);
                const UnifiedTeamScore detScore = EvalCoreHelper::evaluateOutcome(
                    *this, eval, detVac.kills, detVac, f1Res, f1Res.deterredShooters, abandonedCapPts, 0);
                if (m_workerNeedsMainThread)
                    return worstScore;
                if (!detScore.valid || polScore.strictlyBetterThan(detScore))
                    polScore = detScore;
            }
            if (polScore.valid && !f1Res.deterredCapShooters.empty() &&
                f1Res.deterredCapShooters.size() < f1Res.deterredShooters.size())
            {
                const VacateRetaliationResult detCapVac = EvalCoreHelper::evaluateVacate(*this, eval, f1Res.deterredCapShooters);
                const UnifiedTeamScore detCapScore = EvalCoreHelper::evaluateOutcome(
                    *this, eval, detCapVac.kills, detCapVac, f1Res, f1Res.deterredCapShooters, abandonedCapPts, 0);
                if (m_workerNeedsMainThread)
                    return worstScore;
                if (!detCapScore.valid || polScore.strictlyBetterThan(detCapScore))
                    polScore = detCapScore;
            }
            if (!polScore.valid || m_workerNeedsMainThread)
                return worstScore;

            polScore.bindingPolicy = pol;
            polScore.bindingTargetUnit = tgt;
            if (pi == 0)
            {
                hasEconGeoSnapshot = true;
                hasEconomic = true;
                bestPolicyWorst = polScore;
                m_lastEconConcededMask.clear();
                if (m_fast && m_fast->overmatch.friendlyConcededMask.size() == m_unitCount)
                    m_lastEconConcededMask = m_fast->overmatch.friendlyConcededMask;
            }
            else if (!bestPolicyWorst.valid || bestPolicyWorst.strictlyBetterThan(polScore))
            {
                bestPolicyWorst = polScore;
            }

            if (policyTraceOut != nullptr)
            {
                policyTraceOut->push_back({
                    pol, tgt, std::max<std::int64_t>(0, workBefore - m_work), polScore,
                });
            }
            if (pruneFloor != nullptr && pruneFloor->valid)
            {
                const auto pointPrefix = std::tuple{
                    std::get<0>(polScore.worstHqRank), polScore.worstEconomicValue, -polScore.abandonedCapturePoints};
                const auto floorPrefix = std::tuple{
                    std::get<0>(pruneFloor->worstHqRank), pruneFloor->worstEconomicValue, -pruneFloor->abandonedCapturePoints};
                if (pointPrefix < floorPrefix ||
                    (pointPrefix == floorPrefix &&
                     resolveGeoProgress(choices, hasEconGeoSnapshot, hasComputedGeo, cachedGeo, hasGeoOut, geoOut) <=
                         pruneFloor->geodesicProgress))
                {
                    ++m_pruned;
                    return worstScore;
                }
            }
        }
        if (hasEconomic)
            bestPolicyWorst.geodesicProgress = resolveGeoProgress(
                choices, hasEconGeoSnapshot, hasComputedGeo, cachedGeo, hasGeoOut, geoOut);
        return hasEconomic ? bestPolicyWorst : worstScore;
    }

    std::int64_t UnifiedTeamEvaluator::resolveGeoProgress(
        std::span<const int> choices, bool hasEconGeoSnapshot,
        bool & hasComputedGeo, std::int64_t & cachedGeo,
        bool * hasGeoOut, std::int64_t * geoOut) const
    {
        if (!hasComputedGeo)
        {
            const auto * prevConceded = m_activeGeoConcededOverride;
            const auto * prevTrWin = m_activeGeoTrWinOverride;
            if (hasEconGeoSnapshot)
            {
                m_activeGeoConcededOverride = &m_lastEconConcededMask;
                m_activeGeoTrWinOverride = &m_lastEconTrWinEntries;
            }
            cachedGeo = computeGeodesicProgress(choices);
            m_activeGeoConcededOverride = prevConceded;
            m_activeGeoTrWinOverride = prevTrWin;
            hasComputedGeo = true;
            if (hasGeoOut != nullptr)
                *hasGeoOut = true;
            if (geoOut != nullptr)
                *geoOut = cachedGeo;
        }
        return cachedGeo;
    }

    std::int64_t UnifiedTeamEvaluator::remainingWork() const
    {
        return m_work;
    }

    int UnifiedTeamEvaluator::evalCount() const
    {
        return m_evals;
    }

    int UnifiedTeamEvaluator::prunedCount() const
    {
        return m_pruned;
    }

    MilliFunds UnifiedTeamEvaluator::testVacateRetaliationLoss(const ReplyPassEvaluation & eval) const
    {
        return computeVacateRetaliationLoss(eval).totalLoss;
    }

    F1RetaliationResult UnifiedTeamEvaluator::testF1RetaliationResult(const ReplyPassEvaluation & eval) const
    {
        const VacateRetaliationResult vac = computeVacateRetaliationLoss(eval);
        return computeF1RetaliationValue(eval, vac.kills, vac.strikes, false);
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

    std::size_t UnifiedTeamEvaluator::testUnownedPropertyCount() const
    {
        return m_static ? m_static->unownedProperties.size() : 0;
    }

    std::size_t UnifiedTeamEvaluator::testEnemyFactoryCount() const
    {
        return m_static ? m_static->enemyFactories.size() : 0;
    }

    std::size_t UnifiedTeamEvaluator::testOwnCapturableCount() const
    {
        return m_static ? m_static->ownCapturableProperties.size() : 0;
    }

    std::pair<bool, MilliFunds> UnifiedTeamEvaluator::testOwnPropertyCaptureRisk(const ReplyPassEvaluation & eval) const
    {
        const PostReplyBoardState state = buildPostReplyBoardState(eval);
        return computeEnemyStrategicPropertyRisk(eval, state, {});
    }

    std::int64_t UnifiedTeamEvaluator::testComputeGeodesicProgress(std::span<const int> choices) const
    {
        return computeGeodesicProgress(choices);
    }

    MilliFunds UnifiedTeamEvaluator::breakableTerrainStake(int targetId) const
    {
        if (m_static && !m_static->breakableProfilesFriendly.empty())
        {
            const auto it = std::lower_bound(
                m_static->breakableProfilesFriendly.begin(), m_static->breakableProfilesFriendly.end(),
                targetId, [](const BreakableProfile & p, int id) { return p.targetId < id; });
            if (it != m_static->breakableProfilesFriendly.end() && it->targetId == targetId &&
                !it->surplusByBreachDelay.empty())
            {
                return it->surplusByBreachDelay.front();
            }
        }
        return 0;
    }

    std::int32_t UnifiedTeamEvaluator::breakableTerrainHpSteps(int targetId) const
    {
        const TilePoint t = decodeTerrainTargetTile(targetId);
        for (const auto & bt : m_local.breakableTerrains)
        {
            if (bt.tile == t)
                return bt.hpSteps;
        }
        return 0;
    }

    bool UnifiedTeamEvaluator::testCaptureTileCovered(
        const CaptureCoverActor & fc, const CaptureCoverActor & d, TilePoint tile) const
    {
        return isCaptureTileCovered(fc, d, tile);
    }

    std::vector<std::uint8_t> UnifiedTeamEvaluator::testBlockedStockNodes(const ReplyPassEvaluation & eval) const
    {
        return computeBlockedStockNodes(eval);
    }

    std::optional<MilliFunds> UnifiedTeamEvaluator::testUnifiedRealizedMaterial(const ReplyPassEvaluation & eval) const
    {
        return computeUnifiedRealizedMaterial(eval);
    }

    MilliFunds UnifiedTeamEvaluator::testF1RetaliationValue(const ReplyPassEvaluation & eval) const
    {
        const VacateRetaliationResult vac = computeVacateRetaliationLoss(eval);
        return computeF1RetaliationValue(eval, vac.kills, vac.strikes, false).total;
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
        return std::max<MilliFunds>(0, computeSideStealthUncertainty(eval, buildPostReplyBoardState(eval, {}, {}), false));
    }

    MilliFunds UnifiedTeamEvaluator::testForwardBoardCoverageValue(const ReplyPassEvaluation & eval) const
    {
        return computeForwardBoardCoverageValue(eval);
    }

    bool UnifiedTeamEvaluator::testIsJammedInReachableBlindSpot(int ownKi, TilePoint ownPos, int minR) const
    {
        return isJammedInReachableBlindSpot(ownKi, ownPos, minR);
    }
} // namespace Coordinator
