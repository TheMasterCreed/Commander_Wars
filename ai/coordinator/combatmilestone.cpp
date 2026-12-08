#include "ai/coordinator/combatmilestone.h"

#include <QJsonArray>

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <memory>

#include "ai/coordinator/battlefieldknowledge.h"
#include "ai/coordinator/bundleassignment.h"
#include "ai/coordinator/combatterrainbuilder.h"
#include "ai/coordinator/decisiontrace.h"
#include "ai/coordinator/masterplanhandoff.h"
#include "ai/coordinator/mobilityfieldcache.h"
#include "ai/coordinator/replyfactsbuilder.h"
#include "ai/coordinator/unifiedproductionlive.h"
#include "ai/coordinator/unifiedteamsearch.h"
#include "ai/coordinator/unifiedteamvalue.h"
#include "ai/coordinator/unifiedtelemetry.h"
#include "ai/coordinator/victoryrulewatch.h"
#include "game/gamemap.h"
#include "game/gamerules.h"
#include "game/player.h"
#include "game/terrain.h"
#include "game/unit.h"

namespace Coordinator
{
    namespace
    {
        constexpr std::int64_t ACTOR_REPLAY_WEIGHT = 16;
        constexpr std::int64_t UNIT_REPLAY_WEIGHT = 8;

        std::size_t countOwnedLiveUnits(const BattlefieldKnowledge & knowledge)
        {
            std::size_t ownedUnits = 0;
            for (const auto & u : knowledge.units())
            {
                if (knowledge.relation(u.ownerId) == Relation::Own && u.hpRounded > 0)
                    ++ownedUnits;
            }
            return ownedUnits;
        }

        std::int64_t unifiedDynamicWorkBudget(std::size_t, std::size_t,
                                              std::int64_t, std::int64_t allowance)
        {
            return std::max(std::max<std::int64_t>(allowance, 0), UNIFIED_FULL_SEARCH_WORK_BUDGET);
        }

        bool publish(const MasterPlanHandoff & handoff, const ReplyPassEvaluation & replay, int changed,
                     const ReplyPassEvaluation & reference, AssignmentResult & assignment)
        {
            if (!masterPlanEquivalent(handoff.problem, reference.replay.plan, reference.replay.ordering.order,
                                      assignment.plan, assignment.executionOrder))
            {
                return false;
            }
            AssignmentResult next = assignment;
            for (const auto & actor : replay.actors)
            {
                auto it = std::find_if(next.selections.begin(), next.selections.end(),
                                       [&](const auto & s) { return s.engineUnitId == actor.engineUnitId; });
                if (it == next.selections.end() || it->candidateIndex != handoff.choices[actor.actorSlot])
                    return false;
                it->candidateIndex = actor.candidateIndex;
                it->actionIndex = actor.actionIndex;
                it->seatedValue = replay.replay.seatedValues[actor.actorSlot];
                if (actor.actorSlot == changed || actor.candidateIndex != handoff.choices[actor.actorSlot])
                    it->phase = AssignmentResult::SelectionPhase::Master;
                it->completeValues.clear();
            }
            next.plan = replay.replay.plan;
            next.executionOrder = replay.replay.ordering.order;
            assignment = std::move(next);
            return true;
        }

