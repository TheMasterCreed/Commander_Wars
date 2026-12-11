#include "ai/coordinator/unifiedteamvalue.h"
#include "ai/coordinator/bundlebuilder.h"
#include "ai/coordinator/coordinatorcommon.h"
#include "ai/coordinator/unifiedspecialactions.h"
#include <QFile>
#include <QLoggingCategory>
#include <QTextStream>
#include <algorithm>
#include <bit>
#include <map>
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
        constexpr double NS_PER_MS = 1'000'000.0;
        constexpr std::size_t DEFAULT_ARENA_WORK_DECREMENT = 1;
        constexpr std::size_t MIN_POLICIES_RESERVED = 12;
        constexpr std::int64_t OPEN_SITE_UB_PROBE_WORK = 10'000'000;

        struct F1ScratchLease
        {
            explicit F1ScratchLease(F1RetaliationResult * slot) : reusable(slot)
            {
                if (reusable) result = std::move(*reusable);
            }
            ~F1ScratchLease()
            {
                if (reusable) *reusable = std::move(result);
            }
            F1ScratchLease(const F1ScratchLease &) = delete;
            F1ScratchLease & operator=(const F1ScratchLease &) = delete;
            F1RetaliationResult * reusable;
            F1RetaliationResult result;
        };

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

    std::tuple<TerminalClass, int, MilliFunds, std::int32_t> UnifiedTeamScore::primaryRankingKey() const
    {
        const TerminalClass tc = std::get<0>(worstHqRank);
        const int pace = tc == TerminalClass::Unresolved ? 0 : std::get<1>(worstHqRank);
        return {tc, pace, worstEconomicValue, -abandonedCapturePoints};
    }

    std::tuple<TerminalClass, int, MilliFunds, std::int32_t, std::int64_t> UnifiedTeamScore::rankingKey() const
    {
        const TerminalClass tc = std::get<0>(worstHqRank);
        const int pace = tc == TerminalClass::Unresolved ? 0 : std::get<1>(worstHqRank);
        return {tc, pace, worstEconomicValue, -abandonedCapturePoints, geodesicProgress};
    }

    bool UnifiedTeamScore::strictlyBetterThan(const UnifiedTeamScore & other) const
    {
        if (!other.valid)
            return valid;
        if (!valid)
            return false;
        if (const auto order = primaryRankingKey() <=> other.primaryRankingKey(); order != 0)
            return order > 0;
        if (geodesicProgress == UnknownGeodesicProgress || other.geodesicProgress == UnknownGeodesicProgress)
            return false;
        if (geodesicProgress != other.geodesicProgress)
            return geodesicProgress > other.geodesicProgress;
        return indirectScreenProgress != UnknownIndirectScreen &&
            other.indirectScreenProgress != UnknownIndirectScreen &&
            indirectScreenProgress > other.indirectScreenProgress;
    }

    bool UnifiedTeamScore::notBetterThan(const UnifiedTeamScore & floor) const
    {
        if (!valid || !floor.valid)
            return false;
        return !strictlyBetterThan(floor);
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

    namespace
    {
        void collectExposedUnitsInto(
            const MasterAssignmentProblem & problem,
            const CombatTerrain & local,
            std::span<const int> choices,
            std::vector<std::pair<MilliFunds, int>> & ranked,
            std::vector<int> & out)
        {
            ranked.clear();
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
            out.clear();
            out.reserve(ranked.size());
            for (const auto & [s, unitId] : ranked)
            {
                (void)s;
                out.push_back(unitId);
            }
        }
    } // namespace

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
        std::vector<int> out;
        collectExposedUnitsInto(problem, local, choices, ranked, out);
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
        void ArcRows::prepare(std::size_t rows, std::span<const BipartiteFlowArc> arcs, bool left)
        {
            offsets.assign(rows + 1, 0);
            for (const auto & arc : arcs)
            {
                const auto row = left ? arc.left : arc.right;
                if (row < rows) ++offsets[row + 1];
            }
            std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
            storage.resize(offsets.back());
            used.assign(rows, 0);
        }

        void DefenseBoard::build(const CombatTerrain & local, std::size_t units)
        {
            using RuleKey = std::tuple<std::int32_t, std::int32_t, bool, CaptureDamageFormula, std::uint64_t>;
            std::map<RuleKey, std::size_t> ruleIds;
            std::map<std::vector<std::size_t>, std::size_t> offsets;
            const auto cells = static_cast<std::size_t>(local.width) * local.height;
            std::vector<std::size_t> row(cells);
            std::vector<std::size_t> packed;
            rowOffsets.resize(units);
            minStars = units == 0 ? 0 : std::numeric_limits<int>::max();
            minBoundValid = units > 0;
            rules.clear();
            codes.clear();
            wideCodes.clear();
            for (std::size_t u = 0; u < units; ++u)
            {
                TerrainDefenseRule first{};
                for (int y = 0; y < local.height; ++y)
                {
                    pumpUiEventsIfDue();
                    for (int x = 0; x < local.width; ++x)
                    {
                        const auto rule = local.defense(static_cast<int>(u), {x, y});
                        const RuleKey key{rule.stars, rule.defensePerStar, rule.hpScaled, rule.formula, std::bit_cast<std::uint64_t>(rule.luck)};
                        const auto [it, inserted] = ruleIds.try_emplace(key, rules.size());
                        if (inserted)
                            rules.push_back(rule);
                        const auto cell = static_cast<std::size_t>(y) * local.width + x;
                        row[cell] = it->second;
                        minStars = std::min(minStars, rule.stars);
                        if (cell == 0)
                        {
                            first = rule;
                            minBoundValid &= rule.defensePerStar >= 0;
                        }
                        else
                            minBoundValid &= rule.defensePerStar == first.defensePerStar && rule.hpScaled == first.hpScaled &&
                                rule.formula == first.formula && rule.luck == first.luck;
                    }
                }
                const auto [it, inserted] = offsets.try_emplace(row, packed.size());
                if (inserted)
                    packed.insert(packed.end(), row.begin(), row.end());
                rowOffsets[u] = it->second;
            }
            if (rules.size() <= 256)
                codes.assign(packed.begin(), packed.end());
            else
                wideCodes = std::move(packed);
        }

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

            int takeBipartiteFrontierNode(BipartiteFlowScratch & scratch, std::int64_t minPossibleDist)
            {
                std::int64_t nearest = BIPARTITE_FLOW_INF;
                std::size_t next = scratch.dist.size();
                for (std::size_t word = 0; word < scratch.frontierWords.size(); ++word)
                {
                    auto active = scratch.frontierWords[word];
                    while (active != 0)
                    {
                        const auto node = word * FLOW_FRONTIER_WORD_BITS + static_cast<std::size_t>(std::countr_zero(active));
                        const auto d = scratch.dist[node];
                        if (d < nearest)
                        {
                            nearest = d;
                            next = node;
                            if (d == minPossibleDist)
                            {
                                scratch.frontierWords[word] &= ~(std::uint64_t{1} << (node % FLOW_FRONTIER_WORD_BITS));
                                return static_cast<int>(node);
                            }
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
                std::int64_t lastDist = 0;
                // Visit only discovered, unsettled nodes in their original tie order.
                for (int next = takeBipartiteFrontierNode(scratch, lastDist); next >= 0;
                     next = takeBipartiteFrontierNode(scratch, lastDist))
                {
                    const auto u = static_cast<std::size_t>(next);
                    const auto distance = scratch.dist[u];
                    lastDist = distance;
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

        std::optional<std::vector<std::size_t>> solveMaxWeightUnitAssignment(
            std::span<const MilliFunds> weights, std::size_t columnCount, std::int64_t & work)
        {
            if (weights.empty())
                return std::vector<std::size_t>{};
            if (columnCount == 0 || weights.size() % columnCount != 0)
                return std::nullopt;
            const std::size_t rowCount = weights.size() / columnCount;
            if (rowCount >= std::numeric_limits<std::size_t>::max() - columnCount)
                return std::nullopt;
            // An unmatched actor takes a zero-value dummy column. Real zero
            // entries are interchangeable with a dummy and are never returned.
            const std::size_t columns = columnCount + rowCount;
            const auto charge = [&](std::size_t visits) {
                if (work < 0 || visits > static_cast<std::uint64_t>(work))
                    return false;
                work -= static_cast<std::int64_t>(visits);
                return true;
            };
            const auto columnSlots = columns + 1;
            if (!charge(rowCount + 1) || !charge(columnSlots) || !charge(columnSlots) ||
                !charge(columnSlots) || !charge(columnSlots) || !charge(columnSlots))
                return std::nullopt;
            using Wide = __int128;
            constexpr Wide infinity = std::numeric_limits<Wide>::max();
            std::vector<Wide> rowPrice(rowCount + 1, 0), columnPrice(columnSlots, 0), distance(columnSlots, infinity);
            std::vector<std::size_t> rowAtColumn(columnSlots, 0), predecessor(columnSlots, 0);
            std::vector<std::uint8_t> settled(columnSlots, 0);
            // Rectangular shortest augmenting paths, without a separate
            // initialization or an artificial bound on the number of actors.
            for (std::size_t row = 1; row <= rowCount; ++row)
            {
                if (!charge(columnSlots) || !charge(columnSlots))
                    return std::nullopt;
                std::ranges::fill(distance, infinity);
                std::ranges::fill(settled, 0);
                rowAtColumn[0] = row;
                std::size_t column = 0;
                do
                {
                    if (!charge(columns) || !charge(columnSlots))
                        return std::nullopt;
                    settled[column] = 1;
                    const auto activeRow = rowAtColumn[column];
                    Wide step = infinity;
                    std::size_t next = 0;
                    for (std::size_t target = 1; target <= columns; ++target)
                    {
                        if (settled[target])
                            continue;
                        const MilliFunds value = target <= columnCount
                            ? std::max<MilliFunds>(0, weights[(activeRow - 1) * columnCount + target - 1]) : 0;
                        const Wide reducedCost = -static_cast<Wide>(value) - rowPrice[activeRow] - columnPrice[target];
                        if (reducedCost < distance[target])
                        {
                            distance[target] = reducedCost;
                            predecessor[target] = column;
                        }
                        if (distance[target] < step || (distance[target] == step && rowAtColumn[target] == 0 &&
                                                       rowAtColumn[next] != 0))
                        {
                            step = distance[target];
                            next = target;
                        }
                    }
                    for (std::size_t target = 0; target <= columns; ++target)
                    {
                        if (settled[target])
                        {
                            rowPrice[rowAtColumn[target]] += step;
                            columnPrice[target] -= step;
                        }
                        else
                            distance[target] -= step;
                    }
                    column = next;
                } while (rowAtColumn[column] != 0);
                do
                {
                    if (!charge(1))
                        return std::nullopt;
                    const auto previous = predecessor[column];
                    rowAtColumn[column] = rowAtColumn[previous];
                    column = previous;
                } while (column != 0);
            }
            if (!charge(rowCount) || !charge(columnCount))
                return std::nullopt;
            std::vector<std::size_t> assignment(rowCount, columnCount);
            for (std::size_t column = 1; column <= columnCount; ++column)
            {
                const auto row = rowAtColumn[column];
                if (row != 0 && weights[(row - 1) * columnCount + column - 1] > 0)
                    assignment[row - 1] = column - 1;
            }
            return assignment;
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
                // Exclude the HQ tile itself: postReplyStock and ferry propValueAtTurn already price its own income.
                if (p.x == prop.x && p.y == prop.y)
                    continue;
                checkedAdd(ownerPropIncome, std::max<MilliFunds>(0, toMilliFunds(p.rawIncomePerTurn)));
            }
            if (ownerHqs != 1)
                return 0;
            const bool enemyOwner = (rel == Relation::Enemy);
            const auto & knownUnits = knowledge.units();
            MilliFunds unitCap = 0;
            for (std::size_t ki = 0; ki < units.size(); ++ki)
            {
                const auto & u = units[ki];
                if (!u.present || u.replacementCost <= 0)
                    continue;
                // Attribute elimination capital strictly to prop.ownerId so teammates are not double-counted in 3+P games.
                const bool sameOwner = (ki < knownUnits.size() && knownUnits[ki].ownerId != NO_OWNER)
                    ? (knownUnits[ki].ownerId == prop.ownerId)
                    : (u.enemy == enemyOwner);
                if (!sameOwner)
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
                std::pair{Phase::CombatCallbacks, "warm_callbacks"},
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
            // Both computeUnifiedRealizedMaterial and detVac/detF1 already exclude deterredShooters.
            std::optional<MilliFunds> realized = self.computeUnifiedRealizedMaterial(eval, deterredShooters);
            if (!realized.has_value())
                return std::nullopt;
            MilliFunds total = *realized;
            checkedSubtract(total, vacate.totalLoss);
            if (f1Res.deterredShooters.empty())
            {
                checkedAdd(total, f1Res.minimaxTotal);
                return total;
            }
            MilliFunds detAllSum = 0;
            for (const auto & [e, cap] : f1Res.deterredE0RealizedByShooter)
                checkedAdd(detAllSum, cap);
            for (const auto & [e, cap] : f1Res.deterredVacateRealizedByShooter)
                checkedAdd(detAllSum, cap);
            checkedAdd(total, std::max<MilliFunds>(0, f1Res.minimaxTotal - detAllSum));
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
            if (self.m_local.siloRules.damageSteps == 0)
                return 0;
            std::vector<SpecialActionUnit> units;
            units.reserve(self.m_local.units.size());
            for (std::size_t ki = 0; ki < self.m_local.units.size(); ++ki)
            {
                const auto & unit = self.m_local.units[ki];
                if (!unit.present || unit.tile == INVALID_TILE)
                    continue;
                const double hp = unit.realHp >= 0.0 ? unit.realHp : UNIFIED_HP_STEPS_DOUBLE;
                units.push_back({.tile = unit.tile, .replacementCost = unit.replacementCost,
                    .hpSteps = ceilHpSteps(hp), .isEnemy = unit.enemy != forEnemySide, .realHp = hp,
                    .loadedCargoCapital = ki < self.m_local.siloCargoCapital.size() ? self.m_local.siloCargoCapital[ki] : 0});
            }
            return evaluateBestSiloStrike(self.m_local.width, self.m_local.height, INVALID_TILE, INVALID_TILE, 0, 0,
                units, self.m_local.specialDestruction, self.m_local.siloRules.damageSteps, self.m_local.siloRules.blastRadius).netValue;
        }

        static bool targetUnitMatchesEconomicReply(
            const ResolvedPlanReply & resolved,
            int targetUnitId,
            const ReplyPassEvaluation * economicEval)
        {
            std::vector<std::pair<int, bool>> shooterCanPrioritize;
            for (std::size_t v = 0; v < resolved.targets.size() && v < resolved.entries.size(); ++v)
            {
                if (resolved.targets[v].target.unitId != targetUnitId)
                    continue;
                if (v < resolved.own.chain.outcomes.size() && resolved.own.chain.outcomes[v].hpSteps <= 0)
                    return true;
                const auto * facts = resolved.entries[v].pFacts;
                if (facts == nullptr || facts->tile == nullptr)
                    return true;
                for (const std::size_t slot : resolved.entries[v].shooterSlots)
                {
                    const auto & sh = facts->tile->shooters[slot];
                    if (const auto sit = resolved.startHp.find(sh.shooterIndex);
                        sit != resolved.startHp.end() && sit->second <= 0)
                    {
                        continue;
                    }
                    if (const auto cit = resolved.own.chain.chain.find(sh.shooterIndex);
                        cit != resolved.own.chain.chain.end() && cit->second.after <= 0)
                    {
                        continue;
                    }
                    const bool prioritizes =
                        !(sh.interruption != CaptureInterruption::None && sh.captureCost > 0);
                    bool updated = false;
                    for (auto & [sIdx, canPrio] : shooterCanPrioritize)
                    {
                        if (sIdx == sh.shooterIndex)
                        {
                            canPrio = prioritizes;
                            updated = true;
                            break;
                        }
                    }
                    if (!updated)
                        shooterCanPrioritize.emplace_back(sh.shooterIndex, prioritizes);
                }
                break;
            }
            std::size_t prioCount = 0;
            for (const auto & [sIdx, canPrio] : shooterCanPrioritize)
            {
                (void)sIdx;
                if (canPrio)
                    ++prioCount;
            }
            if (prioCount == 0)
                return true;
            if (economicEval == nullptr || economicEval->shots.empty())
                return false;
            std::size_t prefixLen = 0;
            for (; prefixLen < economicEval->shots.size(); ++prefixLen)
            {
                const auto & shot = economicEval->shots[prefixLen];
                if (shot.targetEngineUnitId != targetUnitId)
                    break;
                bool isPrioShooter = false;
                for (const auto & [sIdx, canPrio] : shooterCanPrioritize)
                {
                    if (sIdx == shot.shooterIndex)
                    {
                        isPrioShooter = canPrio;
                        break;
                    }
                }
                if (!isPrioShooter)
                    return false;
            }
            if (prefixLen == 0)
                return false;
            if (economicEval->shots[prefixLen - 1].hpStepsAfter <= 0)
                return true;
            for (const auto & [sIdx, canPrio] : shooterCanPrioritize)
            {
                if (!canPrio)
                    continue;
                bool firedInPrefix = false;
                for (std::size_t i = 0; i < prefixLen; ++i)
                {
                    if (economicEval->shots[i].shooterIndex == sIdx)
                    {
                        firedInPrefix = true;
                        break;
                    }
                }
                if (!firedInPrefix)
                    return false;
            }
            return true;
        }

        struct EconGateTrace
        {
            bool hasBounds{false};
            bool prunedAtGate{false};
            MilliFunds gate1bUpperBound{std::numeric_limits<MilliFunds>::max()};
            std::int64_t gate1bWorkDelta{0};
            std::int64_t gate1WorkDelta{0};
            std::int64_t gate2WorkDelta{0};
            std::int64_t gate2bWorkDelta{0};
            std::int64_t gate3aWorkDelta{0};
            MilliFunds gate1UpperBound{std::numeric_limits<MilliFunds>::max()};
            MilliFunds gate2UpperBound{std::numeric_limits<MilliFunds>::max()};
            MilliFunds gate2bUpperBound{std::numeric_limits<MilliFunds>::max()};
            MilliFunds gate3aUpperBound{std::numeric_limits<MilliFunds>::max()};
            MilliFunds gate3bUpperBound{std::numeric_limits<MilliFunds>::max()};
        };

        static MilliFunds singleForwardShotUpperBound(
            const UnifiedTeamEvaluator::StaticCache & st,
            std::size_t cellCount,
            double attMaxHp,
            int enemyKi,
            MilliFunds enemyCost,
            MilliFunds enemyCargo,
            double maxBaseDmg)
        {
            if (maxBaseDmg <= 0.0 || attMaxHp <= 0.0)
                return 0;
            const MilliFunds clampedCost = std::max<MilliFunds>(0, enemyCost);
            const MilliFunds clampedCargo = std::max<MilliFunds>(0, enemyCargo);
            MilliFunds eFullCap = clampedCost;
            if (clampedCargo > 0 && !checkedAdd(eFullCap, clampedCargo))
                return std::numeric_limits<MilliFunds>::max();
            if (eFullCap <= 0)
                return 0;
            if (st.flatDefenseValid && st.flatDefenseMinBoundValid && cellCount > 0 && enemyKi >= 0)
            {
                const auto eBase = static_cast<std::size_t>(enemyKi);
                if (eBase < st.flatDefenseTable.rowOffsets.size())
                {
                    TerrainDefenseRule minRule = st.flatDefenseTable.at(eBase, 0);
                    minRule.stars = st.minDefenseStars;
                    const std::int32_t defSteps = minRule.stars < 0 ? UNIT_HP_STEPS : 1;
                    const double hit = engineShotDamage(terrainReducedDamage(minRule, maxBaseDmg, attMaxHp, defSteps));
                    const double hpLoss = hit / FastBattleEstimate::HP_SCALE + (1.0 / ENGINE_HP_PRECISION);
                    MilliFunds tightUb = combatCapitalLoss(
                        clampedCost, UNIFIED_HP_STEPS_DOUBLE, std::max(0.0, UNIFIED_HP_STEPS_DOUBLE - hpLoss));
                    if (tightUb < clampedCost)
                        ++tightUb;
                    if (clampedCargo > 0 && !checkedAdd(tightUb, clampedCargo))
                        return eFullCap;
                    return std::min(eFullCap, tightUb);
                }
            }
            return eFullCap;
        }

        static bool accumulateUnitCounterUpperBound(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            int pKi,
            double pHp,
            MilliFunds & outUb)
        {
            if (pHp <= 0.0 || !self.unitHasNativeWeapon(pKi))
                return true;
            const bool ctrMelee = self.unitCanCounterAtDistance(pKi, 1);
            const bool ctrRange = self.unitCanCounterOnRangeAttacks(pKi);
            if (!ctrMelee && !ctrRange)
                return true;
            std::array<MilliFunds, ENTRY_DIRECTIONS.size()> topMelee{};
            for (std::size_t e = 0; e < self.m_local.units.size(); ++e)
            {
                const auto & ep = self.m_local.units[e];
                if (!ep.enemy || ep.replacementCost <= 0)
                    continue;
                double eHp = UNIFIED_HP_STEPS_DOUBLE;
                if (ep.present)
                {
                    if (state.aliveAfterReply[e] == 0)
                        continue;
                    eHp = state.hpAfterReply[e];
                }
                else if (ep.carrierKnowledgeIndex != KnownUnit::NO_CARRIER)
                {
                    eHp = ep.realHp > 0.0 ? ep.realHp : UNIFIED_HP_STEPS_DOUBLE;
                }
                else
                {
                    continue;
                }
                if (eHp <= 0.0)
                    continue;
                const int eKi = static_cast<int>(e);
                const auto [eMinR, eMaxR] = self.unitAttackRange(eKi);
                const MilliFunds attUb = self.singleAttackerCounterUpperBound(
                    *self.m_static, pKi, pHp, eKi, ep.replacementCost, eHp, eMinR, eMaxR, ctrMelee, ctrRange);
                if (attUb <= 0)
                    continue;
                if (eMaxR <= 1)
                {
                    auto minIt = std::ranges::min_element(topMelee);
                    if (attUb > *minIt)
                        *minIt = attUb;
                }
                else if (!checkedAdd(outUb, attUb))
                {
                    return false;
                }
            }
            for (const MilliFunds v : topMelee)
            {
                if (v > 0 && !checkedAdd(outUb, v))
                    return false;
            }
            return true;
        }

        static bool computeLiveFriendlyTransportUpperBound(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            bool preF1Stage,
            MilliFunds & outBound)
        {
            outBound = 0;
            if (!self.m_static || !self.m_static->hasFriendlyTransport)
                return true;
            bool anyAliveTr = false;
            MilliFunds ub = 0;
            for (const auto & info : self.m_static->friendlyTransports)
            {
                if (info.trKi < 0 || static_cast<std::size_t>(info.trKi) >= self.m_local.units.size())
                    continue;
                const std::size_t trU = static_cast<std::size_t>(info.trKi);
                const auto & trP = self.m_local.units[trU];
                if (trP.enemy || state.aliveAfterReply[trU] == 0 || state.isLoadBundled[trU] != 0 ||
                    state.posAfterReply[trU] == INVALID_TILE)
                {
                    continue;
                }
                anyAliveTr = true;
                if (self.unitHasNativeWeapon(info.trKi))
                {
                    MilliFunds singleDropCtr = 0;
                    if (!accumulateUnitCounterUpperBound(self, state, info.trKi, state.hpAfterReply[trU], singleDropCtr))
                        return false;
                    const MilliFunds horizonDrops = std::max<MilliFunds>(
                        1, self.m_static->ferryHorizon > 0 ? self.m_static->ferryHorizon : DEFAULT_ECONOMIC_RELEVANCE_HORIZON);
                    const MilliFunds maxDrops = static_cast<MilliFunds>(std::max(1, trP.loadingPlace)) * horizonDrops;
                    if (singleDropCtr > 0 &&
                        (singleDropCtr > std::numeric_limits<MilliFunds>::max() / maxDrops ||
                         !checkedAdd(ub, singleDropCtr * maxDrops)))
                    {
                        return false;
                    }
                }
            }
            if (!anyAliveTr)
                return true;
            if (self.m_static->staticFriendlyTransportPropUb > 0 &&
                !checkedAdd(ub, self.m_static->staticFriendlyTransportPropUb))
            {
                return false;
            }
            bool hasNestedTransport = false;
            std::vector<int> aliveCombatCargoKis;
            for (const int uKi : self.m_static->friendlyTransportCanBoardKis)
            {
                const std::size_t u = static_cast<std::size_t>(uKi);
                const auto & up = self.m_local.units[u];
                if (up.enemy)
                    continue;
                double uHp = 0.0;
                MilliFunds evacUb = 0;
                if (up.present)
                {
                    if (state.aliveAfterReply[u] == 0)
                        continue;
                    uHp = state.hpAfterReply[u];
                    if (uHp <= 0.0)
                        continue;
                    if (!up.carrying && up.replacementCost > 0)
                    {
                        const MilliFunds liveCap = combatCapitalLoss(up.replacementCost, uHp, 0.0);
                        if (preF1Stage || !self.m_fast || u >= self.m_fast->overmatch.friendlyOvermatchLoss.size())
                            evacUb = liveCap;
                        else
                            evacUb = std::min(liveCap, std::max<MilliFunds>(0, self.m_fast->overmatch.friendlyOvermatchLoss[u]));
                    }
                }
                else if (up.carrierKnowledgeIndex != KnownUnit::NO_CARRIER)
                {
                    uHp = up.realHp > 0.0 ? up.realHp : UNIFIED_HP_STEPS_DOUBLE;
                }
                else
                {
                    continue;
                }
                if (evacUb > 0 && !checkedAdd(ub, evacUb))
                    return false;
                if (!accumulateUnitCounterUpperBound(self, state, uKi, uHp, ub))
                    return false;
                if (up.transportCapacity)
                    hasNestedTransport = true;
                else if (!up.capper && self.unitHasNativeWeapon(uKi))
                    aliveCombatCargoKis.push_back(uKi);
            }
            if (hasNestedTransport || !aliveCombatCargoKis.empty())
            {
                for (std::size_t e = 0; e < self.m_local.units.size(); ++e)
                {
                    const auto & ep = self.m_local.units[e];
                    if (!ep.enemy || ep.replacementCost <= 0)
                        continue;
                    MilliFunds eCap = 0;
                    if (ep.present)
                    {
                        if (state.aliveAfterReply[e] == 0)
                            continue;
                        eCap = combatCapitalLoss(ep.replacementCost, state.hpAfterReply[e], 0.0);
                    }
                    else if (ep.carrierKnowledgeIndex != KnownUnit::NO_CARRIER)
                    {
                        eCap = ep.replacementCost;
                    }
                    else
                    {
                        continue;
                    }
                    if (eCap <= 0)
                        continue;
                    if (!hasNestedTransport)
                    {
                        bool anyCanDamage = false;
                        const int eKi = static_cast<int>(e);
                        for (const int cKi : aliveCombatCargoKis)
                        {
                            const auto [minR, maxR] = self.unitAttackRange(cKi);
                            for (int r = std::max(1, minR); r <= std::max(1, maxR); ++r)
                            {
                                if (self.maxWeaponBaseDamage(cKi, eKi, r) > 0.0)
                                {
                                    anyCanDamage = true;
                                    break;
                                }
                            }
                            if (anyCanDamage)
                                break;
                        }
                        if (!anyCanDamage)
                            continue;
                    }
                    if (!checkedAdd(ub, eCap))
                        return false;
                }
            }
            outBound = ub;
            return true;
        }

        static bool computeLiveRestUpperBound(
            const UnifiedTeamEvaluator & self,
            const ReplyPassEvaluation & eval,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            bool preF1Stage,
            MilliFunds & outBound)
        {
            if (!self.m_static || !self.m_static->econBoundsExact)
                return false;
            MilliFunds ub = self.m_static->staticStockUpperBound;
            MilliFunds trUb = 0;
            if (!computeLiveFriendlyTransportUpperBound(self, state, preF1Stage, trUb) || !checkedAdd(ub, trUb))
                return false;
            bool anySupportAction = false;
            for (const auto & actor : eval.actors)
            {
                const auto & member = self.m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                for (const auto & comp : cand.source.bundle.components)
                {
                    if (comp.kind == ComponentKind::Service)
                    {
                        if (comp.service.repairFundsCost > 0)
                            return false;
                        if (comp.service.serviceKind == ServiceActionKind::SupportAll ||
                            comp.service.serviceKind == ServiceActionKind::SupportSingle)
                        {
                            if (comp.service.serviceKind == ServiceActionKind::SupportSingle &&
                                comp.service.repairHealSteps > 0)
                            {
                                return false;
                            }
                            anySupportAction = true;
                        }
                    }
                }
            }
            for (std::size_t ki = 0; ki < self.m_local.units.size(); ++ki)
            {
                const auto & up = self.m_local.units[ki];
                if (!up.present)
                    continue;
                const MilliFunds cost = std::max<MilliFunds>(0, up.replacementCost);
                const MilliFunds cargo = std::max<MilliFunds>(0, up.loadedCargoCost);
                if (!up.enemy)
                {
                    if (state.aliveAfterReply[ki] == 0)
                        continue;
                    const bool damaged = preF1Stage || state.hpAfterReply[ki] < UNIFIED_HP_STEPS_DOUBLE;
                    const bool hasDailyBurn = up.maxFuel > 0 && up.dailyFuelCost.value_or(0) > 0;
                    if (damaged && (!checkedAdd(ub, cost) || !checkedAdd(ub, cost)))
                        return false;
                    if ((anySupportAction || hasDailyBurn) && !checkedAdd(ub, cost + cargo))
                        return false;
                }
                else
                {
                    double hpStartReal = UNIFIED_HP_STEPS_DOUBLE;
                    if (up.realHp >= 0.0)
                        hpStartReal = up.realHp;
                    else if (ki < self.m_knowledge.units().size())
                        hpStartReal = static_cast<double>(self.m_knowledge.units()[ki].hpRounded);
                    const bool preAlive = ki < state.preF1AliveAfterReply.size()
                        ? (state.preF1AliveAfterReply[ki] != 0)
                        : (state.aliveAfterReply[ki] != 0);
                    const double preHp = ki < state.preF1HpAfterReply.size()
                        ? state.preF1HpAfterReply[ki]
                        : state.hpAfterReply[ki];
                    const double clampedAfter = !preAlive ? 0.0 : std::max(0.0, preHp);
                    if (preF1Stage)
                    {
                        if (!checkedAdd(ub, cost))
                            return false;
                    }
                    else if (clampedAfter < hpStartReal)
                    {
                        const MilliFunds embBound = combatCapitalLoss(cost, hpStartReal, clampedAfter);
                        if (embBound > 0 && !checkedAdd(ub, embBound))
                            return false;
                    }
                    if (state.aliveAfterReply[ki] != 0 && up.maxFuel > 0)
                    {
                        if (up.dailyFuelCost.value_or(0) > 0)
                        {
                            const MilliFunds doomBound = combatCapitalLoss(cost, state.hpAfterReply[ki], 0.0) + cargo;
                            if (doomBound > 0 && !checkedAdd(ub, doomBound))
                                return false;
                        }
                        else
                        {
                            const int horizon = self.m_stockField.horizonTurns() > 0
                                ? self.m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
                            const int futureMove = std::max(1, std::max(up.movement, up.movementBeforeFuel));
                            const int effGrid = self.effectiveGridId(UnifiedTeamEvaluator::pawnTravelGrid(up));
                            const int minStep = effGrid >= 0 ? std::max(1, self.gridMinStepCost(effGrid)) : 1;
                            const std::int64_t fuelAfter = std::max<std::int64_t>(0, static_cast<std::int64_t>(up.fuel));
                            const int strandT = fuelAfter < minStep
                                ? 0
                                : static_cast<int>((fuelAfter + futureMove - 1) / futureMove);
                            if (strandT < horizon)
                            {
                                const MilliFunds strandUb =
                                    (combatCapitalLoss(cost, state.hpAfterReply[ki], 0.0) *
                                     static_cast<MilliFunds>(horizon - strandT)) / horizon;
                                if (strandUb > 0 && !checkedAdd(ub, strandUb))
                                    return false;
                            }
                        }
                    }
                }
            }
            outBound = ub;
            return true;
        }

        static bool computeLiveForwardUpperBound(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            const F1RetaliationResult & f1Res,
            MilliFunds & outBound)
        {
            MilliFunds enemySumUb = 0;
            bool anyAliveEnemy = false;
            const std::size_t unitCount = self.m_local.units.size();
            for (std::size_t ki = 0; ki < unitCount; ++ki)
            {
                const auto & up = self.m_local.units[ki];
                if (!up.enemy || state.aliveAfterReply[ki] == 0 || state.posAfterReply[ki] == INVALID_TILE)
                    continue;
                anyAliveEnemy = true;
                // Bound by full replacementCost + cargo because multi-attacker F1 on a repair pad can exceed pre-heal HP.
                const MilliFunds eCap = std::max<MilliFunds>(0, up.replacementCost) +
                    std::max<MilliFunds>(0, up.loadedCargoCost);
                if (eCap > 0 && !checkedAdd(enemySumUb, eCap))
                    return false;
            }
            if (!anyAliveEnemy || enemySumUb <= 0)
            {
                outBound = 0;
                return true;
            }
            const auto * st = self.m_static.get();
            if (st == nullptr || st->staticMaxShotCap.size() != unitCount * unitCount ||
                st->staticMaxBaseDmg.size() != unitCount * unitCount ||
                st->staticUnitMaxAmmo.size() != unitCount)
            {
                outBound = enemySumUb;
                return true;
            }
            MilliFunds shooterSumUb = 0;
            for (std::size_t u = 0; u < unitCount; ++u)
            {
                const auto & up = self.m_local.units[u];
                if (up.enemy || state.aliveAfterReply[u] == 0 || state.isLoadBundled[u] != 0 ||
                    state.posAfterReply[u] == INVALID_TILE || up.replacementCost <= 0)
                {
                    continue;
                }
                const int uKi = static_cast<int>(u);
                if (!self.unitHasNativeWeapon(uKi))
                    continue;
                double uMaxHp = state.hpAfterReply[u];
                if (const auto itHp = f1Res.friendlyAfterF1.find(uKi); itHp != f1Res.friendlyAfterF1.end())
                    uMaxHp = std::max(uMaxHp, itHp->second);
                if (uMaxHp <= 0.0)
                    continue;
                if (uMaxHp < UNIFIED_HP_STEPS_DOUBLE && self.m_local.repairStepsOnTerrain)
                {
                    bool canDawnRepair = self.m_local.repairStepsOnTerrain(uKi, state.posAfterReply[u]) > 0;
                    if (!canDawnRepair)
                    {
                        if (const auto itPos = f1Res.friendlyNextPos.find(uKi);
                            itPos != f1Res.friendlyNextPos.end() && itPos->second != INVALID_TILE)
                        {
                            canDawnRepair = self.m_local.repairStepsOnTerrain(uKi, itPos->second) > 0;
                        }
                    }
                    if (canDawnRepair)
                        uMaxHp = UNIFIED_HP_STEPS_DOUBLE;
                }
                const bool fullHp = uMaxHp >= UNIFIED_HP_STEPS_DOUBLE;
                const std::size_t rowOff = u * unitCount;
                MilliFunds bestShotUb = 0;
                for (std::size_t e = 0; e < unitCount; ++e)
                {
                    const auto & ep = self.m_local.units[e];
                    if (!ep.enemy || state.aliveAfterReply[e] == 0 || state.posAfterReply[e] == INVALID_TILE)
                        continue;
                    const MilliFunds shotUb = fullHp
                        ? st->staticMaxShotCap[rowOff + e]
                        : singleForwardShotUpperBound(
                              *st, self.m_cellCount, uMaxHp, static_cast<int>(e),
                              ep.replacementCost, ep.loadedCargoCost, st->staticMaxBaseDmg[rowOff + e]);
                    if (shotUb > bestShotUb)
                        bestShotUb = shotUb;
                }
                if (bestShotUb <= 0)
                    continue;
                const int shots = (st->staticUnitMaxAmmo[u] == 1) ? 1 : 2;
                for (int s = 0; s < shots; ++s)
                {
                    if (!checkedAdd(shooterSumUb, bestShotUb))
                        return false;
                }
                if (shooterSumUb >= enemySumUb)
                {
                    outBound = enemySumUb;
                    return true;
                }
            }
            outBound = std::min(enemySumUb, shooterSumUb);
            return true;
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
            std::int64_t geoProgress,
            const UnifiedTeamScore * pruneFloor,
            std::int64_t policyWorkStart,
            EconGateTrace * gateTraceOut)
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
            profile.next(Profile::Phase::Headquarters);
            UnifiedTeamEvaluator::PostReplyBoardState localState;
            const UnifiedTeamEvaluator::PostReplyBoardState * statePtr = nullptr;
            const bool hasHandoff = std::ranges::any_of(vacate.strikes, [](const auto &strike) {
                return !strike.vacates.empty();
            });
            if (self.m_fast != nullptr && !hasHandoff && vacateKills.empty() && deterredShooters.empty() &&
                self.m_fast->postReplyState.sourceEval == &eval)
            {
                statePtr = &self.m_fast->postReplyState;
            }
            else if (self.m_fast != nullptr)
            {
                self.buildPostReplyBoardStateInto(eval, vacateKills, deterredShooters, self.m_fast->evalStateScratch);
                self.applyVacateHandoffs(self.m_fast->evalStateScratch, vacate.strikes);
                statePtr = &self.m_fast->evalStateScratch;
            }
            else
            {
                self.buildPostReplyBoardStateInto(eval, vacateKills, deterredShooters, localState);
                self.applyVacateHandoffs(localState, vacate.strikes);
                statePtr = &localState;
            }
            const auto & state = *statePtr;
            self.m_strategicTravelBudgetExhausted = false;
            const std::vector<int> deterredPlaceholder;
            const bool hqSafe = self.proveHqCaptureTerminal(eval, state, vacateKills, deterredPlaceholder, false);
            if (self.m_strategicTravelBudgetExhausted)
                return {};
            score.worstHqRank = {TerminalClass::Unresolved, 0, 0, 0};
            if (deterredShooters.empty() && self.m_hqRankFn)
            {
                const auto hqRank = self.m_hqRankFn(eval);
                if (hqRank.has_value())
                    score.worstHqRank = *hqRank;
            }
            if (self.m_workerNeedsMainThread)
                return UnifiedTeamScore{};
            auto & terminal = std::get<0>(score.worstHqRank);
            const bool hqRankWasForcedLoss = (terminal == TerminalClass::ForcedLoss);
            if (!hqSafe && terminal != TerminalClass::ForcedWin)
                terminal = TerminalClass::ForcedLoss;
            else if (terminal != TerminalClass::ForcedLoss && terminal != TerminalClass::ForcedWin)
                terminal = TerminalClass::Unresolved;
            if (self.m_local.hqVictoryRuleActive && terminal != TerminalClass::ForcedWin && !hqRankWasForcedLoss)
            {
                const auto mate = self.proveUnstoppableHqMate(eval, state);
                if (self.m_strategicTravelBudgetExhausted)
                    return {};
                // An unstoppable F0/F1 win (paceRank >= -1) strictly precedes any non-E0 enemy HQ finish (E1+).
                const bool winsBeforeE1 = mate.terminal == TerminalClass::ForcedWin && mate.paceRank >= -1;
                if ((terminal == TerminalClass::Unresolved && mate.terminal != TerminalClass::Unresolved) ||
                    winsBeforeE1)
                {
                    terminal = mate.terminal;
                    std::get<1>(score.worstHqRank) = mate.paceRank;
                }
            }
            const int scorePace = terminal == TerminalClass::Unresolved ? 0 : std::get<1>(score.worstHqRank);
            bool terminalMatchesFloor = false;
            // Terminal-first cutoff: worse terminal class or mate pace loses regardless of economic value.
            if (pruneFloor != nullptr && pruneFloor->valid)
            {
                const TerminalClass floorTc = std::get<0>(pruneFloor->worstHqRank);
                const int floorPace = floorTc == TerminalClass::Unresolved ? 0 : std::get<1>(pruneFloor->worstHqRank);
                if (std::tuple{terminal, scorePace} < std::tuple{floorTc, floorPace})
                {
                    profile.finish();
                    return score;
                }
                terminalMatchesFloor = std::tuple{terminal, scorePace} == std::tuple{floorTc, floorPace};
            }

            // Build filteredF1 before Gate 1 so Gate 1 upper bound matches Forward on every deterred branch.
            F1RetaliationResult filteredF1;
            const F1RetaliationResult * fwdF1 = &f1Res;
            if (!f1Res.deterredShooters.empty() || !deterredShooters.empty())
            {
                filteredF1.enemyAfterF1 = f1Res.enemyAfterF1;
                filteredF1.usedFriendlies = f1Res.usedFriendlies;
                filteredF1.friendlyNextPos = f1Res.friendlyNextPos;
                filteredF1.friendlyAfterF1 = f1Res.friendlyAfterF1;
                filteredF1.deterredShooters.assign(deterredShooters.begin(), deterredShooters.end());
                for (const int e : f1Res.deterredShooters)
                {
                    if (std::ranges::find(deterredShooters, e) != deterredShooters.end())
                        continue;
                    if (const auto itE = f1Res.deterredEnemyAfterF1ByShooter.find(e);
                        itE != f1Res.deterredEnemyAfterF1ByShooter.end())
                    {
                        filteredF1.enemyAfterF1[e] = itE->second;
                    }
                    if (const auto itR = f1Res.deterredRetaliatorsDetailByShooter.find(e);
                        itR != f1Res.deterredRetaliatorsDetailByShooter.end())
                    {
                        for (const auto & [rKi, rDest, rAfter] : itR->second)
                        {
                            filteredF1.usedFriendlies.push_back(rKi);
                            filteredF1.friendlyNextPos[rKi] = rDest;
                            filteredF1.friendlyAfterF1[rKi] = rAfter;
                        }
                    }
                }
                fwdF1 = &filteredF1;
            }

            // Economic B&B Gate 1: skip Forward..Stealth when conservative exact upper bound already trails pruneFloor.
            MilliFunds gate1Ub = std::numeric_limits<MilliFunds>::max();
            bool hasGate1Ub = false;
            MilliFunds restWithRealized = *realizedOpt;
            if (self.m_static && self.m_static->econBoundsExact &&
                (terminalMatchesFloor || gateTraceOut != nullptr))
            {
                MilliFunds fwdUb = 0;
                MilliFunds restUb1 = 0;
                if (computeLiveForwardUpperBound(self, state, *fwdF1, fwdUb) &&
                    computeLiveRestUpperBound(self, eval, state, true, restUb1) &&
                    checkedAdd(restWithRealized, restUb1) && checkedAdd(fwdUb, restWithRealized))
                {
                    gate1Ub = fwdUb;
                    hasGate1Ub = true;
                }
            }
            const std::int64_t gate1Work = std::max<std::int64_t>(0, policyWorkStart - self.m_work);
            if (gateTraceOut != nullptr && hasGate1Ub)
            {
                gateTraceOut->hasBounds = true;
                gateTraceOut->gate1WorkDelta = gate1Work;
                gateTraceOut->gate1UpperBound = gate1Ub;
                gateTraceOut->gate2UpperBound = std::numeric_limits<MilliFunds>::max();
                gateTraceOut->gate2bUpperBound = std::numeric_limits<MilliFunds>::max();
                gateTraceOut->gate3aUpperBound = std::numeric_limits<MilliFunds>::max();
                gateTraceOut->gate3bUpperBound = std::numeric_limits<MilliFunds>::max();
            }
            if (terminalMatchesFloor && hasGate1Ub && gate1Ub < pruneFloor->worstEconomicValue)
            {
                score.worstEconomicValue = gate1Ub;
                score.abandonedCapturePoints = abandonedCapPts;
                score.realizedMaterial = *realizedOpt;
                if (gateTraceOut != nullptr)
                {
                    gateTraceOut->prunedAtGate = true;
                    gateTraceOut->gate2WorkDelta = gate1Work;
                    gateTraceOut->gate2UpperBound = gate1Ub;
                }
                profile.finish();
                return score;
            }

            profile.next(Profile::Phase::Forward);
            // Compute forward combat first so m_fast->overmatch and post-F1 state stay consistent downstream.
            F1ForwardOutcome f1FwdOut;
            ForwardEconomyGate forwardGate;
            if (hasGate1Ub && terminalMatchesFloor)
            {
                MilliFunds cutoff = pruneFloor->worstEconomicValue;
                if (checkedSubtract(cutoff, restWithRealized))
                    forwardGate.losingBelow = cutoff;
            }
            const MilliFunds fwdCov = self.computeSideForwardCombat(eval, state, fwdF1, vacateKills, false, false,
                &f1FwdOut, hasGate1Ub ? &forwardGate : nullptr);
            if (forwardGate.upperBound)
            {
                MilliFunds upper = *forwardGate.upperBound;
                if (checkedAdd(upper, restWithRealized))
                {
                    if (gateTraceOut != nullptr)
                    {
                        gateTraceOut->gate1bUpperBound = upper;
                        gateTraceOut->gate1bWorkDelta = std::max<std::int64_t>(0, policyWorkStart - forwardGate.remainingWork);
                        gateTraceOut->prunedAtGate = forwardGate.pruned;
                    }
                    if (forwardGate.pruned)
                    {
                        score.worstEconomicValue = upper;
                        score.abandonedCapturePoints = abandonedCapPts;
                        score.realizedMaterial = *realizedOpt;
                        profile.finish();
                        return score;
                    }
                }
            }
            UnifiedTeamEvaluator::PostReplyBoardState localPostF1;
            auto & postF1State = self.m_fast != nullptr ? self.m_fast->postF1StateScratch : localPostF1;
            self.reconcilePostF1BoardStateInto(state, fwdF1, f1FwdOut, postF1State);

            // Economic B&B Gate 2: skip Stock..Stealth when realized + exact fwdCov + restUb trails pruneFloor.
            MilliFunds gate2Ub = std::numeric_limits<MilliFunds>::max();
            bool hasGate2Ub = false;
            if (self.m_static && self.m_static->econBoundsExact &&
                (terminalMatchesFloor || gateTraceOut != nullptr))
            {
                MilliFunds restUb2 = 0;
                MilliFunds sumUb = *realizedOpt;
                if (computeLiveRestUpperBound(self, eval, postF1State, false, restUb2) &&
                    checkedAdd(sumUb, fwdCov) && checkedAdd(sumUb, restUb2))
                {
                    gate2Ub = sumUb;
                    hasGate2Ub = true;
                }
            }
            const std::int64_t gate2Work = std::max<std::int64_t>(0, policyWorkStart - self.m_work);
            if (gateTraceOut != nullptr)
            {
                if (hasGate1Ub && hasGate2Ub)
                {
                    gateTraceOut->gate2WorkDelta = gate2Work;
                    gateTraceOut->gate2UpperBound = gate2Ub;
                }
                else
                {
                    gateTraceOut->hasBounds = false;
                }
            }
            if (terminalMatchesFloor && hasGate2Ub && gate2Ub < pruneFloor->worstEconomicValue)
            {
                score.worstEconomicValue = gate2Ub;
                score.abandonedCapturePoints = abandonedCapPts;
                score.realizedMaterial = *realizedOpt;
                score.forwardCoverage = fwdCov;
                if (gateTraceOut != nullptr)
                    gateTraceOut->prunedAtGate = true;
                profile.finish();
                return score;
            }

            // Evaluate cheap exact components before Stock + StrategicRisk so Gate 2b carries zero open-site or repair slack.
            profile.next(Profile::Phase::Factory);
            MilliFunds ownServices = 0;
            const auto ourOpenSites = self.computeSideOpenSiteValue(eval, state, false, &ownServices);
            if (!ourOpenSites)
                return {};
            const auto enemyOpenSites = self.computeSideOpenSiteValue(eval, state, true);
            if (!enemyOpenSites)
                return {};
            const MilliFunds openSites = *ourOpenSites - *enemyOpenSites;
            profile.next(Profile::Phase::Repair);
            const MilliFunds repFuel = self.computeSideRepairAndFuelValue(eval, postF1State, false) -
                self.computeSideRepairAndFuelValue(eval, postF1State, true);
            profile.next(Profile::Phase::Breakable);
            const MilliFunds breakableVal = self.computeBreakableTerrainValue(eval);
            profile.next(Profile::Phase::Stealth);
            const MilliFunds stealthVal = self.computeSideStealthUncertainty(eval, postF1State, false) -
                self.computeSideStealthUncertainty(eval, postF1State, true);

            // Economic B&B Gate 2b: skip Stock + StrategicRisk + Transport using stock-only + live-transport upper bound.
            MilliFunds exactPreStock = *realizedOpt;
            const bool hasExactPreStock = checkedAdd(exactPreStock, fwdCov) &&
                checkedAdd(exactPreStock, openSites) && checkedAdd(exactPreStock, repFuel) &&
                checkedAdd(exactPreStock, breakableVal) && checkedAdd(exactPreStock, stealthVal);
            MilliFunds gate2bUb = std::numeric_limits<MilliFunds>::max();
            bool hasGate2bUb = false;
            if (hasExactPreStock && self.m_static && self.m_static->stockOnlyBoundExact &&
                (terminalMatchesFloor || gateTraceOut != nullptr))
            {
                MilliFunds liveTrUb2b = 0;
                MilliFunds sumUb = exactPreStock;
                if (checkedAdd(sumUb, self.m_static->staticStockOnlyUpperBound) &&
                    computeLiveFriendlyTransportUpperBound(self, postF1State, false, liveTrUb2b) &&
                    checkedAdd(sumUb, liveTrUb2b))
                {
                    gate2bUb = sumUb;
                    hasGate2bUb = true;
                }
            }
            const std::int64_t gate2bWork = std::max<std::int64_t>(0, policyWorkStart - self.m_work);
            if (gateTraceOut != nullptr && self.m_static && self.m_static->stockOnlyBoundExact)
            {
                if (hasGate2bUb)
                {
                    if (!self.m_static->econBoundsExact)
                        gateTraceOut->hasBounds = true;
                    if (gateTraceOut->hasBounds)
                    {
                        gateTraceOut->gate2bWorkDelta = gate2bWork;
                        gateTraceOut->gate2bUpperBound = gate2bUb;
                    }
                }
                else
                {
                    gateTraceOut->hasBounds = false;
                }
            }
            if (terminalMatchesFloor && hasGate2bUb && gate2bUb < pruneFloor->worstEconomicValue)
            {
                score.worstEconomicValue = gate2bUb;
                score.abandonedCapturePoints = abandonedCapPts;
                score.realizedMaterial = *realizedOpt;
                score.forwardCoverage = fwdCov;
                score.factoryValue = openSites;
                score.ownFactoryValue = *ourOpenSites;
                score.ownServiceSpend = ownServices;
                if (gateTraceOut != nullptr)
                    gateTraceOut->prunedAtGate = true;
                profile.finish();
                return score;
            }

            profile.next(Profile::Phase::Stock);
            self.m_strategicTravelBudgetExhausted = false;
            const MilliFunds postStock = self.cachedPostReplyStock(eval, vacateKills, deterredShooters, &postF1State);
            if (self.m_strategicTravelBudgetExhausted)
                return {};
            profile.next(Profile::Phase::StrategicRisk);
            MilliFunds enemyDenialTelemetry = 0;
            // Use pre-F1 post-E0 state because enemy E0 HQ and strategic captures precede our Turn-1 F1 attacks.
            const auto [hqSafeReuse, enemyStratRisk] = self.computeEnemyStrategicPropertyRisk(
                eval, state, vacateKills, &enemyDenialTelemetry, std::optional<bool>(hqSafe));
            (void)hqSafeReuse;
            if (self.m_strategicTravelBudgetExhausted)
                return {};

            // Economic B&B Gate 3a/3b: exact non-transport prefix + tight live transport UB (and ownVal before enemySide).
            MilliFunds exactPrefix = exactPreStock;
            const bool hasExactPrefix = hasExactPreStock && checkedAdd(exactPrefix, postStock - enemyStratRisk);
            MilliFunds gate3aUb = std::numeric_limits<MilliFunds>::max();
            bool hasGate3aUb = false;
            if (hasExactPrefix && self.m_static && self.m_static->stockOnlyBoundExact &&
                self.m_static->hasFriendlyTransport && (terminalMatchesFloor || gateTraceOut != nullptr))
            {
                MilliFunds liveTrUb = 0;
                MilliFunds sumUb = exactPrefix;
                if (computeLiveFriendlyTransportUpperBound(self, postF1State, false, liveTrUb) &&
                    checkedAdd(sumUb, liveTrUb))
                {
                    gate3aUb = sumUb;
                    hasGate3aUb = true;
                }
            }
            const std::int64_t gate3aWork = std::max<std::int64_t>(0, policyWorkStart - self.m_work);
            if (gateTraceOut != nullptr && gateTraceOut->hasBounds && hasGate3aUb)
            {
                gateTraceOut->gate3aWorkDelta = gate3aWork;
                gateTraceOut->gate3aUpperBound = gate3aUb;
            }
            if (terminalMatchesFloor && hasGate3aUb && gate3aUb < pruneFloor->worstEconomicValue)
            {
                score.worstEconomicValue = gate3aUb;
                score.abandonedCapturePoints = abandonedCapPts;
                score.realizedMaterial = *realizedOpt;
                score.postReplyStock = postStock - enemyStratRisk;
                score.forwardCoverage = fwdCov;
                score.factoryValue = openSites;
                score.ownFactoryValue = *ourOpenSites;
                score.ownServiceSpend = ownServices;
                if (gateTraceOut != nullptr)
                    gateTraceOut->prunedAtGate = true;
                profile.finish();
                return score;
            }

            profile.next(Profile::Phase::Transport);
            MilliFunds minTrNeeded = 0;
            bool useGate3b = false;
            if (terminalMatchesFloor && hasExactPrefix && self.m_static && !self.m_static->friendlyTransports.empty())
            {
                const MilliFunds floorEcon = pruneFloor->worstEconomicValue;
                if ((exactPrefix >= 0 && floorEcon >= std::numeric_limits<MilliFunds>::min() + exactPrefix) ||
                    (exactPrefix < 0 && floorEcon <= std::numeric_limits<MilliFunds>::max() + exactPrefix))
                {
                    minTrNeeded = floorEcon - exactPrefix;
                    useGate3b = true;
                }
            }
            bool prunedAtGate3b = false;
            MilliFunds ownTrVal = std::numeric_limits<MilliFunds>::max();
            const auto transportVal = self.computeTransportContinuationValue(
                eval, vacateKills, deterredShooters, &postF1State,
                useGate3b ? &minTrNeeded : nullptr, &prunedAtGate3b,
                gateTraceOut != nullptr ? &ownTrVal : nullptr);
            if (!transportVal)
                return {};
            if (gateTraceOut != nullptr && gateTraceOut->hasBounds && hasExactPrefix &&
                ownTrVal < std::numeric_limits<MilliFunds>::max())
            {
                MilliFunds gate3bUb = exactPrefix;
                if (checkedAdd(gate3bUb, ownTrVal))
                    gateTraceOut->gate3bUpperBound = gate3bUb;
            }
            if (prunedAtGate3b)
            {
                MilliFunds prunedEcon = exactPrefix;
                checkedAdd(prunedEcon, *transportVal);
                score.worstEconomicValue = prunedEcon;
                score.abandonedCapturePoints = abandonedCapPts;
                score.realizedMaterial = *realizedOpt;
                score.postReplyStock = postStock - enemyStratRisk;
                score.forwardCoverage = fwdCov;
                score.factoryValue = openSites;
                score.ownFactoryValue = *ourOpenSites;
                score.ownServiceSpend = ownServices;
                score.transportValue = *transportVal;
                if (gateTraceOut != nullptr)
                    gateTraceOut->prunedAtGate = true;
                profile.finish();
                return score;
            }
            profile.finish();
            if (self.m_workerNeedsMainThread)
                return UnifiedTeamScore{};

            score.ledger.realizedMaterial = *realizedOpt;
            score.ledger.postReplyPropertyAndStrategicPhi = postStock - enemyStratRisk;
            score.ledger.forwardCombatPhi = fwdCov;
            score.ledger.productionOpenSitePhi = openSites;
            score.ledger.repairAndFuelPhi = repFuel;
            score.ledger.transportMarginalPhi = *transportVal;
            score.ledger.breakableTerrainPhi = breakableVal;
            score.ledger.stealthUncertaintyPhi = stealthVal;

            score.worstEconomicValue = score.ledger.total();
            score.abandonedCapturePoints = abandonedCapPts;
            score.geodesicProgress = geoProgress;
            score.realizedMaterial = *realizedOpt;
            score.postReplyStock = postStock - enemyStratRisk;
            score.forwardCoverage = fwdCov;
            score.factoryValue = openSites;
            score.ownFactoryValue = *ourOpenSites;
            score.ownServiceSpend = ownServices;
            score.transportValue = *transportVal;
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
            std::int64_t geoProgress,
            const UnifiedTeamScore * pruneFloor = nullptr,
            std::int64_t policyWorkStart = 0,
            EconGateTrace * gateTraceOut = nullptr)
        {
            using Profile = UnifiedTeamEvaluator::EvaluationProfile;
            if (self.m_evaluationProfile != nullptr)
            {
                Profile::Timer profile(self.m_evaluationProfile.get(), Profile::Phase::Realized);
                return evaluateOutcomeWithTiming(profile, self, eval, vacateKills, vacate, f1Res,
                                                 deterredShooters, abandonedCapPts, geoProgress, pruneFloor,
                                                 policyWorkStart, gateTraceOut);
            }
            Profile::UnprofiledTimer profile;
            return evaluateOutcomeWithTiming(profile, self, eval, vacateKills, vacate, f1Res,
                                             deterredShooters, abandonedCapPts, geoProgress, pruneFloor,
                                             policyWorkStart, gateTraceOut);
        }

        static VacateRetaliationResult evaluateVacate(
            UnifiedTeamEvaluator & self, const ReplyPassEvaluation & eval,
            std::span<const int> deterredShooters)
        {
            using Profile = UnifiedTeamEvaluator::EvaluationProfile;
            Profile::Timer profile(self.m_evaluationProfile.get(), Profile::Phase::Vacate);
            return self.computeVacateRetaliationLoss(eval, deterredShooters, false);
        }

        static void populateCaptureReplyDetails(
            TileSweepForwardCapture & cap,
            const ReplyPassEvaluation & eval,
            const VacateRetaliationResult & vacRes,
            const F1RetaliationResult & f1Res,
            std::span<const int> detSet)
        {
            cap.e0Shots.clear();
            cap.e0Shots.reserve(eval.shots.size());
            for (const auto & sh : eval.shots)
            {
                const bool det = std::ranges::find(detSet, sh.shooterIndex) != detSet.end();
                cap.e0Shots.push_back({
                    sh.shooterIndex,
                    sh.targetKnowledge,
                    sh.firingTile,
                    sh.hpStepsBefore,
                    sh.hpStepsAfter,
                    sh.targetCapital,
                    sh.counterCapital,
                    det,
                });
            }
            cap.vacStrikes.clear();
            cap.vacStrikes.reserve(vacRes.strikes.size());
            for (const auto & vs : vacRes.strikes)
            {
                const bool det = std::ranges::find(detSet, vs.attackerKi) != detSet.end();
                cap.vacStrikes.push_back({vs.attackerKi, vs.firingTile, vs.netGain, det});
            }
            cap.f1DeterredShooters.assign(f1Res.deterredShooters.begin(), f1Res.deterredShooters.end());
            cap.deterredShooters.assign(detSet.begin(), detSet.end());
        }

        struct ScopedTileSweepCaptureRedirect
        {
            TileSweepForwardCapture * prev{nullptr};
            bool active{false};

            ScopedTileSweepCaptureRedirect(TileSweepForwardCapture * outer, TileSweepForwardCapture * inner) noexcept
                : prev(outer), active(outer != nullptr)
            {
                if (active)
                    setTileSweepForwardCapture(inner);
            }

            ~ScopedTileSweepCaptureRedirect()
            {
                if (active)
                    setTileSweepForwardCapture(prev);
            }

            ScopedTileSweepCaptureRedirect(const ScopedTileSweepCaptureRedirect &) = delete;
            ScopedTileSweepCaptureRedirect & operator=(const ScopedTileSweepCaptureRedirect &) = delete;
        };

        struct ReplayedBranchScore
        {
            std::vector<int> vacateExclusions;
            UnifiedTeamScore score;
            std::int64_t workUsed{0};
            std::vector<std::uint8_t> conceded;
            std::vector<UnifiedTeamEvaluator::WorkerEvalResult::TransportWinEntry> transport;
        };

        static bool scoreReplyBranch(
            UnifiedTeamEvaluator & self, const ReplyPassEvaluation & branch, std::span<const int> detSet, bool replayed,
            std::int32_t abandonedCapPts, const UnifiedTeamScore * pruneFloor, std::int64_t workBefore,
            bool trackEconSnap, UnifiedTeamScore & polScore, std::vector<std::uint8_t> & bestEconConcededMask,
            std::vector<UnifiedTeamEvaluator::WorkerEvalResult::TransportWinEntry> & bestEconTrWinEntries,
            bool * improvedOut, TileSweepForwardCapture * branchCap, TileSweepForwardCapture * polBestCap,
            std::vector<ReplayedBranchScore> * cachedScores = nullptr)
        {
            UnifiedTeamScore detScore;
            VacateRetaliationResult detVac;
            F1ScratchLease detLease(self.m_fast ? &self.m_fast->branchF1Scratch : nullptr);
            auto & detF1 = detLease.result;
            const bool canReuse = cachedScores != nullptr && branchCap == nullptr && !self.m_productionModel;
            const ReplayedBranchScore * reused = nullptr;
            if (canReuse)
            {
                const auto entry = std::ranges::find_if(*cachedScores, [&](const auto & scored) {
                    return self.m_work - self.m_replayTariff > scored.workUsed &&
                        std::ranges::equal(scored.vacateExclusions, detSet);
                });
                if (entry != cachedScores->end())
                {
                    reused = &*entry;
                    self.m_work -= reused->workUsed;
                    detScore = reused->score;
                }
            }
            if (reused == nullptr)
            {
                if (branchCap != nullptr)
                    *branchCap = TileSweepForwardCapture{};
                const std::int64_t branchWorkStart = self.m_work;
                detVac = evaluateVacate(self, branch, detSet);
                const std::span<const int> outcomeDet = replayed ? std::span<const int>{} : detSet;
                self.fillF1RetaliationValue(detF1, branch, detVac.kills, detVac.strikes, false, outcomeDet);
                detScore = evaluateOutcome(self, branch, detVac.kills, detVac, detF1, outcomeDet,
                                           abandonedCapPts, 0, pruneFloor, workBefore, nullptr);
                if (self.m_workerNeedsMainThread)
                    return false;
                if (canReuse && detScore.valid && self.m_work >= self.m_replayTariff)
                {
                    ReplayedBranchScore scored;
                    scored.vacateExclusions.assign(detSet.begin(), detSet.end());
                    scored.score = detScore;
                    scored.workUsed = branchWorkStart - self.m_work;
                    if (self.m_fast)
                        scored.conceded = self.m_fast->overmatch.friendlyConcededMask;
                    scored.transport = self.m_lastEconTrWinEntries;
                    cachedScores->push_back(std::move(scored));
                }
            }
            if (!detScore.valid || polScore.strictlyBetterThan(detScore))
            {
                if (improvedOut != nullptr && detScore.valid)
                    *improvedOut = true;
                polScore = detScore;
                if (branchCap != nullptr && polBestCap != nullptr && detScore.valid)
                {
                    populateCaptureReplyDetails(*branchCap, branch, detVac, detF1, detSet);
                    *polBestCap = *branchCap;
                }
                if (trackEconSnap)
                {
                    if (reused != nullptr)
                    {
                        if (reused->conceded.size() == self.m_unitCount)
                            bestEconConcededMask = reused->conceded;
                        bestEconTrWinEntries = reused->transport;
                    }
                    else
                    {
                        if (self.m_fast && self.m_fast->overmatch.friendlyConcededMask.size() == self.m_unitCount)
                            bestEconConcededMask = self.m_fast->overmatch.friendlyConcededMask;
                        bestEconTrWinEntries = self.m_lastEconTrWinEntries;
                    }
                }
            }
            return true;
        }

        struct ReplayedReply
        {
            std::vector<OpeningLaneShot> surviving;
            ReplyPassEvaluation evaluation;
            std::int64_t workUsed{0};
            std::vector<ReplayedBranchScore> scored;
        };

        struct ScoredWaveExclusions
        {
            std::size_t target{0};
            int reassignedShooter{NO_UNIT};
            int reopenedTarget{NO_UNIT};
            std::vector<int> withdrawn;
            std::int64_t workUsed{0};
        };

        static bool applyDeterredBranch(
            UnifiedTeamEvaluator & self,
            const ReplyPassEvaluation & eval,
            const PreparedReplyPassPlan & prepared,
            std::vector<ReplayedReply> & cachedReplays,
            std::span<const int> detSet,
            std::int32_t abandonedCapPts,
            const UnifiedTeamScore * pruneFloor,
            std::int64_t workBefore,
            bool trackEconSnap,
            UnifiedTeamScore & polScore,
            std::vector<std::uint8_t> & bestEconConcededMask,
            std::vector<UnifiedTeamEvaluator::WorkerEvalResult::TransportWinEntry> & bestEconTrWinEntries,
            bool * improvedOut = nullptr,
            TileSweepForwardCapture * branchCap = nullptr,
            TileSweepForwardCapture * polBestCap = nullptr)
        {
            if (improvedOut != nullptr)
                *improvedOut = false;
            const ReplyPassEvaluation * branch = &eval;
            std::vector<ReplayedBranchScore> * cachedScores = nullptr;
            if (self.m_actingBoard.combat && std::ranges::any_of(eval.shots, [&](const ReplyPassShot & shot) {
                    return std::ranges::find(detSet, shot.shooterIndex) != detSet.end();
                }))
            {
                // Surviving shots consume the HP, movement and ammo of this reply only.
                std::vector<OpeningLaneShot> surviving;
                surviving.reserve(eval.shots.size());
                for (const auto & shot : eval.shots)
                {
                    if (std::ranges::find(detSet, shot.shooterIndex) == detSet.end())
                        surviving.push_back({shot.shooterIndex, shot.targetKnowledge, shot.firingTile});
                }
                const auto cached = std::ranges::find_if(cachedReplays, [&](const auto & reply) {
                    return reply.surviving == surviving && self.m_work - self.m_replayTariff > reply.workUsed;
                });
                if (cached != cachedReplays.end())
                {
                    self.m_work -= cached->workUsed;
                    branch = &cached->evaluation;
                    cachedScores = &cached->scored;
                }
                else
                {
                    const std::int64_t replayStart = self.m_work;
                    ScopedReplyModeGuard guard(self.m_local, TacticalReply::Economic, NO_UNIT, &self.m_work);
                    auto replayed = finishReplyPassPlan(prepared, self.m_problem, self.m_actingBoard, false,
                                                        std::span<const OpeningLaneShot>(surviving));
                    if (self.m_workerNeedsMainThread || self.m_work < self.m_replayTariff)
                        return false;
                    if (!replayed.valued())
                        return true;
                    cachedReplays.push_back({std::move(surviving), std::move(replayed), replayStart - self.m_work, {}});
                    branch = &cachedReplays.back().evaluation;
                    cachedScores = &cachedReplays.back().scored;
                }
            }
            return scoreReplyBranch(self, *branch, detSet, branch != &eval, abandonedCapPts, pruneFloor,
                                    workBefore, trackEconSnap, polScore, bestEconConcededMask, bestEconTrWinEntries,
                                    improvedOut, branchCap, polBestCap, cachedScores);
        }

        static bool hasReplacementShooter(const ResolvedPlanReply & resolved, const ReplyPassEvaluation & original,
                                          std::size_t target, const ReplyWaveExclusions & exclusions)
        {
            const auto & entry = resolved.entries[target];
            return std::ranges::any_of(entry.shooterSlots, [&](const auto slot) {
                const auto & shooter = entry.pFacts->tile->shooters[slot];
                if (!shooter.live || shooter.shooterIndex == exclusions.reassignedShooter ||
                    std::ranges::find(exclusions.withdrawn, shooter.shooterIndex) != exclusions.withdrawn.end())
                    return false;
                if (const auto state = resolved.own.chain.chain.find(shooter.shooterIndex);
                    state != resolved.own.chain.chain.end() && state->second.after <= 0)
                    return false;
                return std::ranges::none_of(original.shots, [&](const ReplyPassShot & shot) {
                    return shot.target == target && shot.shooterIndex == shooter.shooterIndex;
                });
            });
        }

        static bool hasOtherReplyTarget(const ResolvedPlanReply & resolved, const ReplyPassShot & shot)
        {
            for (std::size_t target = 0; target < resolved.entries.size(); ++target)
            {
                if (target == shot.target || resolved.targets[target].target.hp <= 0.0)
                    continue;
                const auto & entry = resolved.entries[target];
                if (std::ranges::any_of(entry.shooterSlots, [&](const auto slot) {
                        return entry.pFacts->tile->shooters[slot].shooterIndex == shot.shooterIndex;
                    }))
                    return true;
            }
            return false;
        }

        static std::size_t detDsuFind(std::vector<std::size_t> & parent, std::size_t x)
        {
            while (parent[x] != x)
            {
                parent[x] = parent[parent[x]];
                x = parent[x];
            }
            return x;
        }

        static void detDsuUnite(std::vector<std::size_t> & parent, std::size_t a, std::size_t b)
        {
            const std::size_t ra = detDsuFind(parent, a);
            const std::size_t rb = detDsuFind(parent, b);
            if (ra != rb)
                parent[rb] = ra;
        }

        // Partition E0 shooters into canonical connected tactical components by shared target, F1 retaliator, or vacate tile.
        static std::vector<std::vector<int>> buildDeterrenceComponents(
            std::span<const int> allE0Shooters,
            const ReplyPassEvaluation & eval,
            const VacateRetaliationResult & vacRes,
            const F1RetaliationResult & f1Res)
        {
            const std::size_t m = allE0Shooters.size();
            std::vector<std::size_t> parent(m);
            for (std::size_t i = 0; i < m; ++i)
                parent[i] = i;
            FlatIntMap<std::size_t> shooterToIdx;
            for (std::size_t i = 0; i < m; ++i)
                shooterToIdx[allE0Shooters[i]] = i;

            FlatIntMap<std::size_t> firstByTarget;
            for (const auto & shot : eval.shots)
            {
                const auto sIt = shooterToIdx.find(shot.shooterIndex);
                if (sIt == shooterToIdx.end() || shot.targetKnowledge < 0)
                    continue;
                const auto [tIt, inserted] = firstByTarget.try_emplace(shot.targetKnowledge, sIt->second);
                if (!inserted)
                    detDsuUnite(parent, tIt->second, sIt->second);
            }

            std::vector<std::pair<TilePoint, std::size_t>> firstByVacTile;
            for (const auto & vs : vacRes.strikes)
            {
                const auto sIt = shooterToIdx.find(vs.attackerKi);
                if (sIt == shooterToIdx.end() || vs.netGain <= 0 || vs.firingTile == INVALID_TILE)
                    continue;
                bool found = false;
                for (const auto & [tile, ownerIdx] : firstByVacTile)
                {
                    if (tile == vs.firingTile)
                    {
                        detDsuUnite(parent, ownerIdx, sIt->second);
                        found = true;
                        break;
                    }
                }
                if (!found)
                    firstByVacTile.emplace_back(vs.firingTile, sIt->second);
            }

            FlatIntMap<std::size_t> firstByRet;
            for (const auto & [shooterKi, retList] : f1Res.deterredRetaliatorsByShooter)
            {
                const auto sIt = shooterToIdx.find(shooterKi);
                if (sIt == shooterToIdx.end())
                    continue;
                for (const auto & [retKi, retDest] : retList)
                {
                    (void)retDest;
                    const auto [rIt, inserted] = firstByRet.try_emplace(retKi, sIt->second);
                    if (!inserted)
                        detDsuUnite(parent, rIt->second, sIt->second);
                }
            }

            std::vector<std::vector<int>> buckets(m);
            for (std::size_t i = 0; i < m; ++i)
                buckets[detDsuFind(parent, i)].push_back(allE0Shooters[i]);
            std::vector<std::vector<int>> comps;
            for (auto & bucket : buckets)
            {
                if (bucket.empty())
                    continue;
                std::ranges::sort(bucket);
                comps.push_back(std::move(bucket));
            }
            std::sort(comps.begin(), comps.end(), [](const std::vector<int> & a, const std::vector<int> & b) {
                return a.front() < b.front();
            });
            return comps;
        }

        static bool tryDeterrenceSubset(
            UnifiedTeamEvaluator & self,
            const ReplyPassEvaluation & eval,
            const PreparedReplyPassPlan & prepared,
            std::vector<ReplayedReply> & cachedReplays,
            const std::vector<int> & candidate,
            std::int32_t abandonedCapPts,
            const UnifiedTeamScore * pruneFloor,
            std::int64_t workBefore,
            bool trackEconSnap,
            bool & ranDeterredEval,
            UnifiedTeamScore & polScore,
            std::vector<std::uint8_t> & bestEconConcededMask,
            std::vector<UnifiedTeamEvaluator::WorkerEvalResult::TransportWinEntry> & bestEconTrWinEntries,
            std::vector<int> & bestDeter,
            std::vector<std::vector<int>> & seenSubsets,
            bool & improvedFlag,
            TileSweepForwardCapture * branchCap = nullptr,
            TileSweepForwardCapture * polBestCap = nullptr)
        {
            if (std::ranges::find(seenSubsets, candidate) != seenSubsets.end())
                return true;
            seenSubsets.push_back(candidate);
            ranDeterredEval = true;
            bool stepImproved = false;
            if (!applyDeterredBranch(
                    self, eval, prepared, cachedReplays, candidate, abandonedCapPts, pruneFloor, workBefore,
                    trackEconSnap, polScore, bestEconConcededMask, bestEconTrWinEntries, &stepImproved,
                    branchCap, polBestCap))
                return false;
            if (stepImproved)
            {
                bestDeter = candidate;
                improvedFlag = true;
            }
            return true;
        }

        static std::vector<int> toggleDeterGroup(
            std::span<const int> current, std::span<const int> group)
        {
            bool allPresent = true;
            for (const int e : group)
            {
                if (std::ranges::find(current, e) == current.end())
                {
                    allPresent = false;
                    break;
                }
            }
            std::vector<int> next;
            if (allPresent)
            {
                next.reserve(current.size());
                for (const int e : current)
                {
                    if (std::ranges::find(group, e) == group.end())
                        next.push_back(e);
                }
            }
            else
            {
                next.assign(current.begin(), current.end());
                for (const int e : group)
                {
                    if (std::ranges::find(next, e) == next.end())
                        next.push_back(e);
                }
                std::ranges::sort(next);
            }
            return next;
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
        fc->geoKilledScratch.assign(m_unitCount, 0);
        fc->geoLoadGen.assign(m_unitCount, 0);
        fc->geoUnloadGen.assign(m_unitCount, 0);
        fc->geoUnloadedCargoGen.assign(m_unitCount, 0);
        fc->geoUnloadedCargoTile.assign(m_unitCount, INVALID_TILE);
        fc->repairTileBlockedGen.assign(m_cellCount, 0);
        fc->coverSqGen.assign(m_cellCount, 0);
        fc->coverSqBounds.resize(m_cellCount);
        fc->friendlyReach = createOccReachState(m_unitCount);
        fc->enemyReach = createOccReachState(m_unitCount);
        fc->transportMemo = createTransportMemoState();
        fc->stockMemo = createStockMemoState();
        fc->forwardMemo = createForwardMemoState();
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
        if (m_local.width > 0 && m_local.height > 0)
        {
            cache.widthDivider = TeamValueDetail::FastDivU64(m_local.width);
            const auto pitch = static_cast<std::size_t>(m_local.width) + 2;
            cache.haloCells.resize(pitch * (static_cast<std::size_t>(m_local.height) + 2));
            for (auto dir : ENTRY_DIRECTIONS)
            {
                const auto step = entryStep(dir);
                cache.haloSteps[static_cast<std::size_t>(dir)] = step.dx + step.dy * static_cast<std::ptrdiff_t>(pitch);
            }
            for (int y = 0; y < m_local.height; ++y)
                for (int x = 0; x < m_local.width; ++x)
                    cache.haloCells[(static_cast<std::size_t>(y) + 1) * pitch + x + 1] =
                        static_cast<std::uint32_t>(static_cast<std::size_t>(y) * m_local.width + x + 1);
            cache.gridPlanes.resize(m_local.grids.size());
            for (std::size_t g = 0; g < m_local.grids.size(); ++g)
            {
                const auto & grid = m_local.grids[g];
                auto & planes = cache.gridPlanes[g];
                if (grid.width() != m_local.width || grid.height() != m_local.height)
                    continue;
                planes.enterable.clear(grid.width(), grid.height());
                const int step = grid.maxEdgeCost();
                planes.stepCost = step == 1 && !grid.hasZeroCost() ? step : 0;
                if (planes.stepCost)
                    for (auto & entry : planes.entries)
                        entry.clear(grid.width(), grid.height());
                for (int y = 0; y < grid.height(); ++y)
                    for (int x = 0; x < grid.width(); ++x)
                    {
                        if (grid.tileEnterable(x, y))
                            planes.enterable.set(x, y);
                        if (planes.stepCost)
                            for (auto dir : ENTRY_DIRECTIONS)
                                if (grid.cost(x, y, dir) == step)
                                    planes.entries[static_cast<std::size_t>(dir)].set(x, y);
                    }
            }
        }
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
        cache.unitProdTmplIdx.assign(m_unitCount, NO_UNIT);
        if (m_productionModel != nullptr && m_productionModel->valid())
        {
            const auto & prodTmpls = m_productionModel->input().templates;
            for (std::size_t u = 0; u < m_unitCount && u < m_knowledge.units().size(); ++u)
            {
                const QString & uid = m_knowledge.units()[u].unitId;
                if (uid.isEmpty())
                    continue;
                for (std::size_t ti = 0; ti < prodTmpls.size(); ++ti)
                {
                    if (prodTmpls[ti].unitId.compare(uid, Qt::CaseInsensitive) == 0)
                    {
                        cache.unitProdTmplIdx[u] = static_cast<int>(ti);
                        break;
                    }
                }
            }
        }
        static constexpr std::size_t MAX_FLAT_DEFENSE_ENTRIES = 65536;
        if (m_local.defense && m_unitCount > 0 && m_cellCount > 0 &&
            m_unitCount <= MAX_FLAT_DEFENSE_ENTRIES / m_cellCount)
        {
            cache.flatDefenseTable.build(m_local, m_unitCount);
            cache.minDefenseStars = cache.flatDefenseTable.minStars;
            cache.flatDefenseValid = true;
            cache.flatDefenseMinBoundValid = cache.flatDefenseTable.minBoundValid;
        }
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

        if (std::ranges::any_of(m_properties, [&](const PropertyFacts & property) {
                return m_local.siloRules.launchBuildings.contains(property.buildingId);
            }))
        {
            cache.siloLaunchValueOwn = EvalCoreHelper::computeBestSiloValue(*this, false);
            cache.siloLaunchValueEnemy = EvalCoreHelper::computeBestSiloValue(*this, true);
            cache.siloFerrySwingOwn = cache.siloLaunchValueOwn;
            cache.siloFerrySwingEnemy = cache.siloLaunchValueEnemy;
        }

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
            const bool isSilo = m_local.siloRules.launchBuildings.contains(prop.buildingId);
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
            const PropertyIncome inc = captureIncome(prop);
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
            const bool nonHqNonSilo = prop.objective != ObjectiveKind::Headquarters && !isSilo;
            const bool hasProdStrategic = m_productionModel != nullptr && m_productionModel->valid() &&
                (prop.canProduce ||
                 (isOwn ? m_productionModel->ownStrategicCaptureLoss(pt, 0, baseHorizon) > 0
                        : (m_productionModel->combatBonusCaptureValue(pt, 0, baseHorizon, false, nonHqNonSilo) > 0 ||
                           m_productionModel->combatBonusCaptureValue(pt, 0, baseHorizon, true, nonHqNonSilo) > 0)));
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
                // Baseline owned non-production strategic bonuses (e.g. ComTowers) for continuous Neutral->Owned transitions.
                if (hasProdStrategic && !esp.isHq && !esp.isSilo && !prop.canProduce && (isOwn || isEnemy))
                {
                    const MilliFunds ownCom = m_productionModel->combatBonusCaptureValue(
                        pt, 0, baseHorizon, isEnemy, true);
                    if (ownCom > 0)
                    {
                        if (isOwn)
                            checkedAdd(cache.ownedStrategicBaseline, ownCom);
                        else
                            checkedSubtract(cache.ownedStrategicBaseline, ownCom);
                    }
                }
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
            ++m_primaryEpoch;
            ++m_committedStateEpoch;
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
        precomputeUnitThreatMasks(cache);
        computeBreakableProfiles(cache, false);
        computeBreakableProfiles(cache, true);
        buildPathDistances(cache);
        precomputeForwardEnemies(cache, false);
        precomputeForwardEnemies(cache, true);
        precomputeSideDailyFuel(cache, false);
        precomputeSideDailyFuel(cache, true);
        precomputeTransportFerry(cache, initCapKey);
        precomputeContestedNeutrals(cache);

        // Precompute conservative exact upper bounds for economic B&B Gates 1 and 2 across stock, factories, and unarmed ferries.
        const bool useProdSurplus =
            m_productionModel != nullptr && m_productionModel->valid() && !m_productionModel->input().templates.empty();
        bool hasFriendlyTransport = false;
        bool allFriendlyTransportsUnarmed = true;
        for (const auto & info : cache.friendlyTransports)
        {
            if (info.trKi < 0 || static_cast<std::size_t>(info.trKi) >= m_local.units.size())
                continue;
            if (m_local.units[static_cast<std::size_t>(info.trKi)].enemy)
                continue;
            hasFriendlyTransport = true;
            if (unitHasNativeWeapon(info.trKi))
                allFriendlyTransportsUnarmed = false;
        }
        const bool zeroBreakables = cache.breakableProfilesFriendly.empty() &&
            cache.breakableProfilesEnemy.empty() && !cache.hasActiveBreakableHazard;
        const bool stockBoundReady = allFriendlyTransportsUnarmed &&
            (useProdSurplus || cache.unownedFactories.empty());
        if (stockBoundReady)
        {
            MilliFunds stockUb = std::max<MilliFunds>(0, cache.ownedStrategicBaseline);
            bool ok = true;
            for (std::size_t colIdx = 0; colIdx < m_stockField.columnCount(); ++colIdx)
            {
                const auto & col = m_stockField.ourColumn(static_cast<std::int32_t>(colIdx));
                const MilliFunds colSwing = std::max<MilliFunds>(0, col.income.oursPerTurn) +
                    std::max<MilliFunds>(0, col.income.enemyPerTurn);
                if (colSwing > 0 && !checkedAdd(stockUb, scalePaybackToRelevanceHorizon(colSwing * baseHorizon, baseHorizon)))
                    ok = false;
            }
            for (const auto & prop : m_properties)
            {
                const Relation propRel = m_knowledge.relation(prop.ownerId);
                if (!prop.capturable || propRel == Relation::Own)
                    continue;
                const MilliFunds rawInc = std::max<MilliFunds>(
                    0, std::max({prop.incomePerTurn, prop.rawIncomePerTurn, prop.baseIncome}));
                const MilliFunds swing2x = rawInc * MILLI_FUNDS_PER_FUND * 2 * baseHorizon;
                if (swing2x > 0 && !checkedAdd(stockUb, scalePaybackToRelevanceHorizon(swing2x, baseHorizon)))
                    ok = false;
                if (m_productionModel != nullptr && m_productionModel->valid())
                {
                    const TilePoint pt{prop.x, prop.y};
                    const MilliFunds facSurplus = std::max<MilliFunds>(
                        0, m_productionModel->siteCaptureProductionSurplus(pt, 0, baseHorizon, TeamSide::Own));
                    const MilliFunds comBonus = std::max<MilliFunds>(
                        0, m_productionModel->combatBonusCaptureValue(pt, 0, baseHorizon, false, true));
                    const MilliFunds enemyLoss = propRel == Relation::Enemy
                        ? std::max<MilliFunds>(0, m_productionModel->enemySiteProductionLoss(pt, 0, baseHorizon))
                        : 0;
                    if ((facSurplus > 0 && !checkedAdd(stockUb, facSurplus)) ||
                        (comBonus > 0 && !checkedAdd(stockUb, comBonus)) ||
                        (enemyLoss > 0 && !checkedAdd(stockUb, enemyLoss)))
                    {
                        ok = false;
                    }
                }
            }
            for (const auto & esp : cache.evalStrategicProps)
            {
                if ((esp.hqStrategicBonus > 0 && !checkedAdd(stockUb, esp.hqStrategicBonus)) ||
                    (esp.siloBonus > 0 && !checkedAdd(stockUb, esp.siloBonus)))
                {
                    ok = false;
                }
            }
            const MilliFunds stockOnlyUb = stockUb;
            bool openSitesOk = ok;
            if (openSitesOk && !cache.friendlyFactories.empty() && m_productionModel != nullptr && m_productionModel->valid())
            {
                const MilliFunds curFunds = m_productionModel->input().currentFunds;
                if (curFunds > 0)
                {
                    UnifiedProductionModel probeProd = m_productionModel->cloneForParallelWorker(true);
                    std::int64_t probeWork = std::max<std::int64_t>(m_work, OPEN_SITE_UB_PROBE_WORK);
                    bool probeExhausted = false;
                    const MilliFunds maxOwnOpenSites = probeProd.marginalOpenSitesValue(
                        cache.friendlyFactories, curFunds, {}, &probeWork, &probeExhausted);
                    if (probeExhausted || (maxOwnOpenSites > 0 && !checkedAdd(stockUb, maxOwnOpenSites)))
                        openSitesOk = false;
                }
            }
            cache.hasFriendlyTransport = hasFriendlyTransport;
            cache.hasFriendlyTransportVirtualPassengers = false;
            cache.staticFriendlyTransportPropUb = 0;
            cache.friendlyTransportCanBoardKis.clear();
            if (ok && hasFriendlyTransport)
            {
                std::vector<std::uint8_t> canBoard(m_unitCount, 0);
                for (const auto & info : cache.friendlyTransports)
                {
                    if (info.trKi < 0 || static_cast<std::size_t>(info.trKi) >= m_local.units.size())
                        continue;
                    const auto & trP = m_local.units[static_cast<std::size_t>(info.trKi)];
                    if (trP.enemy)
                        continue;
                    if (!info.virtualPassengers.empty())
                        cache.hasFriendlyTransportVirtualPassengers = true;
                    for (const int cKi : trP.loadedCargoKis)
                    {
                        if (cKi >= 0 && static_cast<std::size_t>(cKi) < m_unitCount)
                            canBoard[static_cast<std::size_t>(cKi)] = 1;
                    }
                    for (const int pKi : trP.compatiblePassengerKis)
                    {
                        if (pKi >= 0 && static_cast<std::size_t>(pKi) < m_unitCount)
                            canBoard[static_cast<std::size_t>(pKi)] = 1;
                    }
                }
                for (std::size_t u = 0; u < m_unitCount; ++u)
                {
                    if (canBoard[u] != 0 && !m_local.units[u].enemy)
                        cache.friendlyTransportCanBoardKis.push_back(static_cast<int>(u));
                }
                if (cache.friendlyFerryPropEnd > 0)
                {
                    if (cache.ferryHorizon <= 0 || cache.ferryPropValueTable.empty())
                    {
                        ok = false;
                    }
                    else
                    {
                        const std::size_t hCols = static_cast<std::size_t>(cache.ferryHorizon);
                        for (std::size_t pi = 0; pi < cache.friendlyFerryPropEnd && ok; ++pi)
                        {
                            MilliFunds pMax = 0;
                            for (std::size_t t = 0; t < hCols; ++t)
                            {
                                const std::size_t idx = pi * hCols + t;
                                if (idx < cache.ferryPropValueTable.size())
                                    pMax = std::max(pMax, cache.ferryPropValueTable[idx]);
                            }
                            const auto & fp = cache.ferryProperties[pi];
                            if (!cache.hasFriendlyTransportVirtualPassengers && !fp.isHq)
                            {
                                const int worstWalkT = std::max(fp.walkClaimTurn, fp.secondBestWalkTurn);
                                if (worstWalkT >= 0 && static_cast<std::size_t>(worstWalkT) < hCols)
                                {
                                    const std::size_t wIdx = pi * hCols + static_cast<std::size_t>(worstWalkT);
                                    if (wIdx < cache.ferryPropValueTable.size())
                                        pMax = std::max<MilliFunds>(0, pMax - cache.ferryPropValueTable[wIdx]);
                                }
                            }
                            if (pMax > 0 && !checkedAdd(cache.staticFriendlyTransportPropUb, pMax))
                                ok = false;
                        }
                    }
                }
            }
            if (ok)
            {
                cache.staticStockOnlyUpperBound = stockOnlyUb;
                cache.stockOnlyBoundExact = true;
                if (openSitesOk && m_local.rememberedStealthEnemies.empty() && zeroBreakables)
                {
                    cache.staticStockUpperBound = stockUb;
                    cache.econBoundsExact = true;
                }
            }
        }
        if (m_unitCount > 0)
        {
            cache.staticMaxBaseDmg.assign(m_unitCount * m_unitCount, 0.0);
            cache.staticMaxShotCap.assign(m_unitCount * m_unitCount, 0);
            cache.staticUnitMaxAmmo.assign(m_unitCount, std::numeric_limits<int>::max());
            for (std::size_t u = 0; u < m_unitCount; ++u)
            {
                const auto & up = m_local.units[u];
                if (up.enemy)
                    continue;
                const int uKi = static_cast<int>(u);
                if (!unitHasNativeWeapon(uKi))
                    continue;
                const auto [uMinR, uMaxR] = unitAttackRange(uKi);
                if (up.availableShots > 0 && up.availableShots < std::numeric_limits<int>::max())
                {
                    cache.staticUnitMaxAmmo[u] = up.availableShots;
                }
                else if (uMinR > 1)
                {
                    int bestAmmo = -1;
                    for (std::size_t w = 0; w < up.maxAmmoByWeapon.size() && w < up.ammoByWeapon.size(); ++w)
                    {
                        if (up.maxAmmoByWeapon[w] > 0 && up.ammoByWeapon[w] >= 0)
                            bestAmmo = std::max(bestAmmo, up.ammoByWeapon[w]);
                    }
                    if (bestAmmo >= 0)
                        cache.staticUnitMaxAmmo[u] = bestAmmo;
                }
                const int rLo = std::max(1, uMinR);
                const int rHi = std::max(rLo, uMaxR);
                for (std::size_t e = 0; e < m_unitCount; ++e)
                {
                    const auto & ep = m_local.units[e];
                    if (!ep.enemy)
                        continue;
                    double maxBase = 0.0;
                    for (int dist = rLo; dist <= rHi; ++dist)
                        maxBase = std::max(maxBase, maxWeaponBaseDamage(uKi, static_cast<int>(e), dist));
                    if (maxBase <= 0.0)
                        continue;
                    const std::size_t idx = u * m_unitCount + e;
                    cache.staticMaxBaseDmg[idx] = maxBase;
                    cache.staticMaxShotCap[idx] = EvalCoreHelper::singleForwardShotUpperBound(
                        cache, m_cellCount, UNIFIED_HP_STEPS_DOUBLE, static_cast<int>(e),
                        ep.replacementCost, ep.loadedCargoCost, maxBase);
                }
            }
        }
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
        out = flatDefense.at(static_cast<std::size_t>(ki), cell);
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

    bool UnifiedTeamEvaluator::canUnitStrikePublic(int attackerKi, int defenderKi) const
    {
        if (attackerKi < 0 || defenderKi < 0 ||
            static_cast<std::size_t>(attackerKi) >= m_local.units.size() ||
            static_cast<std::size_t>(defenderKi) >= m_local.units.size())
            return false;
        const auto & att = m_local.units[static_cast<std::size_t>(attackerKi)];
        if (!att.present || !att.hasNativeWeapon)
            return false;
        const auto [minR, maxR] = unitRangePublic(attackerKi);
        if (minR <= 0 || maxR < minR)
            return false;
        if (!m_prewarmed && !m_local.weapon && !m_local.weaponSlots)
            return true;
        for (int d = minR; d <= maxR; ++d)
        {
            double dmg = 0.0;
            if (m_prewarmed && m_prewarmed->tryWeapon(attackerKi, defenderKi, d, dmg))
            {
                if (dmg > 0.0)
                    return true;
                continue;
            }
            if (m_local.weapon)
            {
                if (m_local.weapon(attackerKi, defenderKi, d) > 0.0)
                    return true;
                continue;
            }
            if (m_local.weaponSlots)
            {
                const auto wSlots = m_local.weaponSlots(attackerKi, defenderKi, d);
                if (wSlots[0] > 0.0 || wSlots[1] > 0.0)
                    return true;
                continue;
            }
            return true;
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
        if (ownFireFrozenForBatch)
        {
            if (const auto it = ownFireCache.find(key); it != ownFireCache.end())
            {
                out = it->second;
                return true;
            }
            return false;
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
                pumpUiEventsIfDue();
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
                tables->flatDefense.build(m_local, m_unitCount);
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
                    pumpUiEventsIfDue();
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
                    pumpUiEventsIfDue();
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
            const auto unitOwnerId = [&](std::size_t ki) -> std::int32_t {
                return ki < m_knowledge.units().size() ? m_knowledge.units()[ki].ownerId : NO_OWNER;
            };
            for (std::size_t a = 0; a < m_unitCount; ++a)
            {
                pumpUiEventsIfDue();
                if (!unitHasLiveHandle(a))
                    continue;
                const auto & pa = m_local.units[a];
                const std::int32_t oa = unitOwnerId(a);
                const auto & sp = tables->indirectSpans[a];
                for (std::size_t b = 0; b < m_unitCount; ++b)
                {
                    if (a == b || !unitHasLiveHandle(b))
                        continue;
                    if (pa.enemy == m_local.units[b].enemy)
                    {
                        // Prewarm 3+ player FFA rival enemy pairs so workers never fall back to main thread in transport.
                        const std::int32_t ob = unitOwnerId(b);
                        if (!pa.enemy || oa == NO_OWNER || ob == NO_OWNER || oa == ob)
                            continue;
                    }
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
            const auto combatTables = m_prewarmed;
            m_local.ownFire = [rawOwnFire = std::move(rawOwnFire), combatTables](
                                  int a, TilePoint from, int b, double actorHp,
                                  double targetHp, std::array<int, 2> targetAmmo) -> OwnFireReport {
                OwnFireReport cached{};
                if (combatTables->tryOwnFire(a, from, b, actorHp, targetHp, targetAmmo, cached))
                    return cached;
                const OwnFireReport computed = rawOwnFire(a, from, b, actorHp, targetHp, targetAmmo);
                combatTables->storeOwnFire(a, from, b, actorHp, targetHp, targetAmmo, computed);
                return computed;
            };
        }
        profile.next(EvaluationProfile::Phase::ProductionWarm);
        if (m_productionModel != nullptr && m_productionModel->valid())
            m_productionModel->prewarmForParallelEval(true, &m_work);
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
                abortReport.damage = UNSET_REAL_HP;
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
            if (w.m_fast && w.m_fast->forwardMemo)
                clearForwardMemoState(w.m_fast->forwardMemo.get());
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
        if (w.m_fast && w.m_fast->transportMemo)
            beginWorkerTransportEval(w.m_fast->transportMemo.get());
        if (w.m_fast && w.m_fast->stockMemo)
            beginWorkerStockEval(w.m_fast->stockMemo.get());
        if (w.m_fast && w.m_fast->forwardMemo)
            beginWorkerForwardEval(w.m_fast->forwardMemo.get());
        if (w.m_fast)
        {
            w.m_fast->openSiteValueCache.clear();
            w.m_fast->openSiteWorkUsed.clear();
            resetWorkerPathDelta(w.m_fast->workerPathDelta);
        }
        w.m_committedTrWinTargets = m_committedTrWinTargets;
        w.m_committedConcededMask = m_committedConcededMask;
        w.m_hasCommittedConcededMask = m_hasCommittedConcededMask;

        ReplyPassEvaluation econEval;
        ReplyPassEvaluation * econPtr = captureEconomicEval ? &econEval : nullptr;
        std::vector<WorkerEvalResult::PolicyStep> trace;
        WorkerTieBreakOut tieBreak;

        res.score = w.evaluateCore(
            choices, pruneFloor, econPtr, fireOrdersOverride, useDefaultFireOrders,
            recordPolicyTrace ? &trace : nullptr, &tieBreak);
        res.needsMainThreadEval = w.m_workerNeedsMainThread;
        if (!res.needsMainThreadEval)
        {
            res.workUsed = std::max<std::int64_t>(0, startWork - w.m_workerOwnedWork);
            res.evalsUsed = w.m_evals;
            res.prunedUsed = w.m_pruned;
            res.hasGeodesicProgress = tieBreak.hasGeo;
            res.geodesicProgress = tieBreak.geo;
            res.geodesicWorkUsed = tieBreak.geoWork;
            res.hasIndirectScreen = tieBreak.hasScreen;
            res.indirectScreenProgress = tieBreak.screen;
            res.indirectScreenWorkUsed = tieBreak.screenWork;
            res.policyTrace = std::move(trace);
            if (captureEconomicEval)
                res.economicEval = std::move(econEval);
            res.transportWinTargets = w.m_lastEconTrWinEntries;
            res.econConcededMask = w.m_lastEconConcededMask;
            if (w.m_fast && w.m_fast->transportMemo)
                res.transportMemoDelta = extractWorkerTransportDelta(w.m_fast->transportMemo.get());
            if (w.m_fast && w.m_fast->stockMemo)
                res.stockMemoDelta = extractWorkerStockDelta(w.m_fast->stockMemo.get());
            if (w.m_fast && w.m_fast->forwardMemo)
                res.forwardMemoDelta = extractWorkerForwardDelta(w.m_fast->forwardMemo.get());
            if (w.m_fast)
            {
                res.openSiteMemoDelta = extractWorkerOpenSiteDelta(w.m_fast.get());
                res.pathCacheDelta = extractWorkerPathDelta(w.m_fast->workerPathDelta);
            }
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
        int & outPrunedUsed,
        bool tieBreakEpochChanged) const
    {
        outScore = UnifiedTeamScore{};
        outWorkUsed = 0;
        outEvalsUsed = 0;
        outPrunedUsed = 0;
        if (res.needsMainThreadEval)
            return false;
        const bool floorUnchanged = !tieBreakEpochChanged &&
            ((currentFloor == nullptr && batchFloor == nullptr) ||
             (currentFloor != nullptr && batchFloor != nullptr &&
              currentFloor->valid == batchFloor->valid &&
              currentFloor->worstHqRank == batchFloor->worstHqRank &&
              currentFloor->worstEconomicValue == batchFloor->worstEconomicValue &&
              currentFloor->abandonedCapturePoints == batchFloor->abandonedCapturePoints &&
              currentFloor->geodesicProgress == batchFloor->geodesicProgress &&
              currentFloor->indirectScreenProgress == batchFloor->indirectScreenProgress &&
              currentFloor->bindingPolicy == batchFloor->bindingPolicy &&
              currentFloor->bindingTargetUnit == batchFloor->bindingTargetUnit));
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
        const bool bindingChanged = !res.policyTrace.empty() &&
            (currentFloor->bindingPolicy != batchFloor->bindingPolicy ||
             currentFloor->bindingTargetUnit != batchFloor->bindingTargetUnit);
        if (bindingChanged)
            return false;
        const TerminalClass curFloorTc = std::get<0>(currentFloor->worstHqRank);
        const int curFloorPace = curFloorTc == TerminalClass::Unresolved ? 0 : std::get<1>(currentFloor->worstHqRank);
        const TerminalClass batFloorTc = std::get<0>(batchFloor->worstHqRank);
        const int batFloorPace = batFloorTc == TerminalClass::Unresolved ? 0 : std::get<1>(batchFloor->worstHqRank);
        const bool terminalFloorChanged = std::tuple{curFloorTc, curFloorPace} != std::tuple{batFloorTc, batFloorPace};
        const bool econFloorTightened = !terminalFloorChanged &&
            currentFloor->worstEconomicValue > batchFloor->worstEconomicValue;
        UnifiedTeamScore summary;
        bool hasAny = false;
        std::int64_t accWork = 0;
        bool chargedGeometry = false;
        bool chargedScreen = false;
        int accEvals = 0;
        const auto floorPrefix = currentFloor->primaryRankingKey();
        for (const auto & step : res.policyTrace)
        {
            const auto & pt = step.score;
            if (!pt.valid)
            {
                accWork += step.workDelta;
                ++accEvals;
                outScore = UnifiedTeamScore{};
                outWorkUsed = accWork;
                outEvalsUsed = accEvals;
                outPrunedUsed = 0;
                return true;
            }
            const TerminalClass ptTc = std::get<0>(pt.worstHqRank);
            const int ptPace = ptTc == TerminalClass::Unresolved ? 0 : std::get<1>(pt.worstHqRank);
            if (terminalFloorChanged)
            {
                if (std::tuple{ptTc, ptPace} < std::tuple{curFloorTc, curFloorPace})
                    return false;
            }
            if (std::tuple{ptTc, ptPace} == std::tuple{curFloorTc, curFloorPace})
            {
                if (step.hasEconGateBounds)
                {
                    if (step.gate1UpperBound < currentFloor->worstEconomicValue)
                    {
                        accWork += step.gate1WorkDelta;
                        ++accEvals;
                        outScore = UnifiedTeamScore{};
                        outWorkUsed = accWork;
                        outEvalsUsed = accEvals;
                        outPrunedUsed = 1;
                        return true;
                    }
                    if (step.gate1bUpperBound < currentFloor->worstEconomicValue)
                    {
                        accWork += step.gate1bWorkDelta;
                        ++accEvals;
                        outPrunedUsed = 1;
                        outWorkUsed = accWork;
                        outEvalsUsed = accEvals;
                        return true;
                    }
                    if (step.gate2UpperBound < currentFloor->worstEconomicValue)
                    {
                        accWork += step.gate2WorkDelta;
                        ++accEvals;
                        outScore = UnifiedTeamScore{};
                        outWorkUsed = accWork;
                        outEvalsUsed = accEvals;
                        outPrunedUsed = 1;
                        return true;
                    }
                    if (step.gate2bUpperBound < currentFloor->worstEconomicValue)
                    {
                        accWork += step.gate2bWorkDelta;
                        ++accEvals;
                        outScore = UnifiedTeamScore{};
                        outWorkUsed = accWork;
                        outEvalsUsed = accEvals;
                        outPrunedUsed = 1;
                        return true;
                    }
                    if (step.gate3aUpperBound < currentFloor->worstEconomicValue)
                    {
                        accWork += step.gate3aWorkDelta;
                        ++accEvals;
                        outScore = UnifiedTeamScore{};
                        outWorkUsed = accWork;
                        outEvalsUsed = accEvals;
                        outPrunedUsed = 1;
                        return true;
                    }
                    if (step.gate3bUpperBound < currentFloor->worstEconomicValue)
                    {
                        return false;
                    }
                }
                else if ((econFloorTightened || terminalFloorChanged) && m_static &&
                         (m_static->econBoundsExact || m_static->stockOnlyBoundExact))
                {
                    return false;
                }
            }
            if (step.prunedAtEconGate || step.testedEarlyTie || step.executePrefix == floorPrefix ||
                (step.ranDeterredEval && (econFloorTightened || terminalFloorChanged)))
            {
                return false;
            }
            accWork += step.workDelta;
            ++accEvals;
            const auto pointPrefix = pt.primaryRankingKey();
            if (pointPrefix < floorPrefix || (pointPrefix == floorPrefix &&
                currentFloor->geodesicProgress == UnifiedTeamScore::UnknownGeodesicProgress))
            {
                outScore = UnifiedTeamScore{};
                outWorkUsed = accWork;
                outEvalsUsed = accEvals;
                outPrunedUsed = 1;
                return true;
            }
            if (pointPrefix == floorPrefix)
            {
                if (tieBreakEpochChanged || !res.hasGeodesicProgress)
                    return false;
                if (!chargedGeometry)
                {
                    if (res.geodesicWorkUsed > m_work - accWork)
                        return false;
                    accWork += res.geodesicWorkUsed;
                    chargedGeometry = true;
                }
                if (res.geodesicProgress < currentFloor->geodesicProgress)
                {
                    outScore = UnifiedTeamScore{};
                    outWorkUsed = accWork;
                    outEvalsUsed = accEvals;
                    outPrunedUsed = 1;
                    return true;
                }
                if (res.geodesicProgress == currentFloor->geodesicProgress)
                {
                    if (currentFloor->indirectScreenProgress == UnifiedTeamScore::UnknownIndirectScreen)
                    {
                        outScore = UnifiedTeamScore{};
                        outWorkUsed = accWork;
                        outEvalsUsed = accEvals;
                        outPrunedUsed = 1;
                        return true;
                    }
                    if (!res.hasIndirectScreen)
                        return false;
                    if (!chargedScreen)
                    {
                        if (m_work - accWork <= 0 || res.indirectScreenWorkUsed > m_work - accWork)
                            return false;
                        accWork += res.indirectScreenWorkUsed;
                        chargedScreen = true;
                    }
                    if (res.indirectScreenProgress <= currentFloor->indirectScreenProgress)
                    {
                        outScore = UnifiedTeamScore{};
                        outWorkUsed = accWork;
                        outEvalsUsed = accEvals;
                        outPrunedUsed = 1;
                        return true;
                    }
                }
            }
            if (!hasAny || summary.strictlyBetterThan(pt))
            {
                summary = pt;
                hasAny = true;
            }
        }
        if (tieBreakEpochChanged)
            return false;
        if (hasAny && res.score.valid)
        {
            summary.geodesicProgress = res.score.geodesicProgress;
            summary.indirectScreenProgress = res.score.indirectScreenProgress;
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

    static bool transportWinTargetsEqual(
        const std::vector<UnifiedTeamEvaluator::WorkerEvalResult::TransportWinEntry> & a,
        const std::vector<UnifiedTeamEvaluator::WorkerEvalResult::TransportWinEntry> & b) noexcept
    {
        if (a.size() != b.size())
            return false;
        for (std::size_t i = 0; i < a.size(); ++i)
        {
            if (a[i].trKi != b[i].trKi || a[i].target != b[i].target || a[i].loaded != b[i].loaded)
                return false;
        }
        return true;
    }

    void UnifiedTeamEvaluator::commitWorkerTransportTargets(const WorkerEvalResult & res)
    {
        const bool nextHasConceded = !res.econConcededMask.empty();
        if (!transportWinTargetsEqual(m_committedTrWinTargets, res.transportWinTargets) ||
            m_committedConcededMask != res.econConcededMask ||
            m_hasCommittedConcededMask != nextHasConceded)
        {
            m_committedTrWinTargets = res.transportWinTargets;
            m_committedConcededMask = res.econConcededMask;
            m_hasCommittedConcededMask = nextHasConceded;
            ++m_tieBreakEpoch;
            ++m_committedStateEpoch;
        }
    }

    void UnifiedTeamEvaluator::commitLastEvalTransportTargets()
    {
        const bool nextHasConceded = !m_lastEconConcededMask.empty();
        if (!transportWinTargetsEqual(m_committedTrWinTargets, m_lastEconTrWinEntries) ||
            m_committedConcededMask != m_lastEconConcededMask ||
            m_hasCommittedConcededMask != nextHasConceded)
        {
            m_committedTrWinTargets = m_lastEconTrWinEntries;
            m_committedConcededMask = m_lastEconConcededMask;
            m_hasCommittedConcededMask = nextHasConceded;
            ++m_tieBreakEpoch;
            ++m_committedStateEpoch;
        }
    }

    std::uint64_t UnifiedTeamEvaluator::committedStateEpoch() const noexcept
    {
        return m_committedStateEpoch;
    }

    std::uint64_t UnifiedTeamEvaluator::primaryStateEpoch() const noexcept
    {
        return m_primaryEpoch;
    }

    std::uint64_t UnifiedTeamEvaluator::tieBreakStateEpoch() const noexcept
    {
        return m_tieBreakEpoch;
    }

    bool UnifiedTeamEvaluator::hasProductionFactories() const noexcept
    {
        return m_productionModel != nullptr && m_productionModel->valid() && m_static != nullptr &&
            (!m_static->friendlyFactories.empty() || !m_static->enemyFactories.empty());
    }

    void UnifiedTeamEvaluator::mergeWorkerMemoDeltas(const WorkerEvalResult & res)
    {
        if (res.needsMainThreadEval || !m_fast)
            return;
        if (res.transportMemoDelta && m_fast->transportMemo)
            mergeTransportMemoDelta(m_fast->transportMemo.get(), res.transportMemoDelta.get());
        if (res.stockMemoDelta && m_fast->stockMemo)
            mergeStockMemoDelta(m_fast->stockMemo.get(), res.stockMemoDelta.get());
        if (res.forwardMemoDelta && m_fast->forwardMemo)
            mergeForwardMemoDelta(m_fast->forwardMemo.get(), res.forwardMemoDelta.get());
        if (res.pathCacheDelta)
            mergePathCacheDelta(res.pathCacheDelta.get());
    }

    bool UnifiedTeamEvaluator::hasOpenSiteMemoCollision(const WorkerEvalResult & res) const
    {
        return !res.needsMainThreadEval && res.openSiteMemoDelta &&
               hasOpenSiteMemoCollision(m_fast.get(), res.openSiteMemoDelta.get());
    }

    std::int64_t UnifiedTeamEvaluator::openSiteMemoCollisionWork(const WorkerEvalResult & res) const
    {
        if (res.needsMainThreadEval || !res.openSiteMemoDelta)
            return 0;
        return openSiteMemoCollisionWork(m_fast.get(), res.openSiteMemoDelta.get());
    }

    void UnifiedTeamEvaluator::mergeWorkerOpenSiteMemoDelta(const WorkerEvalResult & res)
    {
        if (res.needsMainThreadEval || !m_fast || !res.openSiteMemoDelta)
            return;
        mergeOpenSiteMemoDelta(m_fast.get(), res.openSiteMemoDelta.get());
    }

    void UnifiedTeamEvaluator::setBatchFrozen(bool frozen) const
    {
        if (m_prewarmed)
            m_prewarmed->ownFireFrozenForBatch = frozen;
        setSharedPathFrozen(frozen);
        setBatchOpenSiteDedup(m_fast.get(), frozen);
    }

    void UnifiedTeamEvaluator::refreshStockBaseline(const ReplyPassEvaluation & eval)
    {
        if (!m_stockContext.valid())
            return;
        // Tuning can install prices before floor verification fails.
        ++m_stockBaselineVersion;
        ++m_primaryEpoch;
        ++m_committedStateEpoch;
        if (m_fast && m_fast->stockMemo)
            clearStockMemoState(m_fast->stockMemo.get());
        if (m_fast && m_fast->forwardMemo)
            clearForwardMemoState(m_fast->forwardMemo.get());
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
        return evaluateCore(choices, pruneFloor, economicOut, fireOrdersOverride, useDefaultFireOrders, nullptr, nullptr);
    }

    UnifiedTeamScore UnifiedTeamEvaluator::evaluateCore(
        std::span<const int> choices,
        const UnifiedTeamScore * pruneFloor,
        ReplyPassEvaluation * economicOut,
        std::span<const CombatFireOrder> fireOrdersOverride,
        bool useDefaultFireOrders,
        std::vector<WorkerEvalResult::PolicyStep> * policyTraceOut,
        WorkerTieBreakOut * tieBreakOut)
    {
        UnifiedTeamScore worstScore;
        if (tieBreakOut != nullptr)
            *tieBreakOut = WorkerTieBreakOut{};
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
        bool hasComputedScreen = false;
        std::int64_t cachedScreen = 0;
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

        std::vector<std::pair<MilliFunds, int>> localExposedRanked;
        std::vector<int> localExposed;
        auto & exposedRanked = m_fast ? m_fast->exposedRankedScratch : localExposedRanked;
        auto & exposed = m_fast ? m_fast->exposedScratch : localExposed;
        collectExposedUnitsInto(m_problem, m_local, choices, exposedRanked, exposed);

        std::vector<std::pair<TacticalReply, int>> localPolicies;
        auto & policies = m_fast ? m_fast->policiesScratch : localPolicies;
        policies.clear();
        policies.emplace_back(TacticalReply::Economic, NO_UNIT);
        for (const int uKi : exposed)
            policies.emplace_back(TacticalReply::TargetUnit, uKi);
        // A known target refutation can rule out a team before building its economic reply.
        if (pruneFloor != nullptr && pruneFloor->valid &&
            pruneFloor->bindingPolicy == TacticalReply::TargetUnit &&
            pruneFloor->bindingTargetUnit != NO_UNIT)
        {
            for (std::size_t ki = 1; ki < policies.size(); ++ki)
            {
                if (policies[ki].second == pruneFloor->bindingTargetUnit)
                {
                    std::rotate(policies.begin(), policies.begin() + static_cast<std::ptrdiff_t>(ki),
                                policies.begin() + static_cast<std::ptrdiff_t>(ki + 1));
                    break;
                }
            }
        }

        std::vector<ReplyPassEvaluation> localSeenOutcomes;
        auto & seenOutcomes = m_fast ? m_fast->seenOutcomesScratch : localSeenOutcomes;
        seenOutcomes.clear();
        PreparedReplyPassPlan sharedPrep;
        bool hasPrepared = false;
        std::vector<EvalCoreHelper::ReplayedReply> cachedReplays;
        bool hasEconomic = false;
        UnifiedTeamScore bestPolicyWorst;
        bestPolicyWorst.valid = false;
        TileSweepForwardCapture * const outerSweepCap = activeTileSweepForwardCapture();
        TileSweepForwardCapture branchSweepCap;
        TileSweepForwardCapture polBestSweepCap;
        TileSweepForwardCapture worstSweepCap;
        EvalCoreHelper::ScopedTileSweepCaptureRedirect sweepCapGuard(outerSweepCap, &branchSweepCap);
        TileSweepForwardCapture * const branchCapPtr = outerSweepCap != nullptr ? &branchSweepCap : nullptr;
        TileSweepForwardCapture * const polBestCapPtr = outerSweepCap != nullptr ? &polBestSweepCap : nullptr;

        for (std::size_t pi = 0; pi < policies.size(); ++pi)
        {
            const auto [pol, tgt] = policies[pi];
            const bool economicPolicy = pol == TacticalReply::Economic;
            if (pi > 0 && hasPrepared && pol == TacticalReply::TargetUnit &&
                EvalCoreHelper::targetUnitMatchesEconomicReply(
                    sharedPrep.resolved, tgt,
                    hasEconomic && !seenOutcomes.empty() ? &seenOutcomes.front() : nullptr))
            {
                continue;
            }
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
                    if (economicPolicy)
                        return worstScore;
                    continue;
                }
                eval = finishReplyPassPlan(sharedPrep, m_problem, m_actingBoard, economicPolicy && economicOut != nullptr);
            }
            if (!eval.valued())
                return worstScore;

            if (economicPolicy && economicOut != nullptr)
                *economicOut = eval;

            bool dupOutcome = false;
            if (!economicPolicy)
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
            if (economicPolicy)
                seenOutcomes.insert(seenOutcomes.begin(), eval);
            else
                seenOutcomes.push_back(eval);
            populateEvalSnapshot(eval);

            const VacateRetaliationResult vacRes = EvalCoreHelper::evaluateVacate(*this, eval, {});
            EvaluationProfile::Timer profile(m_evaluationProfile.get(), EvaluationProfile::Phase::F1);
            F1ScratchLease lease(m_fast ? &m_fast->primaryF1Scratch : nullptr);
            auto & f1Res = lease.result;
            fillF1RetaliationValue(f1Res, eval, vacRes.kills, vacRes.strikes, false);
            profile.finish();

            // Evaluate Execute outcome under unified single-owner ledger.
            if (branchCapPtr != nullptr)
                branchSweepCap = TileSweepForwardCapture{};
            EvalCoreHelper::EconGateTrace gateTrace;
            UnifiedTeamScore polScore = EvalCoreHelper::evaluateOutcome(
                *this, eval, vacRes.kills, vacRes, f1Res, {}, abandonedCapPts, 0, pruneFloor,
                workBefore, policyTraceOut != nullptr ? &gateTrace : nullptr);
            if (!polScore.valid || m_workerNeedsMainThread)
                return worstScore;
            if (branchCapPtr != nullptr)
            {
                EvalCoreHelper::populateCaptureReplyDetails(branchSweepCap, eval, vacRes, f1Res, {});
                polBestSweepCap = branchSweepCap;
            }
            const auto executePrefix = polScore.primaryRankingKey();
            bool ranDeterredEval = false;
            bool testedEarlyTie = false;
            bool tieResolutionFailed = false;
            std::vector<std::uint8_t> bestEconConcededMask;
            std::vector<WorkerEvalResult::TransportWinEntry> bestEconTrWinEntries;
            if (economicPolicy)
            {
                if (m_fast && m_fast->overmatch.friendlyConcededMask.size() == m_unitCount)
                    bestEconConcededMask = m_fast->overmatch.friendlyConcededMask;
                bestEconTrWinEntries = m_lastEconTrWinEntries;
            }
            // Withdrawals can only reduce the primary rank, so a losing tie cannot become a win.
            const auto losesToFloorBeforeDeter = [&](const UnifiedTeamScore & score) {
                if (pruneFloor == nullptr || !pruneFloor->valid)
                    return false;
                const auto pointPrefix = score.primaryRankingKey();
                const auto floorPrefix = pruneFloor->primaryRankingKey();
                if (pointPrefix != floorPrefix)
                    return pointPrefix < floorPrefix;
                if (pruneFloor->geodesicProgress == UnifiedTeamScore::UnknownGeodesicProgress)
                    return true;
                if (!economicPolicy && !hasEconGeoSnapshot)
                    return false;
                testedEarlyTie = true;
                if (economicPolicy)
                {
                    m_lastEconConcededMask.swap(bestEconConcededMask);
                    m_lastEconTrWinEntries.swap(bestEconTrWinEntries);
                }
                const auto geo = resolveGeoProgress(choices, &seenOutcomes.front(), true,
                                                    hasComputedGeo, cachedGeo, tieBreakOut);
                if (economicPolicy)
                {
                    m_lastEconConcededMask.swap(bestEconConcededMask);
                    m_lastEconTrWinEntries.swap(bestEconTrWinEntries);
                }
                if (!geo)
                {
                    tieResolutionFailed = true;
                    return true;
                }
                if (*geo != pruneFloor->geodesicProgress)
                    return *geo < pruneFloor->geodesicProgress;
                if (pruneFloor->indirectScreenProgress == UnifiedTeamScore::UnknownIndirectScreen)
                    return true;
                const auto screen = resolveIndirectScreenProgress(
                    choices, &seenOutcomes.front(), hasComputedScreen, cachedScreen, tieBreakOut);
                if (!screen)
                {
                    tieResolutionFailed = true;
                    return true;
                }
                return *screen <= pruneFloor->indirectScreenProgress;
            };
            const bool prunedBeforeDeter = losesToFloorBeforeDeter(polScore);
            if (!prunedBeforeDeter && (!eval.shots.empty() || !vacRes.strikes.empty()))
            {
                std::vector<int> allE0Shooters;
                FlatIntMap<MilliFunds> e0GainByShooter;
                for (const auto & shot : eval.shots)
                {
                    if (shot.shooterIndex < 0)
                        continue;
                    allE0Shooters.push_back(shot.shooterIndex);
                    MilliFunds targetCap = shot.targetCapital;
                    if (!m_local.ownFire && targetCap == 0 && shot.hpStepsAfter < shot.hpStepsBefore &&
                        shot.targetKnowledge >= 0 && static_cast<std::size_t>(shot.targetKnowledge) < m_local.units.size())
                    {
                        const MilliFunds tCost = m_local.units[static_cast<std::size_t>(shot.targetKnowledge)].replacementCost;
                        if (tCost > 0)
                        {
                            targetCap = combatCapitalLoss(
                                tCost, static_cast<double>(shot.hpStepsBefore), static_cast<double>(shot.hpStepsAfter));
                        }
                    }
                    MilliFunds gain = targetCap - shot.counterCapital;
                    if (shot.hpStepsAfter <= 0 && shot.targetKnowledge >= 0 &&
                        static_cast<std::size_t>(shot.targetKnowledge) < m_local.units.size())
                    {
                        checkedAdd(gain, m_local.units[static_cast<std::size_t>(shot.targetKnowledge)].loadedCargoCost);
                    }
                    if (gain > 0)
                        checkedAdd(e0GainByShooter[shot.shooterIndex], gain);
                }
                for (const auto & vs : vacRes.strikes)
                {
                    if (vs.attackerKi < 0 || vs.netGain <= 0)
                        continue;
                    allE0Shooters.push_back(vs.attackerKi);
                    checkedAdd(e0GainByShooter[vs.attackerKi], vs.netGain);
                }
                std::ranges::sort(allE0Shooters);
                allE0Shooters.erase(std::unique(allE0Shooters.begin(), allE0Shooters.end()), allE0Shooters.end());

                std::vector<int> execPunished(f1Res.deterredShooters.begin(), f1Res.deterredShooters.end());
                std::vector<int> punishedE0Shooters(f1Res.deterredShooters.begin(), f1Res.deterredShooters.end());
                punishedE0Shooters.insert(punishedE0Shooters.end(), f1Res.deterredCapShooters.begin(),
                                          f1Res.deterredCapShooters.end());
                for (const int e : allE0Shooters)
                {
                    MilliFunds punish = 0;
                    if (const auto it = f1Res.executedF1NetByShooter.find(e); it != f1Res.executedF1NetByShooter.end())
                        checkedAdd(punish, it->second);
                    if (const auto it = f1Res.deterredF1NetByShooter.find(e); it != f1Res.deterredF1NetByShooter.end())
                        checkedAdd(punish, it->second);
                    if (m_fast && static_cast<std::size_t>(e) < m_fast->overmatch.enemyOvermatchLoss.size())
                        checkedAdd(punish, m_fast->overmatch.enemyOvermatchLoss[static_cast<std::size_t>(e)]);
                    if (punish > 0)
                        punishedE0Shooters.push_back(e);
                    const auto gIt = e0GainByShooter.find(e);
                    const MilliFunds eGain = (gIt != e0GainByShooter.end()) ? gIt->second : 0;
                    if (punish > eGain)
                        execPunished.push_back(e);
                }
                std::ranges::sort(execPunished);
                execPunished.erase(std::unique(execPunished.begin(), execPunished.end()), execPunished.end());

                std::vector<int> bestDeter;
                std::vector<std::vector<int>> seenSubsets;
                seenSubsets.emplace_back();
                bool seedImproved = false;

                if (!execPunished.empty())
                {
                    if (!EvalCoreHelper::tryDeterrenceSubset(
                            *this, eval, sharedPrep, cachedReplays, execPunished, abandonedCapPts, pruneFloor, workBefore,
                            economicPolicy, ranDeterredEval, polScore, bestEconConcededMask, bestEconTrWinEntries,
                            bestDeter, seenSubsets, seedImproved, branchCapPtr, polBestCapPtr))
                        return worstScore;
                }
                if (polScore.valid && !losesToFloorBeforeDeter(polScore) && !allE0Shooters.empty())
                {
                    if (!EvalCoreHelper::tryDeterrenceSubset(
                            *this, eval, sharedPrep, cachedReplays, allE0Shooters, abandonedCapPts, pruneFloor, workBefore,
                            economicPolicy, ranDeterredEval, polScore, bestEconConcededMask, bestEconTrWinEntries,
                            bestDeter, seenSubsets, seedImproved, branchCapPtr, polBestCapPtr))
                        return worstScore;
                }
                if (polScore.valid && !losesToFloorBeforeDeter(polScore) && !f1Res.deterredCapShooters.empty())
                {
                    std::vector<int> detCaps(f1Res.deterredCapShooters.begin(), f1Res.deterredCapShooters.end());
                    std::ranges::sort(detCaps);
                    detCaps.erase(std::unique(detCaps.begin(), detCaps.end()), detCaps.end());
                    if (!EvalCoreHelper::tryDeterrenceSubset(
                            *this, eval, sharedPrep, cachedReplays, detCaps, abandonedCapPts, pruneFloor, workBefore,
                            economicPolicy, ranDeterredEval, polScore, bestEconConcededMask, bestEconTrWinEntries,
                            bestDeter, seenSubsets, seedImproved, branchCapPtr, polBestCapPtr))
                        return worstScore;
                }
                // Two-level deterrence closure: toggle connected components and individual shooters so multi-theater attacks separate cleanly.
                if (polScore.valid && !losesToFloorBeforeDeter(polScore) && allE0Shooters.size() >= 2)
                {
                    const std::vector<std::vector<int>> comps =
                        EvalCoreHelper::buildDeterrenceComponents(allE0Shooters, eval, vacRes, f1Res);
                    for (;;)
                    {
                        bool improvedPass = false;
                        if (comps.size() >= 2)
                        {
                            for (const auto & comp : comps)
                            {
                                if (!polScore.valid || losesToFloorBeforeDeter(polScore))
                                    break;
                                const std::vector<int> trial = EvalCoreHelper::toggleDeterGroup(bestDeter, comp);
                                if (!EvalCoreHelper::tryDeterrenceSubset(
                                        *this, eval, sharedPrep, cachedReplays, trial, abandonedCapPts, pruneFloor, workBefore,
                                        economicPolicy, ranDeterredEval, polScore, bestEconConcededMask, bestEconTrWinEntries,
                                        bestDeter, seenSubsets, improvedPass, branchCapPtr, polBestCapPtr))
                                    return worstScore;
                            }
                        }
                        for (const int e : allE0Shooters)
                        {
                            if (!polScore.valid || losesToFloorBeforeDeter(polScore))
                                break;
                            const std::array<int, 1> single{e};
                            const std::vector<int> trial = EvalCoreHelper::toggleDeterGroup(bestDeter, single);
                            if (!EvalCoreHelper::tryDeterrenceSubset(
                                    *this, eval, sharedPrep, cachedReplays, trial, abandonedCapPts, pruneFloor, workBefore,
                                    economicPolicy, ranDeterredEval, polScore, bestEconConcededMask, bestEconTrWinEntries,
                                    bestDeter, seenSubsets, improvedPass, branchCapPtr, polBestCapPtr))
                                return worstScore;
                        }
                        if (!improvedPass || !polScore.valid || losesToFloorBeforeDeter(polScore))
                            break;
                    }
                }
                if (m_actingBoard.combat && !eval.shots.empty() && !m_local.orderedOpening)
                {
                    const auto & resolved = sharedPrep.resolved;
                    std::vector<EvalCoreHelper::ScoredWaveExclusions> scoredWaves;
                    const auto replanWave = [&](const ReplyPassShot & shot, const ReplyWaveExclusions & exclusions) {
                        if (!polScore.valid || losesToFloorBeforeDeter(polScore) ||
                            !EvalCoreHelper::hasReplacementShooter(resolved, eval, shot.target, exclusions) ||
                            (exclusions.reassignedShooter != NO_UNIT && !EvalCoreHelper::hasOtherReplyTarget(resolved, shot)))
                            return true;
                        if (m_work < m_replayTariff)
                            return false;
                        if (!m_productionModel)
                        {
                            const auto scored = std::ranges::find_if(scoredWaves, [&](const auto & wave) {
                                return wave.target == shot.target && wave.reassignedShooter == exclusions.reassignedShooter &&
                                    wave.reopenedTarget == exclusions.reopenedTarget &&
                                    std::ranges::equal(wave.withdrawn, exclusions.withdrawn) &&
                                    m_work - m_replayTariff > wave.workUsed;
                            });
                            if (scored != scoredWaves.end())
                            {
                                m_work -= scored->workUsed;
                                return true;
                            }
                        }
                        const auto waveWorkStart = m_work;
                        ReplyPassEvaluation alternative;
                        {
                            const int targetId = resolved.targets[shot.target].target.unitId;
                            ScopedReplyModeGuard guard(m_local, TacticalReply::TargetUnit, targetId, &m_work);
                            alternative = finishReplyPassPlan(sharedPrep, m_problem, m_actingBoard, false,
                                                              std::nullopt, exclusions);
                        }
                        if (m_workerNeedsMainThread || m_work < m_replayTariff)
                            return false;
                        if (!alternative.valued() ||
                            std::ranges::none_of(alternative.shots, [&](const ReplyPassShot & replacement) {
                                return replacement.target == shot.target &&
                                    std::ranges::none_of(eval.shots, [&](const ReplyPassShot & previous) {
                                        return previous.target == shot.target &&
                                            previous.shooterIndex == replacement.shooterIndex;
                                    });
                            }))
                            return true;
                        ranDeterredEval = true;
                        if (!EvalCoreHelper::scoreReplyBranch(
                                *this, alternative, exclusions.withdrawn, true, abandonedCapPts, pruneFloor, workBefore,
                                economicPolicy, polScore, bestEconConcededMask, bestEconTrWinEntries, nullptr, branchCapPtr,
                                polBestCapPtr))
                            return false;
                        if (polScore.valid && !m_productionModel)
                            scoredWaves.push_back({shot.target, exclusions.reassignedShooter, exclusions.reopenedTarget,
                                {exclusions.withdrawn.begin(), exclusions.withdrawn.end()}, waveWorkStart - m_work});
                        return true;
                    };
                    // A new target wave grows in the sparse reply planner without enumerating shooter subsets.
                    const auto reopenWithdrawnTargets = [&](std::span<const int> withdrawn) {
                        std::vector<std::uint8_t> reopened(resolved.entries.size(), 0);
                        for (const auto & shot : eval.shots)
                        {
                            if (reopened[shot.target] || std::ranges::find(withdrawn, shot.shooterIndex) == withdrawn.end())
                                continue;
                            reopened[shot.target] = 1;
                            if (!replanWave(shot, ReplyWaveExclusions{.withdrawn = withdrawn}))
                                return false;
                        }
                        return true;
                    };
                    if ((!execPunished.empty() && !reopenWithdrawnTargets(execPunished)) ||
                        (bestDeter != execPunished && !bestDeter.empty() && !reopenWithdrawnTargets(bestDeter)))
                        return worstScore;
                    for (const auto & shot : eval.shots)
                    {
                        if (!polScore.valid || losesToFloorBeforeDeter(polScore))
                            break;
                        if (!replanWave(shot, ReplyWaveExclusions{.withdrawn = {}, .reassignedShooter = shot.shooterIndex,
                                                                 .reopenedTarget = shot.targetKnowledge}))
                            return worstScore;
                    }
                    // Law AX: let punished or deterred direct E0 attackers try every other legal firing square; withdrawal still wins if better.
                    punishedE0Shooters.insert(punishedE0Shooters.end(), bestDeter.begin(), bestDeter.end());
                    std::ranges::sort(punishedE0Shooters);
                    punishedE0Shooters.erase(std::unique(punishedE0Shooters.begin(), punishedE0Shooters.end()),
                                             punishedE0Shooters.end());
                    if (!punishedE0Shooters.empty())
                    {
                        std::vector<ForbiddenFiringTile> acceptedForbidden;
                        std::vector<int> acceptedWithdrawn = bestDeter;
                        std::vector<int> checkedShooters;
                        for (const auto & shot : eval.shots)
                        {
                            if (!polScore.valid || losesToFloorBeforeDeter(polScore))
                                break;
                            if (shot.shooterIndex < 0 || shot.firingTile == INVALID_TILE ||
                                shot.target >= resolved.entries.size())
                                continue;
                            if (!std::ranges::binary_search(punishedE0Shooters, shot.shooterIndex) ||
                                std::ranges::find(checkedShooters, shot.shooterIndex) != checkedShooters.end())
                                continue;
                            const auto & entry = resolved.entries[shot.target];
                            const bool hasAltDirectTile = std::ranges::any_of(entry.shooterSlots, [&](const auto slot) {
                                const auto & facts = entry.pFacts->tile->shooters[slot];
                                return facts.shooterIndex == shot.shooterIndex && facts.direct &&
                                    facts.firingTiles.size() > 1;
                            });
                            if (!hasAltDirectTile)
                                continue;
                            checkedShooters.push_back(shot.shooterIndex);
                            std::vector<int> trialWithdrawn;
                            trialWithdrawn.reserve(acceptedWithdrawn.size());
                            for (const int w : acceptedWithdrawn)
                            {
                                if (w != shot.shooterIndex)
                                    trialWithdrawn.push_back(w);
                            }
                            std::vector<ForbiddenFiringTile> trialForbidden = acceptedForbidden;
                            trialForbidden.push_back(ForbiddenFiringTile{shot.shooterIndex, shot.firingTile});
                            bool shotImproved = false;
                            std::vector<ForbiddenFiringTile> bestShotForbidden;
                            for (;;)
                            {
                                if (!polScore.valid || losesToFloorBeforeDeter(polScore))
                                    break;
                                if (m_work < m_replayTariff)
                                    return worstScore;
                                ReplyPassEvaluation alternative;
                                {
                                    ScopedReplyModeGuard guard(m_local, pol, tgt, &m_work);
                                    alternative = finishReplyPassPlan(
                                        sharedPrep, m_problem, m_actingBoard, false, std::nullopt,
                                        ReplyWaveExclusions{.withdrawn = trialWithdrawn,
                                                            .forbiddenFiringTiles = trialForbidden});
                                }
                                if (m_workerNeedsMainThread || m_work < m_replayTariff)
                                    return worstScore;
                                if (!alternative.valued())
                                    break;
                                const auto altIt = std::ranges::find_if(alternative.shots, [&](const ReplyPassShot & s) {
                                    return s.shooterIndex == shot.shooterIndex;
                                });
                                if (altIt == alternative.shots.end() || altIt->firingTile == INVALID_TILE)
                                    break;
                                const ForbiddenFiringTile nextForbid{shot.shooterIndex, altIt->firingTile};
                                if (std::ranges::find(trialForbidden, nextForbid) != trialForbidden.end())
                                    break;
                                ranDeterredEval = true;
                                bool branchImproved = false;
                                if (!EvalCoreHelper::scoreReplyBranch(
                                        *this, alternative, trialWithdrawn, true, abandonedCapPts, pruneFloor, workBefore,
                                        economicPolicy, polScore, bestEconConcededMask, bestEconTrWinEntries,
                                        &branchImproved, branchCapPtr, polBestCapPtr))
                                    return worstScore;
                                if (branchImproved)
                                {
                                    shotImproved = true;
                                    bestShotForbidden = trialForbidden;
                                }
                                trialForbidden.push_back(nextForbid);
                            }
                            if (shotImproved)
                            {
                                acceptedForbidden = std::move(bestShotForbidden);
                                acceptedWithdrawn = std::move(trialWithdrawn);
                            }
                        }
                    }
                }
            }
            if (!polScore.valid || m_workerNeedsMainThread || tieResolutionFailed)
                return worstScore;

            polScore.bindingPolicy = pol;
            polScore.bindingTargetUnit = tgt;
            if (economicPolicy)
            {
                hasEconGeoSnapshot = true;
                hasEconomic = true;
                if (!bestPolicyWorst.valid || !polScore.strictlyBetterThan(bestPolicyWorst))
                {
                    bestPolicyWorst = polScore;
                    if (outerSweepCap != nullptr)
                        worstSweepCap = polBestSweepCap;
                }
                m_lastEconConcededMask = std::move(bestEconConcededMask);
                m_lastEconTrWinEntries = std::move(bestEconTrWinEntries);
            }
            else if (!bestPolicyWorst.valid || bestPolicyWorst.strictlyBetterThan(polScore))
            {
                bestPolicyWorst = polScore;
                if (outerSweepCap != nullptr)
                    worstSweepCap = polBestSweepCap;
            }

            if (policyTraceOut != nullptr)
            {
                const bool recordGate = gateTrace.hasBounds &&
                    std::get<0>(executePrefix) == std::get<0>(polScore.primaryRankingKey()) &&
                    std::get<1>(executePrefix) == std::get<1>(polScore.primaryRankingKey());
                policyTraceOut->push_back({
                    pol, tgt, std::max<std::int64_t>(0, workBefore - m_work), polScore,
                    recordGate, gateTrace.prunedAtGate,
                    gateTrace.gate1WorkDelta, gateTrace.gate2WorkDelta, gateTrace.gate2bWorkDelta,
                    gateTrace.gate3aWorkDelta,
                    gateTrace.gate1UpperBound, gateTrace.gate2UpperBound, gateTrace.gate2bUpperBound,
                    gateTrace.gate3aUpperBound, gateTrace.gate3bUpperBound,
                    executePrefix, testedEarlyTie, ranDeterredEval, gateTrace.gate1bUpperBound,
                    gateTrace.gate1bWorkDelta,
                });
            }
            if (pruneFloor != nullptr && pruneFloor->valid)
            {
                const auto pointPrefix = bestPolicyWorst.primaryRankingKey();
                const auto floorPrefix = pruneFloor->primaryRankingKey();
                if (pointPrefix < floorPrefix || (pointPrefix == floorPrefix &&
                    pruneFloor->geodesicProgress == UnifiedTeamScore::UnknownGeodesicProgress))
                {
                    ++m_pruned;
                    return worstScore;
                }
                if (pointPrefix == floorPrefix && hasEconGeoSnapshot)
                {
                    const auto geo = resolveGeoProgress(choices, &seenOutcomes.front(), hasEconGeoSnapshot,
                                                        hasComputedGeo, cachedGeo, tieBreakOut);
                    if (!geo)
                        return worstScore;
                    if (*geo < pruneFloor->geodesicProgress)
                    {
                        ++m_pruned;
                        return worstScore;
                    }
                    if (*geo == pruneFloor->geodesicProgress)
                    {
                        if (pruneFloor->indirectScreenProgress == UnifiedTeamScore::UnknownIndirectScreen)
                        {
                            ++m_pruned;
                            return worstScore;
                        }
                        const auto scr = resolveIndirectScreenProgress(
                            choices, &seenOutcomes.front(), hasComputedScreen, cachedScreen, tieBreakOut);
                        if (!scr)
                            return worstScore;
                        if (*scr <= pruneFloor->indirectScreenProgress)
                        {
                            ++m_pruned;
                            return worstScore;
                        }
                    }
                }
            }
        }
        if (!hasEconomic)
            return worstScore;
        const auto geo = resolveGeoProgress(choices, &seenOutcomes.front(), hasEconGeoSnapshot,
                                            hasComputedGeo, cachedGeo, tieBreakOut);
        bestPolicyWorst.geodesicProgress = geo.value_or(UnifiedTeamScore::UnknownGeodesicProgress);
        if (geo)
        {
            const auto scr = resolveIndirectScreenProgress(
                choices, &seenOutcomes.front(), hasComputedScreen, cachedScreen, tieBreakOut);
            bestPolicyWorst.indirectScreenProgress = scr.value_or(UnifiedTeamScore::UnknownIndirectScreen);
        }
        if (outerSweepCap != nullptr)
            *outerSweepCap = std::move(worstSweepCap);
        return bestPolicyWorst;
    }

    std::optional<std::int64_t> UnifiedTeamEvaluator::resolveGeoProgress(
        std::span<const int> choices, const ReplyPassEvaluation * economicReplay, bool hasEconGeoSnapshot,
        bool & hasComputedGeo, std::int64_t & cachedGeo,
        WorkerTieBreakOut * tieBreakOut) const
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
            const auto workBefore = m_work;
            const auto geo = quoteGeodesicProgress(choices, economicReplay);
            if (tieBreakOut != nullptr)
                tieBreakOut->geoWork = workBefore - m_work;
            m_activeGeoConcededOverride = prevConceded;
            m_activeGeoTrWinOverride = prevTrWin;
            if (!geo)
                return std::nullopt;
            cachedGeo = *geo;
            hasComputedGeo = true;
            if (tieBreakOut != nullptr)
            {
                tieBreakOut->hasGeo = true;
                tieBreakOut->geo = cachedGeo;
            }
        }
        return cachedGeo;
    }

    std::optional<std::int64_t> UnifiedTeamEvaluator::resolveIndirectScreenProgress(
        std::span<const int> choices, const ReplyPassEvaluation * economicReplay,
        bool & hasComputedScreen, std::int64_t & cachedScreen,
        WorkerTieBreakOut * tieBreakOut) const
    {
        if (!hasComputedScreen)
        {
            const auto workBefore = m_work;
            const auto scr = quoteIndirectScreenProgress(choices, economicReplay);
            if (tieBreakOut != nullptr)
                tieBreakOut->screenWork = workBefore - m_work;
            if (!scr)
                return std::nullopt;
            cachedScreen = *scr;
            hasComputedScreen = true;
            if (tieBreakOut != nullptr)
            {
                tieBreakOut->hasScreen = true;
                tieBreakOut->screen = cachedScreen;
            }
        }
        return cachedScreen;
    }

    std::int64_t UnifiedTeamEvaluator::remainingWork() const
    {
        return m_work;
    }

    MilliFunds UnifiedTeamEvaluator::singleAttackerCounterUpperBound(
        const StaticCache & st, int pKi, double pHp, int attKi, MilliFunds attCost, double attHp,
        int attMinR, int attMaxR, bool ctrMelee, bool ctrRange) const
    {
        if (attCost <= 0 || attHp <= 0.0 || pHp <= 0.0)
            return 0;
        double maxCBase = 0.0;
        if (ctrMelee && attMinR <= 1 && maxWeaponBaseDamage(attKi, pKi, 1) > 0.0)
            maxCBase = std::max(maxCBase, maxWeaponBaseDamage(pKi, attKi, 1));
        if (ctrRange && attMaxR > 1)
        {
            for (int d = std::max(2, attMinR); d <= attMaxR; ++d)
            {
                if (unitCanCounterAtDistance(pKi, d) && maxWeaponBaseDamage(attKi, pKi, d) > 0.0)
                    maxCBase = std::max(maxCBase, maxWeaponBaseDamage(pKi, attKi, d));
            }
        }
        if (maxCBase <= 0.0)
            return 0;
        MilliFunds attUb = combatCapitalLoss(attCost, attHp, 0.0);
        if (st.flatDefenseValid && st.flatDefenseMinBoundValid && m_cellCount > 0 && attKi >= 0)
        {
            const auto attBase = static_cast<std::size_t>(attKi);
            if (attBase < st.flatDefenseTable.rowOffsets.size())
            {
                TerrainDefenseRule minRule = st.flatDefenseTable.at(attBase, 0);
                minRule.stars = st.minDefenseStars;
                const std::int32_t defSteps = minRule.stars < 0 ? ceilHpSteps(attHp) : 1;
                const double hit = engineShotDamage(terrainReducedDamage(minRule, maxCBase, pHp, defSteps));
                const double hpLoss = hit / FastBattleEstimate::HP_SCALE + (1.0 / ENGINE_HP_PRECISION);
                const MilliFunds tightUb = combatCapitalLoss(attCost, attHp, std::max(0.0, attHp - hpLoss));
                if (tightUb < attUb)
                    attUb = tightUb + 1;
            }
        }
        return attUb;
    }

    MilliFunds UnifiedTeamEvaluator::survivingHqCascadeValue(
        TilePoint hqTile, int ownTurn, int horizon, const PostReplyBoardState & state) const
    {
        if (hqTile == INVALID_TILE || ownTurn >= horizon || horizon <= 0)
            return 0;
        const PropertyFacts * hqProp = nullptr;
        for (const auto & p : m_properties)
        {
            if (p.x == hqTile.x && p.y == hqTile.y && p.objective == ObjectiveKind::Headquarters)
            {
                hqProp = &p;
                break;
            }
        }
        if (hqProp == nullptr || hqProp->ownerId == NO_OWNER)
            return 0;
        const Relation rel = m_knowledge.relation(hqProp->ownerId);
        if (rel == Relation::Neutral)
            return 0;
        const bool enemyOwner = (rel == Relation::Enemy);
        std::vector<TilePoint> capturedTurn0Tiles;
        if (enemyOwner && state.sourceEval != nullptr)
        {
            for (const auto & actor : state.sourceEval->actors)
            {
                if (actor.stepsAfterOwnActions <= 0 || actor.actorSlot < 0 ||
                    static_cast<std::size_t>(actor.actorSlot) >= m_problem.actors().size())
                {
                    continue;
                }
                const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                if (actor.candidateIndex < 0 ||
                    static_cast<std::size_t>(actor.candidateIndex) >= member.candidates.size())
                {
                    continue;
                }
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                if (cand.capture.has_value() && cand.capture->turnsUntilOwned <= 0 && cand.destination != INVALID_TILE)
                    capturedTurn0Tiles.push_back(cand.destination);
            }
        }
        int ownerHqs = 0;
        MilliFunds ownerPropIncome = 0;
        for (const auto & p : m_properties)
        {
            if (p.ownerId != hqProp->ownerId)
                continue;
            if (p.objective == ObjectiveKind::Headquarters)
                ++ownerHqs;
            const bool isTargetHq = (p.x == hqProp->x && p.y == hqProp->y);
            if (isTargetHq)
                continue;
            if (!capturedTurn0Tiles.empty() &&
                std::ranges::find(capturedTurn0Tiles, TilePoint{p.x, p.y}) != capturedTurn0Tiles.end())
            {
                continue;
            }
            checkedAdd(ownerPropIncome, std::max<MilliFunds>(0, toMilliFunds(p.rawIncomePerTurn)));
        }
        if (ownerHqs != 1)
            return 0;
        const auto & knownUnits = m_knowledge.units();
        MilliFunds unitCap = 0;
        for (std::size_t ki = 0; ki < m_local.units.size(); ++ki)
        {
            const auto & u = m_local.units[ki];
            if (!u.present || u.replacementCost <= 0)
                continue;
            const bool sameOwner = (ki < knownUnits.size() && knownUnits[ki].ownerId != NO_OWNER)
                ? (knownUnits[ki].ownerId == hqProp->ownerId)
                : (u.enemy == enemyOwner);
            if (!sameOwner)
                continue;
            if (ki >= state.aliveAfterReply.size() || state.aliveAfterReply[ki] == 0)
                continue;
            const double postReplyHp = ki < state.hpAfterReply.size() ? state.hpAfterReply[ki] : 0.0;
            if (postReplyHp <= 0.0)
                continue;
            // Exclude capital already lost in F0/E0 or overmatched in forwardCombat by ownTurn.
            const double survHp = postOvermatchSurvivalHpForUnit(
                static_cast<int>(ki), enemyOwner, postReplyHp, u.replacementCost, ownTurn);
            if (survHp <= 0.0)
                continue;
            checkedAdd(unitCap, combatCapitalLoss(u.replacementCost, survHp, 0.0) + u.loadedCargoCost);
        }
        const MilliFunds scaledPropCascade = scalePaybackToRelevanceHorizon(ownerPropIncome * horizon, horizon);
        return unitCap + scaledPropCascade;
    }

    std::uint64_t UnifiedTeamEvaluator::strategicTravelCacheHits() const noexcept
    {
        return m_fast ? m_fast->strategicTravelHits : 0;
    }

    std::uint64_t UnifiedTeamEvaluator::strategicTravelCacheMisses() const noexcept
    {
        return m_fast ? m_fast->strategicTravelMisses : 0;
    }

    std::uint64_t UnifiedTeamEvaluator::transportValCacheHits() const noexcept
    {
        return m_fast ? m_fast->trValHits : 0;
    }

    std::uint64_t UnifiedTeamEvaluator::transportValCacheMisses() const noexcept
    {
        return m_fast ? m_fast->trValMisses : 0;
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
                return bt.rawHp.value_or(bt.hpSteps);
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
        return computeTransportContinuationValue(eval).value_or(0);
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
