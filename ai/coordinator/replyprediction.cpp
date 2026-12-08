#include "ai/coordinator/replyprediction.h"

namespace Coordinator
{
    namespace ReplyPredictionDetail
    {
        ResolvedPlanReply refused(StockQuoteStatus status, std::size_t failedAction)
        {
            ResolvedPlanReply refusal;
            refusal.own.status = status;
            refusal.failedAction = failedAction;
            return refusal;
        }
    }

    PlannedOccupancy planReplyOccupancy(std::span<const PlanReplyAction> actions, const ReplyBoard & board)
    {
        std::vector<PlannedMove> moves;
        moves.reserve(actions.size());
        for (const PlanReplyAction & action : actions)
        {
            const ActionBundle & bundle = action.pCandidate->bundle;
            moves.push_back(PlannedMove{bundle.unitId, bundle.origin, bundle.destination});
        }
        return PlannedOccupancy(board.width, board.height, board.standing, moves);
    }

    ResolvedPlanReply resolvePlanReply(std::span<const PlanReplyAction> actions, const ReplyBoard & board,
                                       const OwnFireAt *fireAt, std::span<const ObservedReplyDefender> spent)
    {
        std::vector<PlanChainEntry> ordered;
        std::vector<ReplyTargetFacts> targets;
        ordered.reserve(actions.size());
        targets.reserve(actions.size());
        for (std::size_t index = 0; index < actions.size(); ++index)
        {
            const PlanReplyAction & action = actions[index];
            if (!ReplyPredictionDetail::resolvable(action))
            {
                return ReplyPredictionDetail::refused(StockQuoteStatus::MissingActionFacts, index);
            }
            const CandidateBundle & candidate = *action.pCandidate;
            const PlanChainEntry entry{&candidate.bundle, candidate.actor.hpSteps};
            // A candidate always carries its bundle, so its reply start is known.
            const StockQuoteStatus facts = ownActionFacts(entry, candidate.replyFacts->actorRealHp, true);
            if (facts != StockQuoteStatus::Available)
            {
                return ReplyPredictionDetail::refused(facts, index);
            }
            ordered.push_back(entry);
            targets.push_back(ReplyTargetFacts{.target = OneActionTarget{
                action.engineUnitId, candidate.replyFacts->actorRealHp, candidate.actor.replacementCost}});
        }
        ResolvedPlanReply resolved{.own = fireAt && *fireAt ? measureCombatOwnActions(ordered, targets, *fireAt)
                                                            : measureOwnActions(ordered, targets)};
        const OwnActionMeasurement & own = resolved.own;
        if (own.status != StockQuoteStatus::Available)
        {
            const auto failed = std::find_if(own.ownStatus.begin(), own.ownStatus.end(),
                [](StockQuoteStatus status) { return status != StockQuoteStatus::Available; });
            return ReplyPredictionDetail::refused(own.status, static_cast<std::size_t>(failed - own.ownStatus.begin()));
        }
        resolved.entries.reserve(actions.size());
        for (std::size_t index = 0; index < actions.size(); ++index)
        {
            const CandidateBundle & candidate = *actions[index].pCandidate;
            resolved.entries.push_back(PlanReplyEntry{
                .pFacts = candidate.replyFacts.get(),
                .engineUnitId = actions[index].engineUnitId,
                .actionIndex = actions[index].actionIndex,
                .hpStepsBefore = own.chain.outcomes[index].hpSteps,
                .destination = candidate.bundle.destination,
            });
        }
        for (const auto & defender : spent)
        {
            const auto *facts = defender.facts.get();
            const bool alreadyAdded = std::any_of(resolved.entries.begin(), resolved.entries.end(),
                [&](const auto & e) { return e.engineUnitId == defender.engineUnitId; });
            if (!facts || !facts->tile || facts->tile->target != defender.tile || facts->actorRealHp <= 0 ||
                facts->shots.size() != facts->tile->shooters.size() || alreadyAdded)
            {
                return ReplyPredictionDetail::refused(StockQuoteStatus::MissingActionFacts, NO_FAILED_ACTION);
            }
            targets.push_back({.target = {defender.engineUnitId, facts->actorRealHp, defender.cost}});
            resolved.entries.push_back({.pFacts = facts, .engineUnitId = defender.engineUnitId,
                .actionIndex = NO_ACTION, .hpStepsBefore = ceilHpSteps(facts->actorRealHp),
                .destination = defender.tile});
        }
        prepareSurvivorReplies(own.chain, planReplyOccupancy(actions, board),
            [&](std::size_t index) { return actions[index].pCandidate->bundle.unitId; },
            [&](std::size_t index) -> PlanReplyEntry & { return resolved.entries[index]; }, targets);
        for (std::size_t index = 0; index < actions.size(); ++index)
        {
            if (isTransportLoadBundle(actions[index].pCandidate->bundle))
            {
                resolved.entries[index].shooterSlots.clear();
                resolved.entries[index].firingTiles.clear();
                resolved.entries[index].shots.clear();
                targets[index].shooters.clear();
            }
        }
        for (const PlanReplyEntry & entry : resolved.entries)
        {
            for (const std::size_t slot : entry.shooterSlots)
            {
                const ReplyShooterFacts & shooter = entry.pFacts->tile->shooters[slot];
                resolved.startHp.emplace(shooter.shooterIndex, shooter.dayStartHpSteps);
            }
        }
        resolved.targets = std::move(targets);
        resolved.complete = true;
        return resolved;
    }

    PlanReplyRun runResolvedPlanReply(const ResolvedPlanReply & resolved)
    {
        return planReply(
            resolved.targets, resolved.own.chain.chain,
            [&](std::int32_t shooter) { return resolved.startHp.at(shooter); },
            [&](std::size_t target, std::size_t slot, std::int32_t shooterHpSteps, std::int32_t hpSteps)
            {
                const PlanReplyEntry & entry = resolved.entries[target];
                return pricedTerrainDamage(entry.pFacts->terrain, entry.shots[slot], shooterHpSteps, hpSteps);
            });
    }

    PlanReplyPrediction planReplyPrediction(const ResolvedPlanReply & resolved, const PlanReplyRun & run)
    {
        PlanReplyPrediction prediction;
        prediction.complete = resolved.complete;
        prediction.pairsExamined = run.reply.pairsExamined;
        prediction.actors.reserve(resolved.entries.size());
        for (std::size_t index = 0; index < resolved.entries.size(); ++index)
        {
            const PlanReplyEntry & entry = resolved.entries[index];
            const double hpBefore = resolved.targets[index].target.hp;
            const std::int32_t replyStart = ceilHpSteps(hpBefore);
            const ReplyOutcome & outcome = run.reply.outcomes[index];
            prediction.actors.push_back(PlanReplyActorOutcome{
                .engineUnitId = entry.engineUnitId,
                .actionIndex = entry.actionIndex,
                .hpBefore = hpBefore,
                .hpStepsBefore = entry.hpStepsBefore,
                .stepsLost = replyStart - outcome.hpSteps,
                .destroyed = replyStart > 0 && outcome.destroyed,
            });
        }
        return prediction;
    }

    PlanReplyPrediction predictPlanReply(std::span<const PlanReplyAction> actions, const ReplyBoard & board)
    {
        const ResolvedPlanReply resolved = resolvePlanReply(actions, board);
        if (!resolved.complete)
        {
            return PlanReplyPrediction{};
        }
        return planReplyPrediction(resolved, runResolvedPlanReply(resolved));
    }
}