        // Order stealth spotters before reachable killers so mid-turn reveal replans run with killers still unmoved.
        void applyStealthSpotterOrdering(const MasterAssignmentProblem & problem,
                                         const CombatTerrain & local,
                                         ReplyPassEvaluation & team)
        {
            if (local.rememberedStealthEnemies.empty() || !team.replay.valid() || !team.replay.complete())
                return;
            for (const auto & re : local.rememberedStealthEnemies)
            {
                if (re.beliefTiles.empty())
                    continue;
                struct SpotterInfo
                {
                    std::int32_t actionIndex{NO_ACTION};
                    std::vector<TilePoint> covered;
                };
                struct KillerInfo
                {
                    std::int32_t actionIndex{NO_ACTION};
                    TilePoint origin{INVALID_TILE};
                    std::int32_t reach{0};
                };
                std::vector<SpotterInfo> spotters;
                std::vector<KillerInfo> killers;
                for (const auto & actor : team.actors)
                {
                    if (actor.actorSlot < 0 || actor.actorSlot >= static_cast<int>(problem.actors().size()))
                        continue;
                    const auto & member = problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                    if (actor.candidateIndex < 0 || actor.candidateIndex >= static_cast<int>(member.candidates.size()))
                        continue;
                    const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                    std::vector<TilePoint> covered;
                    for (const TilePoint bt : re.beliefTiles)
                    {
                        if (manhattanDistance(cand.destination, bt) <= 1)
                            covered.push_back(bt);
                    }
                    if (!covered.empty())
                        spotters.push_back({actor.actionIndex, std::move(covered)});
                    const int ki = member.knowledgeUnitIndex;
                    if (ki >= 0 && static_cast<std::size_t>(ki) < re.friendlyBaseDamage.size() &&
                        re.friendlyBaseDamage[static_cast<std::size_t>(ki)] > 0.0 &&
                        static_cast<std::size_t>(ki) < local.units.size())
                    {
                        const auto & kp = local.units[static_cast<std::size_t>(ki)];
                        const std::int32_t reach = std::max<std::int32_t>(1, kp.movement) + 1;
                        killers.push_back({actor.actionIndex, cand.origin, reach});
                    }
                }
                if (spotters.empty() || killers.empty())
                    continue;
                for (const auto & sp : spotters)
                {
                    for (const auto & kl : killers)
                    {
                        if (sp.actionIndex == kl.actionIndex)
                            continue;
                        bool killerCanReach = false;
                        for (const TilePoint bt : sp.covered)
                        {
                            if (manhattanDistance(kl.origin, bt) <= kl.reach)
                            {
                                killerCanReach = true;
                                break;
                            }
                        }
                        if (!killerCanReach || team.replay.plan.hasEdge(sp.actionIndex, kl.actionIndex))
                            continue;
                        TurnPlan trial = team.replay.plan;
                        if (trial.addEdge(sp.actionIndex, kl.actionIndex, PlanEdgeKind::Coverage))
                        {
                            const auto ord = trial.executionOrder();
                            if (ord.cycleMembers.empty() && ord.blockedByCycle.empty())
                            {
                                team.replay.plan = std::move(trial);
                                team.replay.ordering = ord;
                            }
                        }
                    }
                }
            }
        }

        void installUnifiedPhysicalTeam(const DecisionTraceIdentity & identity,
                                        const MasterAssignmentProblem & problem,
                                        const CombatTerrain & local,
                                        std::int32_t horizonTurns,
                                        const ReplyPassEvaluation & finalTeam,
                                        const PurchaseWindow & purchaseWindow,
                                        const UnifiedTeamSearchResult & search,
                                        AssignmentResult & nextAssignment,
                                        AssignmentResult & assignment,
                                        QJsonObject & unifiedReceipt,
                                        QJsonObject & result)
        {
            const auto at = purchaseBoundary(problem, local, finalTeam, purchaseWindow.unitSlots);
            const auto count = purchaseWindow.affordable(at.occupied, at.available);
            QJsonArray available;
            for (const auto & [cost, site] : purchaseWindow.sitesByCost)
            {
                if (cost <= purchaseWindow.treasury && !at.occupied.contains(site))
                    available.append(QJsonArray{site.first, site.second});
            }
            if (count == 0)
                available = {};
            const QJsonObject boundaryReceipt{{"purchaseBoundary", QJsonObject{
                {"openAffordableSites", available},
                {"spendableFunds", qint64(purchaseWindow.treasury)},
                {"affordableBuildSlots", count}}}};
            const CombatFireOrder primaryFireOrder = search.bestFireOrders.empty()
                ? CombatFireOrder{}
                : search.bestFireOrders.front();
            const auto physicalTeam = buildPhysicalTeamJson(
                identity, problem, horizonTurns, finalTeam, primaryFireOrder, boundaryReceipt);
            assignment = std::move(nextAssignment);
            QJsonArray chosen;
            for (int c : search.bestTeam)
                chosen.append(c);
            unifiedReceipt["status"] = "OPEN_TACTICAL_REFINEMENT";
            unifiedReceipt["selectedPhysicalTeam"] = physicalTeam;
            result["openTacticalHearing"] = unifiedReceipt;
            result["installed"] = true;
            result["status"] = "OPEN_TACTICAL_REFINEMENT";
            result["choices"] = chosen;
            result["executionOrder"] = physicalTeam["executionOrder"];
        }

