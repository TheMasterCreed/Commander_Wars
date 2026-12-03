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

        std::uint64_t nowSteadyNs() noexcept
        {
            return static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
        }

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
        RelativeStockDetail::checkedAdd(sum, postReplyPropertyAndStrategicPhi);
        RelativeStockDetail::checkedAdd(sum, forwardCombatPhi);
        RelativeStockDetail::checkedAdd(sum, productionOpenSitePhi);
        RelativeStockDetail::checkedAdd(sum, repairAndFuelPhi);
        RelativeStockDetail::checkedAdd(sum, transportMarginalPhi);
        RelativeStockDetail::checkedAdd(sum, breakableTerrainPhi);
        RelativeStockDetail::checkedAdd(sum, stealthUncertaintyPhi);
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
                    RelativeStockDetail::checkedAdd(cap.enemyLiveCombatCap, c);
                else
                    RelativeStockDetail::checkedAdd(cap.ownLiveCombatCap, c);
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
                    RelativeStockDetail::checkedAdd(cap.enemyPerTurnProd, inc);
                }
                else if (rel == Relation::Own || rel == Relation::Allied)
                {
                    ++cap.ownSiteCap;
                    RelativeStockDetail::checkedAdd(cap.ownPerTurnProd, inc);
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

            const int source = 0;
            const int leftBase = 1;
            const int rightBase = leftBase + static_cast<int>(leftCount);
            const int sink = rightBase + static_cast<int>(rightCount);
            const int nodeCount = sink + 1;

            scratch.head.assign(static_cast<std::size_t>(nodeCount), -1);
            scratch.edges.clear();
            scratch.tracked.clear();
            scratch.sinkEdgeIdx.assign(rightCount, std::numeric_limits<std::size_t>::max());

            std::vector<std::vector<int>> adj(static_cast<std::size_t>(nodeCount));
            const auto pushArc = [&](int u, int v, std::int64_t cap, std::int64_t cost) -> std::size_t {
                const int fwd = static_cast<int>(scratch.edges.size());
                const int rev = fwd + 1;
                scratch.edges.push_back({v, rev, cap, cost});
                scratch.edges.push_back({u, fwd, 0, -cost});
                adj[static_cast<std::size_t>(u)].push_back(fwd);
                adj[static_cast<std::size_t>(v)].push_back(rev);
                return static_cast<std::size_t>(fwd);
            };

            for (std::size_t li = 0; li < leftCount; ++li)
                pushArc(source, leftBase + static_cast<int>(li), BIPARTITE_FLOW_SCALE, 0);
            for (const auto & a : arcs)
            {
                if (a.left >= leftCount || a.right >= rightCount || a.cap <= 0 || a.unitProfitFull <= 0)
                    continue;
                const std::size_t eIdx = pushArc(
                    leftBase + static_cast<int>(a.left), rightBase + static_cast<int>(a.right), a.cap, -a.unitProfitFull);
                scratch.tracked.push_back({eIdx, a.left, a.right, a.cap, a.unitProfitFull});
            }
            for (std::size_t ri = 0; ri < rightCount; ++ri)
            {
                scratch.sinkEdgeIdx[ri] = pushArc(
                    rightBase + static_cast<int>(ri), sink, BIPARTITE_FLOW_SCALE, 0);
            }

            scratch.pot.assign(static_cast<std::size_t>(nodeCount), 0);
            scratch.dist.assign(static_cast<std::size_t>(nodeCount), BIPARTITE_FLOW_INF);
            scratch.parentNode.assign(static_cast<std::size_t>(nodeCount), -1);
            scratch.parentEdge.assign(static_cast<std::size_t>(nodeCount), -1);
            scratch.visited.assign(static_cast<std::size_t>(nodeCount), 0);

            // Single SPFA pass initializes Johnson potentials cleanly for negative-cost forward edges in the DAG.
            std::vector<int> spfaQ;
            spfaQ.reserve(static_cast<std::size_t>(nodeCount) * 2);
            std::vector<std::uint8_t> inQ(static_cast<std::size_t>(nodeCount), 0);
            scratch.pot.assign(static_cast<std::size_t>(nodeCount), BIPARTITE_FLOW_INF);
            scratch.pot[static_cast<std::size_t>(source)] = 0;
            spfaQ.push_back(source);
            inQ[static_cast<std::size_t>(source)] = 1;
            for (std::size_t qh = 0; qh < spfaQ.size(); ++qh)
            {
                const int u = spfaQ[qh];
                inQ[static_cast<std::size_t>(u)] = 0;
                const std::int64_t pu = scratch.pot[static_cast<std::size_t>(u)];
                for (const int ei : adj[static_cast<std::size_t>(u)])
                {
                    const auto & e = scratch.edges[static_cast<std::size_t>(ei)];
                    if (e.cap > 0 && pu + e.cost < scratch.pot[static_cast<std::size_t>(e.to)])
                    {
                        scratch.pot[static_cast<std::size_t>(e.to)] = pu + e.cost;
                        if (inQ[static_cast<std::size_t>(e.to)] == 0)
                        {
                            inQ[static_cast<std::size_t>(e.to)] = 1;
                            spfaQ.push_back(e.to);
                        }
                    }
                }
            }
            for (std::int64_t & p : scratch.pot)
            {
                if (p >= BIPARTITE_FLOW_INF)
                    p = 0;
            }

            MilliFunds totalProfit = 0;
            for (;;)
            {
                std::fill(scratch.dist.begin(), scratch.dist.end(), BIPARTITE_FLOW_INF);
                std::fill(scratch.parentNode.begin(), scratch.parentNode.end(), -1);
                std::fill(scratch.parentEdge.begin(), scratch.parentEdge.end(), -1);
                std::fill(scratch.visited.begin(), scratch.visited.end(), 0);
                scratch.dist[static_cast<std::size_t>(source)] = 0;

                for (;;)
                {
                    int bestU = -1;
                    std::int64_t bestD = BIPARTITE_FLOW_INF;
                    for (int u = 0; u < nodeCount; ++u)
                    {
                        if (scratch.visited[static_cast<std::size_t>(u)] == 0 &&
                            scratch.dist[static_cast<std::size_t>(u)] < bestD)
                        {
                            bestD = scratch.dist[static_cast<std::size_t>(u)];
                            bestU = u;
                        }
                    }
                    if (bestU < 0)
                        break;
                    scratch.visited[static_cast<std::size_t>(bestU)] = 1;
                    const std::int64_t pU = scratch.pot[static_cast<std::size_t>(bestU)];
                    for (const int ei : adj[static_cast<std::size_t>(bestU)])
                    {
                        const auto & e = scratch.edges[static_cast<std::size_t>(ei)];
                        if (e.cap <= 0 || scratch.visited[static_cast<std::size_t>(e.to)] != 0)
                            continue;
                        const std::int64_t rc = bestD + e.cost + pU - scratch.pot[static_cast<std::size_t>(e.to)];
                        if (rc < scratch.dist[static_cast<std::size_t>(e.to)])
                        {
                            scratch.dist[static_cast<std::size_t>(e.to)] = rc;
                            scratch.parentNode[static_cast<std::size_t>(e.to)] = bestU;
                            scratch.parentEdge[static_cast<std::size_t>(e.to)] = ei;
                        }
                    }
                }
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
                RelativeStockDetail::checkedAdd(totalProfit, contrib);
                RelativeStockDetail::checkedAdd(scratch.leftProfit[tr.left], contrib);
                RelativeStockDetail::checkedAdd(scratch.rightProfit[tr.right], contrib);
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
                    RelativeStockDetail::checkedAdd(ownerPropIncome, std::max<MilliFunds>(0, toMilliFunds(p.rawIncomePerTurn)));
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
                RelativeStockDetail::checkedAdd(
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
            RelativeStockDetail::checkedSubtract(total, vacate.totalLoss);
            if (deterredShooters.empty())
            {
                RelativeStockDetail::checkedAdd(total, f1Res.minimaxTotal);
                return total;
            }
            MilliFunds detE0SumAll = 0;
            for (const auto & [e, cap] : f1Res.deterredE0RealizedByShooter)
                RelativeStockDetail::checkedAdd(detE0SumAll, cap);
            RelativeStockDetail::checkedAdd(total, std::max<MilliFunds>(0, f1Res.minimaxTotal - detE0SumAll));
            for (const int e : deterredShooters)
            {
                if (const auto it = f1Res.deterredE0RealizedByShooter.find(e);
                    it != f1Res.deterredE0RealizedByShooter.end())
                    RelativeStockDetail::checkedAdd(total, it->second);
            }
            for (const auto & [e, f1Net] : f1Res.deterredF1NetByShooter)
            {
                if (std::ranges::find(deterredShooters, e) == deterredShooters.end())
                    RelativeStockDetail::checkedAdd(total, f1Net);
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
                                RelativeStockDetail::checkedAdd(net, loss);
                            else
                                RelativeStockDetail::checkedSubtract(net, loss);
                        }
                        best = std::max(best, net);
                    }
                }
            }
            return best;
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
            UnifiedTeamScore score;
            score.valid = true;

            const auto realizedOpt = realizedUnderDeterrence(self, eval, vacate, f1Res, deterredShooters);
            if (!realizedOpt.has_value())
            {
                score.valid = false;
                return score;
            }
            const auto state = self.buildPostReplyBoardState(eval, vacateKills, deterredShooters);
            const F1RetaliationResult * fwdF1 = deterredShooters.empty() ? &f1Res : nullptr;
            // Compute forward combat first so m_fast->overmatch reflects the current outcome for stock/risk/transport.
            const MilliFunds fwdCov = self.computeSideForwardCombat(eval, state, fwdF1, vacateKills, false, false);

            MilliFunds enemyDenialTelemetry = 0;
            const auto [hqSafe, enemyStratRisk] = self.computeEnemyStrategicPropertyRisk(
                eval, state, vacateKills, &enemyDenialTelemetry);
            bool engineHqSafe = hqSafe;
            std::optional<std::tuple<TerminalClass, int, int, MilliFunds>> hqRank;
            if (deterredShooters.empty() && self.m_hqRankFn)
            {
                hqRank = self.m_hqRankFn(eval);
                if (hqRank.has_value())
                    engineHqSafe = std::get<0>(*hqRank) != TerminalClass::ForcedLoss;
            }
            const TerminalClass finalTerm = (hqSafe && engineHqSafe) ? TerminalClass::Unresolved : TerminalClass::ForcedLoss;
            if (hqRank.has_value())
            {
                score.worstHqRank = *hqRank;
                std::get<0>(score.worstHqRank) = finalTerm;
            }
            else
            {
                score.worstHqRank = {finalTerm, 0, 0, 0};
            }

            const MilliFunds postStock = self.cachedPostReplyStock(eval, vacateKills, deterredShooters);
            const MilliFunds openSites = self.computeSideOpenSiteValue(eval, state, false) -
                self.computeSideOpenSiteValue(eval, state, true);
            const MilliFunds repFuel = self.computeSideRepairAndFuelValue(eval, state, false) -
                self.computeSideRepairAndFuelValue(eval, state, true);
            const MilliFunds transportVal = self.computeTransportContinuationValue(eval, vacateKills, deterredShooters);
            const MilliFunds breakableVal = self.computeBreakableTerrainValue(eval);
            const MilliFunds stealthVal = self.computeSideStealthUncertainty(eval, state, false) -
                self.computeSideStealthUncertainty(eval, state, true);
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
        const std::uint64_t ctorStartNs = nowSteadyNs();
        m_profilePath = qEnvironmentVariable("COW_UNIFIED_EVAL_PROFILE");
        m_profileEnabled = !m_profilePath.isEmpty();

        m_bfsDist.assign(m_cellCount, -1);
        m_bfsGen.assign(m_cellCount, 0);
        m_occFriendlyGen.assign(m_cellCount, 0);
        m_occFriendlyKi.assign(m_cellCount, NO_UNIT);
        m_occEnemyGen.assign(m_cellCount, 0);
        m_occEnemyKi.assign(m_cellCount, NO_UNIT);
        initSharedPathCache();
        ensureFastCache();

        auto mutableStatic = std::make_shared<StaticCache>();
        initStaticCache(*mutableStatic);
        m_static = std::move(mutableStatic);
        prewarmCombatTables();
        prewarmSharedPathTables();

        m_profCtorNs = static_cast<std::int64_t>(nowSteadyNs() - ctorStartNs);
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
        m_workerOwnedLocal->workLeft = &m_workerOwnedWork;
        m_workerOwnedBoard->combat = m_workerOwnedLocal;
        m_bfsDist.assign(m_cellCount, -1);
        m_bfsGen.assign(m_cellCount, 0);
        m_occFriendlyGen.assign(m_cellCount, 0);
        m_occFriendlyKi.assign(m_cellCount, NO_UNIT);
        m_occEnemyGen.assign(m_cellCount, 0);
        m_occEnemyKi.assign(m_cellCount, NO_UNIT);
        if (master.m_hqRankWorkerFactory)
            m_hqRankFn = master.m_hqRankWorkerFactory(&m_workerOwnedWork);
        ensureFastCache();
    }

    UnifiedTeamEvaluator::~UnifiedTeamEvaluator()
    {
        if (m_isWorkerClone || !m_profileEnabled || m_evals <= 0)
            return;
        QFile file(m_profilePath);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text))
        {
            qWarning("Failed to open unified evaluator profile file %s: %s",
                     qPrintable(m_profilePath), qPrintable(file.errorString()));
            return;
        }
        QTextStream out(&file);
        const auto toMs = [](std::int64_t ns) { return static_cast<double>(ns) / NS_PER_MS; };
        out << "evals=" << m_evals << " pruned=" << m_pruned
            << " ctor_ms=" << toMs(m_profCtorNs)
            << " reply_ms=" << toMs(m_profReplyNs)
            << " realized_ms=" << toMs(m_profRealizedNs)
            << " vacate_ms=" << toMs(m_profVacateNs)
            << " f1_ms=" << toMs(m_profF1Ns)
            << " stock_ms=" << toMs(m_profStockNs)
            << " fwd_ms=" << toMs(m_profFwdCovNs)
            << " factory_ms=" << toMs(m_profFactoryNs)
            << " repair_ms=" << toMs(m_profRepairBrkNs)
            << " transport_ms=" << toMs(m_profTransportNs) << "\n";
        file.flush();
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
            const bool isFromProd = (m_productionModel != nullptr && m_productionModel->valid() && prop.canProduce);
            if (prop.objective == ObjectiveKind::Headquarters || isSilo || prop.canProduce)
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
                esp.isFromProductionModel = isFromProd;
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

    void UnifiedTeamEvaluator::prewarmCombatTables()
    {
        if (m_combatTablesPrewarmed || !m_static)
            return;
        auto tables = std::make_shared<PrewarmedCombatTables>();
        tables->cellCount = m_cellCount;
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
        // Prewarm m_local.envWeapon BEFORE worker fork so workers never touch main-thread Qt objects.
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
        if (m_fast)
        {
            tables->gridMinStepCost = m_fast->gridMinStepCost;
            tables->gridMaxFiniteCost = m_fast->gridMaxFiniteCost;
        }
        // Prewarm ALL ring and step turn profiles without artificial PREWARM_MAX_WEAPON_RANGE cap.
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
        m_combatTablesPrewarmed = true;
    }

    void UnifiedTeamEvaluator::bindWorkerCallbacks(bool allowMainThreadCallbacks)
    {
        m_allowMainThreadCallbacks = allowMainThreadCallbacks;
    }

    bool UnifiedTeamEvaluator::supportsParallelEval() const
    {
        return m_static != nullptr && m_combatTablesPrewarmed;
    }

    UnifiedTeamEvaluator::WorkerEvalScratch::WorkerEvalScratch() = default;
    UnifiedTeamEvaluator::WorkerEvalScratch::~WorkerEvalScratch() = default;
    UnifiedTeamEvaluator::WorkerEvalScratch::WorkerEvalScratch(WorkerEvalScratch &&) noexcept = default;
    UnifiedTeamEvaluator::WorkerEvalScratch & UnifiedTeamEvaluator::WorkerEvalScratch::operator=(WorkerEvalScratch &&) noexcept = default;

    UnifiedTeamEvaluator::WorkerEvalScratch UnifiedTeamEvaluator::createWorkerScratch() const
    {
        WorkerEvalScratch s;
        s.owner = this;
        s.worker = std::unique_ptr<UnifiedTeamEvaluator>(new UnifiedTeamEvaluator(*this, WorkerCloneTag{}));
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
        const auto tuned = m_stockContext.tune(eval.afterReply, UNIFIED_STOCK_TUNE_ROUNDS);
        m_stockTuned = true;
        ++m_stockBaselineVersion;
        if (tuned.status == ReplyStockStatus::Valid && tuned.floor.status == ReplyStockStatus::Valid)
        {
            m_baselineFloor = tuned.floor;
            if (m_fast && m_fast->stockMemo)
                clearStockMemoState(m_fast->stockMemo.get());
        }
    }

    std::vector<TilePoint> UnifiedTeamEvaluator::liveEnemyPositionsFor(int ki, std::span<const int> choices) const
    {
        if (!m_static)
            return {};
        const auto killed = killedEnemiesInChoices(choices);
        std::vector<TilePoint> out;
        out.reserve(m_static->enemyUnits.size());
        const auto & src = enemyPositionsFor(ki);
        (void)src;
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
        if (!m_static)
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

            const std::uint64_t tReply0 = nowSteadyNs();
            ReplyPassEvaluation eval;
            {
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
            m_profReplyNs += static_cast<std::int64_t>(nowSteadyNs() - tReply0);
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

            const std::uint64_t tVac0 = nowSteadyNs();
            const VacateRetaliationResult vacRes = computeVacateRetaliationLoss(eval, {}, false);
            m_profVacateNs += static_cast<std::int64_t>(nowSteadyNs() - tVac0);

            const std::uint64_t tF10 = nowSteadyNs();
            const F1RetaliationResult f1Res = computeF1RetaliationValue(eval, vacRes.kills, vacRes.strikes, false);
            m_profF1Ns += static_cast<std::int64_t>(nowSteadyNs() - tF10);

            // Evaluate Execute outcome under unified single-owner ledger.
            UnifiedTeamScore polScore = EvalCoreHelper::evaluateOutcome(
                *this, eval, vacRes.kills, vacRes, f1Res, {}, abandonedCapPts, 0);

            // P0-4: if any enemy E0 shooter is deterred, re-evaluate full deterred counterfactual preserving HQ safety & all caches.
            if (polScore.valid && !f1Res.deterredShooters.empty())
            {
                const VacateRetaliationResult detVac = computeVacateRetaliationLoss(eval, f1Res.deterredShooters, false);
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
                const VacateRetaliationResult detCapVac = computeVacateRetaliationLoss(eval, f1Res.deterredCapShooters, false);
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
