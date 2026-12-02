#include "ai/coordinator/replypassevaluation.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace Coordinator
{
    namespace ReplyPassEvaluationDetail
    {
        ReplyPassEvaluation & refuse(ReplyPassEvaluation & result, ReplyPassNoValue reason,
                                     std::int32_t actorSlot)
        {
            result.reason = reason;
            result.actorSlot = actorSlot;
            return result;
        }

        bool servesSelf(const ActionBundle & bundle)
        {
            return std::any_of(bundle.components.begin(), bundle.components.end(), [&](const BundleComponent & part)
            {
                return part.kind == ComponentKind::Service &&
                       part.service.serviceKind == ServiceActionKind::Repair &&
                       part.service.partnerUnitId == bundle.unitId;
            });
        }

        std::optional<MilliFunds> checkedBooking(MilliFunds cost, std::int32_t steps)
        {
            if (steps < 0 ||
                !AssignmentValuationDetail::nonnegativeRoundedProductFits(cost, steps, UNIT_HP_STEPS))
            {
                return std::nullopt;
            }
            return bookDamage(cost, steps);
        }

        std::optional<MilliFunds> ownCounterCorrection(const CandidateBundle & candidate,
                                                       std::int32_t measuredTaken)
        {
            const auto & components = candidate.bundle.components;
            if (components.size() != 1 || components.front().kind != ComponentKind::Fire)
            {
                return MilliFunds{0};
            }
            const FireFacts & fire = components.front().fire;
            const bool isolatedKill = std::min(fire.damageSteps, fire.targetHpSteps) >= fire.targetHpSteps;
            const std::int32_t isolatedTaken =
                isolatedKill ? 0 : std::min(fire.counterSteps, candidate.actor.hpSteps);
            std::optional<MilliFunds> correction = checkedBooking(candidate.actor.replacementCost, isolatedTaken);
            const std::optional<MilliFunds> measured = checkedBooking(candidate.actor.replacementCost, measuredTaken);
            if (!correction || !measured || !RelativeStockDetail::checkedSubtract(*correction, *measured))
            {
                return std::nullopt;
            }
            return correction;
        }

        std::optional<MilliFunds> checkedReplyCapitalLoss(MilliFunds cost, std::int32_t replyStart,
                                                          std::int32_t finalSteps)
        {
            if (replyStart > finalSteps && !checkedBooking(cost, replyStart - finalSteps))
            {
                return std::nullopt;
            }
            return replyCapitalLoss(cost, replyStart, finalSteps);
        }

        std::optional<MilliFunds> scaledNextShot(MilliFunds best, std::int32_t finalSteps, std::int32_t basis)
        {
            if (best > std::numeric_limits<MilliFunds>::max() / finalSteps ||
                best < std::numeric_limits<MilliFunds>::lowest() / finalSteps)
            {
                return std::nullopt;
            }
            return best * finalSteps / basis;
        }

        std::optional<MilliFunds> checkedTermSum(const ReplyPassTerms & terms)
        {
            MilliFunds sum = terms.actingSeated;
            if (!RelativeStockDetail::checkedAdd(sum, terms.ownCounterCorrection) ||
                !RelativeStockDetail::checkedSubtract(sum, terms.replyCapitalLoss) ||
                !RelativeStockDetail::checkedAdd(sum, terms.replyCounterCapital) ||
                !RelativeStockDetail::checkedAdd(sum, terms.nextShotAfterReply))
            {
                return std::nullopt;
            }
            return sum;
        }

        bool actorRealHpFits(double realHp)
        {
            return std::isfinite(realHp) && realHp > 0 && realHp <= UNIT_HP_STEPS;
        }

        bool onBoard(const TilePoint & tile, const ReplyBoard & board)
        {
            return tile.x >= 0 && tile.y >= 0 && tile.x < board.width && tile.y < board.height;
        }

        bool replyTilesOnBoard(const CandidateBundle & candidate, const ReplyBoard & board)
        {
            const auto placed = [&](const TilePoint & tile) { return tile == INVALID_TILE || onBoard(tile, board); };
            const ReplyTileFacts & facts = *candidate.replyFacts->tile;
            return onBoard(candidate.bundle.destination, board) && placed(facts.target) &&
                   std::all_of(facts.shooters.begin(), facts.shooters.end(), [&](const ReplyShooterFacts & shooter)
                   {
                       return placed(shooter.tile) &&
                              std::all_of(shooter.firingTiles.begin(), shooter.firingTiles.end(), placed);
                   });
        }

        bool replyFactorFits(double value)
        {
            return std::abs(value) <= REPLY_FACTOR_LIMIT;
        }

        bool shooterHpFits(const ResolvedPlanReply & resolved, std::int32_t shooterIndex)
        {
            const auto damaged = resolved.own.chain.chain.find(shooterIndex);
            const std::int32_t hpSteps =
                damaged == resolved.own.chain.chain.end() ? resolved.startHp.at(shooterIndex) : damaged->second.after;
            return hpSteps <= ONE_ACTION_SHOOTER_HP_LIMIT;
        }

        bool replySlotFits(const ResolvedPlanReply & resolved, const ReplySlotFacts & slot,
                           const ResolvedReplyShot & shot)
        {
            return oneActionAmountFits(slot.shooterCost) && oneActionAmountFits(slot.captureCost) &&
                   shooterHpFits(resolved, slot.shooterIndex) && replyFactorFits(slot.counterRawBase) &&
                   replyFactorFits(shot.rawBase) && replyFactorFits(shot.withAmmo);
        }

        std::optional<std::size_t> oneActionOverflowTarget(const ResolvedPlanReply & resolved)
        {
            for (std::size_t index = 0; index < resolved.targets.size(); ++index)
            {
                const ReplyTargetFacts & target = resolved.targets[index];
                const PlanReplyEntry & entry = resolved.entries[index];
                bool fits = oneActionAmountFits(target.target.cost) && terrainFits(entry.pFacts->terrain) &&
                            replyFactorFits(entry.pFacts->terrain.luck);
                for (std::size_t slot = 0; fits && slot < target.shooters.size(); ++slot)
                {
                    fits = replySlotFits(resolved, target.shooters[slot], entry.shots[slot]);
                }
                if (!fits)
                {
                    return index;
                }
            }
            return std::nullopt;
        }
    }

    bool installCombatFireOrder(MasterAssignmentReplayResult & replay, CombatFireOrder order)
    {
        if (order == CombatFireOrder{})
            return true;
        int first = NO_ACTION, second = NO_ACTION;
        for (int index : replay.ordering.order)
        {
            const auto & action = replay.plan.action(index);
            if (action.unitId == order.first) first = index;
            if (action.unitId == order.second) second = index;
        }
        if (first == NO_ACTION || second == NO_ACTION || first == second)
            return false;
        const auto & a = replay.plan.action(first), & b = replay.plan.action(second);
        const auto fire = [](PlanBundleKind kind) { return kind == PlanBundleKind::Fire || kind == PlanBundleKind::MoveAndFire; };
        if (a.state == PlanActionState::Committed || b.state == PlanActionState::Committed ||
            !fire(a.kind) || !fire(b.kind) || a.targetUnitId == NO_UNIT || a.targetUnitId != b.targetUnitId)
            return false;
        for (int i = 0; i < replay.plan.edgeCount(); ++i)
            if (const auto & e = replay.plan.edge(i); e.from == first && e.to == second)
                return true;
        if (!replay.plan.addEdge(first, second, PlanEdgeKind::CombinedFire))
            return false;
        replay.ordering = replay.plan.executionOrder();
        return replay.complete();
    }

    void removeIncomingCombinedFireConflict(MasterAssignmentReplayResult & replay, CombatFireOrder order)
    {
        if (order == CombatFireOrder{})
            return;
        int first = NO_ACTION, second = NO_ACTION;
        for (int index : replay.ordering.order)
        {
            const auto & action = replay.plan.action(index);
            if (action.unitId == order.first) first = index;
            if (action.unitId == order.second) second = index;
        }
        if (first != NO_ACTION && second != NO_ACTION && first != second)
            replay.plan.removeCombinedFireEdgesBetween(first, second);
    }

    void installCombatFireOrders(MasterAssignmentReplayResult & replay, std::span<const CombatFireOrder> orders)
    {
        for (const CombatFireOrder order : orders)
        {
            MasterAssignmentReplayResult trial = replay;
            if (installCombatFireOrder(trial, order))
                replay = std::move(trial);
        }
    }

    PreparedReplyPassPlan prepareReplyPassPlan(const MasterAssignmentProblem & problem,
                                               std::span<const std::int32_t> choices,
                                               const ReplyBoard & board, CombatFireOrder fireOrder,
                                               std::span<const CombatFireOrder> extraFireOrders,
                                               bool copyPaths)
    {
        using namespace ReplyPassEvaluationDetail;
        pumpUiEventsIfDue();
        PreparedReplyPassPlan prepared;
        const auto fail = [&](ReplyPassNoValue reason, std::int32_t slot = NO_REPLY_PASS_ACTOR) -> PreparedReplyPassPlan
        {
            prepared.reason = reason;
            prepared.actorSlot = slot;
            return prepared;
        };
        prepared.replay = replayMasterAssignment(problem, choices, ReplyPredictionSetup{}, board.combat != nullptr, copyPaths);
        const MasterAssignmentReplayResult & replay = prepared.replay;
        if (!replay.valid())
        {
            return fail(ReplyPassNoValue::ReplayInvalid, replay.actorSlot);
        }
        if (!replay.complete())
        {
            return fail(ReplyPassNoValue::ReplayIncomplete);
        }
        if (board.combat != nullptr)
        {
            removeIncomingCombinedFireConflict(prepared.replay, fireOrder);
            for (const CombatFireOrder extraOrder : extraFireOrders)
                removeIncomingCombinedFireConflict(prepared.replay, extraOrder);
        }
        if (!installCombatFireOrder(prepared.replay, fireOrder))
            return fail(ReplyPassNoValue::ReplayInvalid);
        if (!extraFireOrders.empty())
            installCombatFireOrders(prepared.replay, extraFireOrders);
        std::optional<MasterReplyActions> owned = masterReplyActions(problem.actors(), choices, replay);
        if (!owned)
        {
            return fail(ReplyPassNoValue::UnownedAction);
        }
        prepared.owned = std::move(*owned);
        const std::vector<PlanReplyAction> & actions = prepared.owned.actions;
        prepared.initialActors.reserve(actions.size());
        for (std::size_t index = 0; index < actions.size(); ++index)
        {
            const std::size_t slot = prepared.owned.actorSlots[index];
            const std::int32_t actorSlot = static_cast<std::int32_t>(slot);
            const CandidateBundle & candidate = *actions[index].pCandidate;
            if (!ReplyPredictionDetail::resolvable(actions[index]) ||
                !actorRealHpFits(candidate.replyFacts->actorRealHp) || !replyTilesOnBoard(candidate, board))
            {
                return fail(ReplyPassNoValue::MissingFacts, actorSlot);
            }
            if (servesSelf(candidate.bundle))
            {
                return fail(ReplyPassNoValue::SelfService, actorSlot);
            }
            prepared.initialActors.push_back(ReplyPassActor{
                .actorSlot = actorSlot,
                .engineUnitId = actions[index].engineUnitId,
                .actionIndex = actions[index].actionIndex,
                .candidateIndex = choices[slot],
                .grantedDamage = replay.plan.action(actions[index].actionIndex).plannedDamageSteps,
                .dayStartSteps = candidate.actor.hpSteps,
                .stockRow = problem.actors()[slot].stockRow,
            });
        }
        // Pre-fire SupportSingle repair targeting ally.origin heals ally before ally acts (so fired shots use post-repair HP).
        std::vector<CandidateBundle> preRepairedCands;
        std::vector<PlanReplyAction> evalActions = actions;
        std::vector<std::uint8_t> allyPreRepaired(actions.size(), 0);
        for (std::size_t rIdx = 0; rIdx < actions.size(); ++rIdx)
        {
            const ActionBundle & rBundle = actions[rIdx].pCandidate->bundle;
            const BundleComponent * rComp = singleComponentOf(rBundle);
            if (rComp == nullptr || rComp->kind != ComponentKind::Service ||
                rComp->service.serviceKind != ServiceActionKind::SupportSingle ||
                rComp->service.repairHealSteps <= 0)
            {
                continue;
            }
            const ServiceFacts & sf = rComp->service;
            const TilePoint rDest = rBundle.destination;
            for (std::size_t aIdx = 0; aIdx < actions.size(); ++aIdx)
            {
                if (aIdx == rIdx || allyPreRepaired[aIdx] != 0)
                    continue;
                const CandidateBundle & allyCand = *actions[aIdx].pCandidate;
                const ActionBundle & allyBundle = allyCand.bundle;
                if (isTransportLoadBundle(allyBundle))
                    continue;
                const bool idMatch = sf.partnerKnowledgeIndex != NO_UNIT
                    ? (sf.partnerKnowledgeIndex == allyBundle.unitId)
                    : (sf.supportTargetTile != INVALID_TILE && sf.supportTargetTile == allyBundle.origin);
                if (!idMatch)
                    continue;
                if (sf.supportTargetTile != INVALID_TILE && sf.supportTargetTile != allyBundle.origin)
                    continue;
                if (manhattanDistance(rDest, allyBundle.origin) != 1)
                    continue;
                if (std::ranges::find(rBundle.path, allyBundle.origin) != rBundle.path.end())
                    continue;
                const double startHp = allyCand.replyFacts->actorRealHp;
                if (startHp >= static_cast<double>(UNIT_HP_STEPS))
                    continue;
                const double healedHp = std::min(
                    static_cast<double>(UNIT_HP_STEPS), startHp + static_cast<double>(sf.repairHealSteps));
                CandidateBundle repaired = allyCand;
                repaired.actor.hpSteps = ceilHpSteps(healedHp);
                auto rfCopy = std::make_shared<ReplyFacts>(*allyCand.replyFacts);
                rfCopy->actorRealHp = healedHp;
                repaired.replyFacts = std::move(rfCopy);
                if (repaired.bundle.components.size() == 1 &&
                    repaired.bundle.components.front().kind == ComponentKind::Fire)
                {
                    FireFacts & fire = repaired.bundle.components.front().fire;
                    if (board.combat != nullptr && board.combat->ownFire && !isTerrainTargetId(fire.targetUnitId))
                    {
                        fire.isolated = board.combat->ownFire(
                            repaired.bundle.unitId, repaired.bundle.destination,
                            fire.targetUnitId, healedHp, fire.targetRealHp, fire.targetAmmo);
                    }
                    else if (allyCand.actor.hpSteps > 0 && fire.isolated.damage > 0.0)
                    {
                        fire.isolated.damage = fire.isolated.damage *
                            (static_cast<double>(repaired.actor.hpSteps) / static_cast<double>(allyCand.actor.hpSteps));
                    }
                }
                preRepairedCands.push_back(std::move(repaired));
                allyPreRepaired[aIdx] = static_cast<std::uint8_t>(preRepairedCands.size());
                prepared.initialActors[aIdx].dayStartSteps = ceilHpSteps(healedHp);
                break;
            }
        }
        if (!preRepairedCands.empty())
        {
            for (std::size_t i = 0; i < actions.size(); ++i)
            {
                if (allyPreRepaired[i] != 0)
                    evalActions[i].pCandidate = &preRepairedCands[static_cast<std::size_t>(allyPreRepaired[i] - 1)];
            }
        }
        const auto observed = board.combat
            ? std::span<const ObservedReplyDefender>(board.combat->observedDefenders)
            : std::span<const ObservedReplyDefender>{};
        prepared.resolved = resolvePlanReply(
            preRepairedCands.empty() ? std::span<const PlanReplyAction>(actions)
                                     : std::span<const PlanReplyAction>(evalActions),
            board, board.combat ? &board.combat->ownFire : nullptr, observed);
        if (!preRepairedCands.empty())
        {
            // Restore persistent pFacts pointers so prepared.resolved never references local ReplyFacts copies.
            for (std::size_t i = 0; i < prepared.resolved.entries.size() && i < actions.size(); ++i)
            {
                if (allyPreRepaired[i] != 0)
                    prepared.resolved.entries[i].pFacts = actions[i].pCandidate->replyFacts.get();
            }
        }
        if (!prepared.resolved.complete)
        {
            const bool named = prepared.resolved.failedAction < prepared.initialActors.size();
            return fail(noValueOf(prepared.resolved.own.status),
                        named ? prepared.initialActors[prepared.resolved.failedAction].actorSlot : NO_REPLY_PASS_ACTOR);
        }
        if (board.combat != nullptr)
        {
            for (const auto & entry : prepared.initialActors)
            {
                const auto & cand = problem.actors()[static_cast<std::size_t>(entry.actorSlot)]
                                        .candidates[static_cast<std::size_t>(entry.candidateIndex)];
                for (const std::int32_t reqKi : cand.requiredKilledKnowledgeIndices)
                {
                    const auto it = prepared.resolved.own.chain.chain.find(reqKi);
                    if (it == prepared.resolved.own.chain.chain.end() || it->second.after > 0)
                    {
                        return fail(ReplyPassNoValue::ReplayInvalid, entry.actorSlot);
                    }
                }
            }
        }
        if (const std::optional<std::size_t> overflow = oneActionOverflowTarget(prepared.resolved))
        {
            return fail(ReplyPassNoValue::Arithmetic,
                        *overflow < prepared.initialActors.size() ? prepared.initialActors[*overflow].actorSlot : NO_REPLY_PASS_ACTOR);
        }
        prepared.reason = ReplyPassNoValue::None;
        return prepared;
    }

    ReplyPassEvaluation finishReplyPassPlan(const PreparedReplyPassPlan & prepared,
                                            const MasterAssignmentProblem & problem,
                                            const ReplyBoard & board,
                                            bool includeReplay)
    {
        using namespace ReplyPassEvaluationDetail;
        ReplyPassEvaluation result;
        if (includeReplay)
        {
            result.replay = prepared.replay;
        }
        if (!prepared.ready())
        {
            return refuse(result, prepared.reason, prepared.actorSlot);
        }
        const MasterAssignmentReplayResult & replay = prepared.replay;
        const std::vector<PlanReplyAction> & actions = prepared.owned.actions;
        const ResolvedPlanReply & resolved = prepared.resolved;
        const auto observed = board.combat
            ? std::span<const ObservedReplyDefender>(board.combat->observedDefenders)
            : std::span<const ObservedReplyDefender>{};
        result.actors = prepared.initialActors;
        if (board.combat && board.combat->policy == TacticalReply::WaitOnProperty)
            for (int i = 0; i < static_cast<int>(board.combat->units.size()); ++i)
                if (board.combat->units[i].enemy && board.combat->units[i].engineUnitId == board.combat->replyTarget)
                    result.enemyWaiting = i;
        std::vector<int> counterWeapons;
        std::optional<PlanReplyRun> projected = board.combat
            ? combatPlanReply(resolved, actions, *board.combat, result.combatLocations, result.enemyReplyHp,
                              &result.encirclement, &result.realAfterReply, &result.lethalThreats, &result.captureChips,
                              &result.openingRecruitFight, &result.openingRecruitFiringSquares, &result.openingRecruitWindows, &result.servicedStockShots, &counterWeapons)
            : std::optional<PlanReplyRun>(runResolvedPlanReply(resolved));
        if (!projected) return refuse(result, ReplyPassNoValue::MovementLimit);
        const PlanReplyRun & run = *projected;
        if (board.combat)
            for (const auto & [index, target] : resolved.own.chain.chain)
                result.enemyAfterOwn[index] = target.after;
        result.pairsExamined = run.reply.pairsExamined;
        result.shots.reserve(run.reply.shots.size());
        for (const OneActionShot & shot : run.reply.shots)
        {
            const int victim = shot.target < actions.size() ? actions[shot.target].pCandidate->bundle.unitId :
                observed[shot.target - actions.size()].knowledgeIndex;
            const int counterWeapon = counterWeapons.empty() ? -1 : counterWeapons.at(result.shots.size());
            result.shots.push_back(ReplyPassShot{run.pool[shot.shooter], shot.target, shot.hpStepsBefore,
                                                 shot.hpStepsAfter, shot.counterCost, shot.firingTile,
                                                 shot.realBefore, shot.realAfter, shot.targetCapital,
                                                 board.combat ? victim : NO_UNIT,
                                                 board.combat ? resolved.targets[shot.target].target.unitId : NO_UNIT,
                                                 counterWeapon});
        }
        for (std::size_t index = 0; index < result.actors.size(); ++index)
        {
            ReplyPassActor & entry = result.actors[index];
            const CandidateBundle & candidate = *actions[index].pCandidate;
            entry.stepsAfterOwnActions = resolved.own.chain.outcomes[index].hpSteps;
            entry.stepsAfterReply = run.reply.outcomes[index].hpSteps;
            if (board.combat)
                result.realAfterReply[problem.actors()[entry.actorSlot].knowledgeUnitIndex] =
                    run.reply.outcomes[index].hp;
            entry.destroyedBy = entry.stepsAfterOwnActions <= 0 ? StockDeathCause::OwnAction :
                                entry.stepsAfterReply <= 0 ? StockDeathCause::Reply : StockDeathCause::None;
            const std::int32_t replyStart = ceilHpSteps(resolved.targets[index].target.hp);
            const MilliFunds cost = candidate.actor.replacementCost;
            auto acting = checkedActingSeatedCandidateValue(candidate, entry.grantedDamage);
            auto correction = ownCounterCorrection(candidate, entry.dayStartSteps - entry.stepsAfterOwnActions);
            if (!resolved.own.ownShots.empty() && resolved.own.ownShots[index].target != NO_UNIT)
            {
                entry.ownShot = resolved.own.ownShots[index];
                entry.grantedDamage = ceilHpSteps(entry.ownShot.targetBefore) - ceilHpSteps(entry.ownShot.targetAfter);
                const auto & fire = candidate.bundle.components.front().fire;
                entry.ownShot.targetCost = fire.targetReplacementCost;
                entry.ownShot.actorCost = cost;
                entry.ownShot.targetCapital = combatCapitalLoss(fire.targetReplacementCost, entry.ownShot.targetBefore,
                                                               entry.ownShot.targetAfter);
                entry.ownShot.counterCapital = combatCapitalLoss(cost, entry.ownShot.attackerBefore,
                                                                entry.ownShot.attackerAfter);
                const auto base = AssignmentValuationDetail::actingStaticValue(candidate);
                // Replace both isolated whole-step bookings; reservations are a capacity check, not a second money source.
                acting = base ? AssignmentValuationDetail::checkedCapitalAdjustment(fire, *base, 0) : std::nullopt;
                correction = ownCounterCorrection(candidate, 0);
                if (!acting || !correction || !RelativeStockDetail::checkedAdd(*acting, entry.ownShot.targetCapital) ||
                    !RelativeStockDetail::checkedSubtract(*correction, entry.ownShot.counterCapital))
                    return refuse(result, ReplyPassNoValue::Arithmetic, entry.actorSlot);
            }
            const auto capital = board.combat && board.combat->ownFire ? std::optional<MilliFunds>{combatCapitalLoss(
                cost, resolved.targets[index].target.hp, run.reply.outcomes[index].hp)}
                : checkedReplyCapitalLoss(cost, replyStart, entry.stepsAfterReply);
            MilliFunds counter = 0;
            bool counted = true;
            for (const ReplyPassShot & shot : result.shots)
            {
                counted = counted && (shot.target != index ||
                                      RelativeStockDetail::checkedAdd(counter, shot.counterCapital));
            }
            if (!acting || !correction || !capital || !counted)
            {
                return refuse(result, ReplyPassNoValue::Arithmetic, entry.actorSlot);
            }
            std::optional<MilliFunds> nextShot = MilliFunds{0};
            if (entry.stepsAfterReply > 0)
            {
                // The normal destination estimate is defined at isolated HP. A rescued actor needs a new quote.
                const std::int32_t basis = hpAfterAction(candidate.bundle, entry.dayStartSteps).hpSteps;
                if (basis <= 0)
                {
                    if (!candidate.replyFacts->survivorWeapon)
                        return refuse(result, ReplyPassNoValue::MissingNextShotBasis, entry.actorSlot);
                    const auto & weapon = *candidate.replyFacts->survivorWeapon;
                    if (board.combat && !board.combat->pay(weapon.work(board.width, board.height)))
                        return refuse(result, ReplyPassNoValue::MovementLimit, entry.actorSlot);
                    auto state = survivorReplyPosition(weapon, board, actions, resolved, run, index,
                                                       result.combatLocations, result.enemyReplyHp);
                    nextShot = survivorShotValue(weapon, state, candidate.bundle.destination, candidate.movementCost,
                                                 entry.stepsAfterReply);
                    entry.repricedSurvivor = true;
                    entry.survivorAmmo = state.ammo;
                }
                else
                    nextShot = scaledNextShot(bestShot(candidate.actorNextShotsAtDestination), entry.stepsAfterReply,
                                              basis);
            }
            entry.terms = ReplyPassTerms{*acting, *correction, *capital, counter, nextShot.value_or(0)};
            const std::optional<MilliFunds> value = checkedTermSum(entry.terms);
            if (!nextShot || !value || !RelativeStockDetail::checkedAdd(result.exactNonStock, *value))
            {
                return refuse(result, ReplyPassNoValue::Arithmetic, entry.actorSlot);
            }
            if (entry.stockRow == NO_STOCK_ROW)
            {
                continue;
            }
            const PlannedAction & action = replay.plan.action(entry.actionIndex);
            const auto stock = stockReplyRow(entry.stockRow, action.destination, capturesInPlan(action.kind),
                                             entry.dayStartSteps, entry.stepsAfterOwnActions, entry.stepsAfterReply);
            if (!stock)
            {
                return refuse(result, ReplyPassNoValue::KeyRejected, entry.actorSlot);
            }
            result.afterOwnActions.push_back(stock->keys.afterOwnActions);
            result.afterReply.push_back(stock->keys.afterReply);
        }
        for (std::size_t i = 0; i < observed.size(); ++i)
        {
            const auto & defender = observed[i];
            const auto target = actions.size() + i;
            const auto & after = run.reply.outcomes[target];
            const auto before = defender.facts->actorRealHp;
            result.realAfterReply[defender.knowledgeIndex] = after.hp;
            const int start = ceilHpSteps(before);
            auto loss = board.combat->ownFire ? std::optional<MilliFunds>{combatCapitalLoss(defender.cost, before, after.hp)} :
                checkedReplyCapitalLoss(defender.cost, start, after.hpSteps);
            // Loaded cargo is only destroyed when the carrier itself dies, never on partial hits.
            if (loss && after.hpSteps <= 0 && board.combat &&
                defender.knowledgeIndex >= 0 &&
                static_cast<std::size_t>(defender.knowledgeIndex) < board.combat->units.size())
            {
                const MilliFunds cargoLoss =
                    board.combat->units[static_cast<std::size_t>(defender.knowledgeIndex)].loadedCargoCost;
                if (cargoLoss > 0 && !RelativeStockDetail::checkedAdd(*loss, cargoLoss))
                    loss = std::nullopt;
            }
            if (!loss || !RelativeStockDetail::checkedSubtract(result.exactNonStock, *loss))
                return refuse(result, ReplyPassNoValue::Arithmetic);
            for (const auto & shot : result.shots)
                if (shot.target == target && !RelativeStockDetail::checkedAdd(result.exactNonStock, shot.counterCapital))
                    return refuse(result, ReplyPassNoValue::Arithmetic);
            if (defender.stockRow != NO_STOCK_ROW)
            {
                // Observed capture carry already includes orders executed before this cut.
                const auto row = stockReplyRow(defender.stockRow, defender.tile, false, start, start, after.hpSteps);
                if (!row) return refuse(result, ReplyPassNoValue::KeyRejected);
                result.afterOwnActions.push_back(row->keys.afterOwnActions);
                result.afterReply.push_back(row->keys.afterReply);
            }
        }
        if (result.openingRecruitFight &&
           (!RelativeStockDetail::checkedAdd(result.exactNonStock, result.openingRecruitFight->stockCapitalLost) ||
            !RelativeStockDetail::checkedSubtract(result.exactNonStock, result.openingRecruitFight->recruitCapitalLost)))
            return refuse(result, ReplyPassNoValue::Arithmetic);
        std::sort(result.afterOwnActions.begin(), result.afterOwnActions.end());
        std::sort(result.afterReply.begin(), result.afterReply.end());
        result.reason = ReplyPassNoValue::None;
        return result;
    }

    ReplyPassEvaluation evaluateReplyPassPlan(const MasterAssignmentProblem & problem,
                                              std::span<const std::int32_t> choices,
                                              const ReplyBoard & board, CombatFireOrder fireOrder,
                                              std::span<const CombatFireOrder> extraFireOrders)
    {
        PreparedReplyPassPlan prepared = prepareReplyPassPlan(problem, choices, board, fireOrder, extraFireOrders);
        ReplyPassEvaluation result = finishReplyPassPlan(prepared, problem, board, false);
        result.replay = std::move(prepared.replay);
        return result;
    }
}