        struct HqRankEvaluator
        {
            const HeadquartersWatch * pWatch{nullptr};
            const CombatTerrain * pTerrain{nullptr};
            const BattlefieldKnowledge * pKnowledge{nullptr};
            const MasterAssignmentProblem * pProblem{nullptr};
            const PropertyStockField * pField{nullptr};
            HqReachMemo * pReachMemo{nullptr};
            std::shared_ptr<HqReachMemo> ownedReachMemo;
            std::int64_t * pWorkLeftOverride{nullptr};

            std::optional<CombatRank> operator()(const ReplyPassEvaluation & eval) const
            {
                HqReachMemo * memo = ownedReachMemo ? ownedReachMemo.get() : pReachMemo;
                return unifiedHqRank(
                    *pWatch, *pTerrain, *pKnowledge, *pProblem, *pField, eval, memo, pWorkLeftOverride);
            }
        };

        struct HqRankWorkerFactory
        {
            const HeadquartersWatch * pWatch{nullptr};
            const CombatTerrain * pTerrain{nullptr};
            const BattlefieldKnowledge * pKnowledge{nullptr};
            const MasterAssignmentProblem * pProblem{nullptr};
            const PropertyStockField * pField{nullptr};
            const HqReachMemo * pBaseMemo{nullptr};

            UnifiedHqRankFn operator()(std::int64_t * workerWorkLeft) const
            {
                auto workerMemo = std::make_shared<HqReachMemo>(
                    pTerrain->width, pTerrain->height, pWatch->home);
                if (pBaseMemo != nullptr)
                    workerMemo->unblockedCache = pBaseMemo->unblockedCache;
                return HqRankEvaluator{
                    pWatch, pTerrain, pKnowledge, pProblem, pField, nullptr, std::move(workerMemo), workerWorkLeft};
            }
        };

        struct BuildSlotsEvaluator
        {
            const FastBuildSlots * pFastBuildSlots{nullptr};

            int operator()(const ReplyPassEvaluation & eval) const
            {
                return pFastBuildSlots->count(eval);
            }
        };

        bool allowAllCandidates(const std::vector<int> &)
        {
            return true;
        }
    }

    QJsonObject planUnifiedTurn(const DecisionTraceIdentity & identity, GameMap & map,
                                const BattlefieldKnowledge & knowledge, MobilityFieldCache & mobility,
                                const MasterPlanHandoff & handoff, const ReplyBoard & initialBoard,
                                const PropertyStockField & field, AssignmentResult & assignment,
                                std::span<const PropertyFacts> properties,
                                std::int64_t allowance,
                                ReplyFactsBuilder * replyFacts,
                                std::optional<quint32> turnLuckNonce,
                                std::span<const RememberedStealthEnemy> rememberedStealth,
                                std::int64_t * turnWorkPool,
                                bool seedTurnPoolFromDynamic,
                                DamageOracle * pSharedAverageOracle,
                                DamageOracle * pSharedLuckOracle,
                                EnemyProdRolloutCache * pEnemyProdCache)
    {
        QJsonObject result{{"schema", 1},
                           {"day", identity.day},
                           {"player", identity.playerId},
                           {"planSequence", static_cast<qint64>(identity.planSequence)},
                           {"horizon", identity.horizonTurns},
                           {"acting", true},
                           {"status", "NO_HANDOFF"},
                           {"installed", false},
                           {"planSource", "open_tactical"}};
        const auto & problem = handoff.problem;
        MobilityFieldCache::ScopedFreeze mobilityFreeze(mobility, map);
        ScopedProfileLogger profiler(std::getenv("COW_UNIFIED_PROFILE"));
        const std::size_t ownedUnits = countOwnedLiveUnits(knowledge);
        const std::size_t approxUnits = knowledge.units().size();
        const std::int64_t approxTariff = std::max<std::int64_t>(
            1, static_cast<std::int64_t>(problem.actors().size()) * ACTOR_REPLAY_WEIGHT +
                   static_cast<std::int64_t>(approxUnits) * UNIT_REPLAY_WEIGHT);
        std::int64_t localWorkPool = unifiedDynamicWorkBudget(
            ownedUnits, problem.actors().size(), approxTariff, allowance);
        if (turnWorkPool != nullptr && seedTurnPoolFromDynamic)
        {
            *turnWorkPool = unifiedDynamicWorkBudget(
                ownedUnits, problem.actors().size(), approxTariff, *turnWorkPool);
        }
        std::int64_t & unifiedWork = turnWorkPool != nullptr ? *turnWorkPool : localWorkPool;
        auto terrain = buildCombatTerrain(map, knowledge, mobility, unifiedWork, turnLuckNonce, rememberedStealth,
                                          pSharedAverageOracle, pSharedLuckOracle);
        if (!terrain)
        {
            profiler.markTerrain();
            result["status"] = "TERRAIN_UNAVAILABLE";
            return result;
        }
        auto local = std::make_shared<CombatTerrain>(*terrain);
        local->policy = TacticalReply::Economic;
        local->replyTarget = NO_UNIT;
        local->openingRecruitTarget = nullptr;
        local->orderedOpening = nullptr;
        local->friendlyBirthSites.clear();
        local->containFrom = INVALID_TILE;
        local->containShooter = NO_UNIT;
        const auto hq = buildHeadquartersWatch(map, knowledge, *local);
        local->guardedHQ = hq.home;
        local->hqVictoryRuleActive = hq.hasHqVictoryRule;
        local->firstHqVictoryRule = hq.hasFirstHqRule;
        const auto fogMode = map.getGameRules() != nullptr ? map.getGameRules()->getFogMode() : GameEnums::Fog_Off;
        local->fogOfWarActive = (fogMode != GameEnums::Fog_Off && fogMode != GameEnums::Fog_OfMist);
        local->winningEnemyHqs = hq.winningEnemyHqs;
        local->losingOwnHqs = hq.ownHqs;
        local->workLeft = &unifiedWork;
        if (replyFacts != nullptr)
        {
            for (int i = 0; i < static_cast<int>(knowledge.units().size()); ++i)
            {
                const auto & known = knowledge.units()[static_cast<std::size_t>(i)];
                const Relation rel = knowledge.relation(known.ownerId);
                if ((rel != Relation::Own && rel != Relation::Allied) ||
                    known.carrier != KnownUnit::NO_CARRIER || known.hpRounded <= 0)
                    continue;
                bool isActor = false;
                if (rel == Relation::Own)
                {
                    for (const MasterActor & m : problem.actors())
                    {
                        if (m.knowledgeUnitIndex == i)
                        {
                            isActor = true;
                            break;
                        }
                    }
                }
                if (isActor)
                    continue;
                const auto & pawn = local->units[static_cast<std::size_t>(i)];
                Unit * live = pawn.present && map.onMap(known.x, known.y) && map.getTerrain(known.x, known.y) != nullptr
                    ? map.getTerrain(known.x, known.y)->getUnit() : nullptr;
                if (live == nullptr || live->getUniqueID() != pawn.engineUnitId)
                    continue;
                const auto facts = replyFacts->factsFor(i, *live, pawn.tile);
                if (!facts || !facts->tile || facts->tile->shooters.size() != facts->shots.size())
                    continue;
                local->observedDefenders.push_back(
                    {i, pawn.engineUnitId, pawn.tile, pawn.replacementCost, facts,
                     rel == Relation::Own ? field.ourRowOf(i) : NO_STOCK_ROW});
            }
        }
        ReplyBoard actingBoard = initialBoard;
        actingBoard.combat = local;
        profiler.markTerrain();

        const std::int64_t replayTariff = std::max<std::int64_t>(
            1, static_cast<std::int64_t>(problem.actors().size()) * ACTOR_REPLAY_WEIGHT +
                   static_cast<std::int64_t>(local->units.size()) * UNIT_REPLAY_WEIGHT);
        if (turnWorkPool == nullptr)
        {
            const std::int64_t refinedPool =
                unifiedDynamicWorkBudget(ownedUnits, problem.actors().size(), replayTariff, allowance);
            unifiedWork = std::max(unifiedWork, refinedPool);
        }
        else if (seedTurnPoolFromDynamic)
        {
            const std::int64_t refinedPool =
                unifiedDynamicWorkBudget(ownedUnits, problem.actors().size(), replayTariff, *turnWorkPool);
            *turnWorkPool = std::max(*turnWorkPool, refinedPool);
        }

        PurchaseWindow purchaseWindow;
        std::optional<UnifiedProductionModel> prodModel;
        if (Player * pObserver = map.getPlayer(knowledge.observerId()))
        {
            const int limit = map.getGameRules() != nullptr ? map.getGameRules()->getUnitLimit() : 0;
            purchaseWindow.unitSlots = limit > 0
                ? std::max(0, limit - pObserver->getUnitCount())
                : std::numeric_limits<int>::max();
            purchaseWindow.treasury = toMilliFunds(std::max<qint32>(0, pObserver->getFunds()));
            std::optional<DamageOracle> localProdOracle;
            DamageOracle & prodOracle = pSharedAverageOracle != nullptr
                ? *pSharedAverageOracle
                : localProdOracle.emplace(map);
            prodOracle.ensureActionEpoch(map);
            // Reserve half of unifiedWork for repair-replacement prewarm and tactical search.
            const std::int64_t prodModelShare = unifiedWork / 2;
            std::int64_t prodModelWork = prodModelShare;
            prodModel = buildLiveUnifiedProductionModel(
                map, *pObserver, knowledge, mobility, prodOracle, properties, field, true,
                rememberedStealth, &prodModelWork, pEnemyProdCache);
            const std::int64_t prodModelUsed =
                std::max<std::int64_t>(0, prodModelShare - std::max<std::int64_t>(0, prodModelWork));
            unifiedWork = std::max<std::int64_t>(0, unifiedWork - prodModelUsed);
            if (prodModel && prodModel->valid())
            {
                for (const auto & site : prodModel->input().sites)
                {
                    if (site.owner != OwnerSign::Ours)
                        continue;
                    MilliFunds minCost = std::numeric_limits<MilliFunds>::max();
                    for (const int tIdx : site.buildableTemplateIndices)
                    {
                        if (tIdx >= 0 && tIdx < static_cast<int>(prodModel->input().templates.size()))
                            minCost = std::min(minCost, prodModel->input().templates[static_cast<std::size_t>(tIdx)].cost);
                    }
                    if (minCost < std::numeric_limits<MilliFunds>::max() && minCost > 0 && minCost <= purchaseWindow.treasury)
                        purchaseWindow.sitesByCost.emplace_back(minCost, Cell{site.tile.x, site.tile.y});
                }
                std::sort(purchaseWindow.sitesByCost.begin(), purchaseWindow.sitesByCost.end());
            }
        }
        profiler.markProd();

        std::int64_t refWork = std::max(unifiedWork, replayTariff * 2 + UNIFIED_FINAL_REPLAY_WORK_FLOOR);
        const std::int64_t refWorkStart = refWork;
        local->workLeft = &refWork;
        const auto sourceReference = evaluateReplyPassPlan(problem, handoff.choices, actingBoard);
        unifiedWork = std::max<std::int64_t>(0, unifiedWork - std::max<std::int64_t>(0, refWorkStart - refWork));
        profiler.markRef();
        if (!sourceReference.valued())
        {
            result["status"] = "REFERENCE_UNAVAILABLE";
            return result;
        }
        const std::int64_t unifiedWorkStart = unifiedWork;
        local->workLeft = &unifiedWork;
        HqReachMemo hqReachMemo(local->width, local->height, hq.home);
        // Prewarm unblocked HQ-reach fields for approaching enemies before worker dispatch so workers run lock-free.
        for (const int i : hq.approaching)
        {
            if (i < 0 || static_cast<std::size_t>(i) >= local->units.size())
                continue;
            const auto & pawn = local->units[static_cast<std::size_t>(i)];
            if (pawn.grid < 0 || static_cast<std::size_t>(pawn.grid) >= local->grids.size())
                continue;
            const auto & grid = local->grids[static_cast<std::size_t>(pawn.grid)];
            (void)hqReachMemo.getUnblocked(pawn.grid, grid, pawn.tile, pawn.movement, 1);
            (void)hqReachMemo.getUnblocked(pawn.grid, grid, pawn.tile, pawn.movement, 2);
        }
        const HqRankEvaluator hqRankFor{&hq, local.get(), &knowledge, &problem, &field, &hqReachMemo, nullptr, nullptr};
        const HqRankWorkerFactory hqRankWorkerFactory{
            &hq, local.get(), &knowledge, &problem, &field, &hqReachMemo};
        const FastBuildSlots fastBuildSlots(problem, *local, purchaseWindow);
        const BuildSlotsEvaluator buildSlotsFor{&fastBuildSlots};
        if (problem.actors().empty())
        {
            UnifiedTeamEvaluator zeroEval(
                problem, knowledge, field, properties, *local, actingBoard,
                replayTariff, unifiedWork, hqRankFor, buildSlotsFor, prodModel ? &*prodModel : nullptr);
            const UnifiedTeamScore zeroScore = zeroEval.evaluate(std::span<const int>{});
            QJsonObject receipt{
                {"mode", "UNIFIED_VALUE_OVER_TIME"},
                {"status", "EMPTY_TEAM"},
                {"baseline", unifiedScoreToJson(zeroScore)},
                {"selected", unifiedScoreToJson(zeroScore)}};
            if (zeroEval.repairReplacementBudgetExhausted())
                receipt["repairReplacementBudgetExhausted"] = true;
            result["openTacticalHearing"] = receipt;
            result["status"] = "EMPTY_TEAM";
            return result;
        }
        const auto stockProposed = handoff.stockProposal
            ? std::span<const int>(handoff.stockProposal->choices)
            : std::span<const int>{};
        const auto search = optimizeUnifiedTeam(
            problem, knowledge, field, properties, *local, actingBoard,
            handoff.choices, stockProposed, replayTariff, unifiedWork,
            hqRankFor, buildSlotsFor, allowAllCandidates, prodModel ? &*prodModel : nullptr, hqRankWorkerFactory);
        profiler.markSearch();
        QJsonObject unifiedReceipt{
            {"mode", "UNIFIED_VALUE_OVER_TIME"},
            {"winningSeed", search.winningSeed},
            {"sweeps", search.sweeps},
            {"evals", search.evals},
            {"pruned", search.pruned},
            {"pairImprovements", search.pairImprovements},
            {"workUsed", qint64(unifiedWorkStart - unifiedWork)},
            {"baseline", unifiedScoreToJson(search.baselineScore)},
            {"selected", unifiedScoreToJson(search.bestScore)}};
        if (!search.bestScore.valid)
        {
            unifiedReceipt["status"] = "UNIFIED_NO_VALID_PLAN";
            if (search.repairReplacementBudgetExhausted)
                unifiedReceipt["repairReplacementBudgetExhausted"] = true;
            result["openTacticalHearing"] = unifiedReceipt;
            result["status"] = "UNIFIED_NO_VALID_PLAN";
            return result;
        }
        std::int64_t finalWork = std::max(unifiedWork, replayTariff + UNIFIED_FINAL_REPLAY_WORK_FLOOR);
        const std::int64_t finalWorkStart = finalWork;
        local->policy = TacticalReply::Economic;
        local->replyTarget = NO_UNIT;
        local->containShooter = NO_UNIT;
        local->containFrom = INVALID_TILE;
        local->workLeft = &finalWork;
        const auto mapAtStart = map.getMapHash();
        auto finalTeam = evaluateReplyPassPlan(
            problem, search.bestTeam, actingBoard, {}, search.bestFireOrders);
        unifiedWork = std::max<std::int64_t>(0, unifiedWork - std::max<std::int64_t>(0, finalWorkStart - finalWork));
        applyStealthSpotterOrdering(problem, *local, finalTeam);
        const bool teamOk = finalTeam.valued() && finalTeam.replay.valid() && finalTeam.replay.complete();
        const auto mismatch = std::mismatch(search.bestTeam.begin(), search.bestTeam.end(), handoff.choices.begin());
        const int changedSlot = mismatch.first == search.bestTeam.end()
            ? NO_REPLY_PASS_ACTOR
            : static_cast<int>(mismatch.first - search.bestTeam.begin());
        auto nextAssignment = assignment;
        const bool mapOk = map.getMapHash() == mapAtStart;
        if (teamOk && mapOk && publish(handoff, finalTeam, changedSlot, sourceReference, nextAssignment))
        {
            installUnifiedPhysicalTeam(
                identity, problem, *local, identity.horizonTurns, finalTeam,
                purchaseWindow, search, nextAssignment, assignment, unifiedReceipt, result);
        }
        else
        {
            unifiedReceipt["status"] = mapOk ? "UNIFIED_PUBLISH_REJECTED" : "MAP_MUTATED";
            result["openTacticalHearing"] = unifiedReceipt;
            result["status"] = mapOk ? "UNIFIED_PUBLISH_REJECTED" : "MAP_MUTATED";
        }
        profiler.markFinal();
        return result;
    }
}
