#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <utility>
#include <vector>

#include "ai/coordinator/candidatebundle.h"
#include "ai/coordinator/ownactionmeasurement.h"
#include "ai/coordinator/replyfacts.h"

namespace Coordinator
{
    struct PlanReplyAction
    {
        const CandidateBundle* pCandidate{nullptr};
        std::int32_t engineUnitId{NO_UNIT};
        std::int32_t actionIndex{NO_ACTION};
    };

    constexpr std::size_t NO_FAILED_ACTION = static_cast<std::size_t>(-1);

    // targets runs parallel to entries; when incomplete, own.status says why failedAction could not be measured.
    struct ResolvedPlanReply
    {
        bool complete{false};
        std::vector<PlanReplyEntry> entries;
        std::vector<ReplyTargetFacts> targets;
        OwnActionMeasurement own;
        std::map<std::int32_t, std::int32_t> startHp;
        std::size_t failedAction{NO_FAILED_ACTION};
    };

    namespace ReplyPredictionDetail
    {
        // shots runs parallel to tile->shooters, so every listed shooter needs its shot.
        inline bool resolvable(const PlanReplyAction & action)
        {
            if (action.pCandidate == nullptr || action.pCandidate->replyFacts == nullptr)
            {
                return false;
            }
            const ReplyFacts & facts = *action.pCandidate->replyFacts;
            return facts.tile != nullptr && facts.shots.size() >= facts.tile->shooters.size();
        }

        ResolvedPlanReply refused(StockQuoteStatus status, std::size_t failedAction);
    }

    // Every action moves its unit; call only once every action is resolvable.
    PlannedOccupancy planReplyOccupancy(std::span<const PlanReplyAction> actions, const ReplyBoard & board);
    // actions arrive live and in execution order; anything the own-action measurement cannot take leaves it incomplete.
    ResolvedPlanReply resolvePlanReply(std::span<const PlanReplyAction> actions, const ReplyBoard & board,
                                       const OwnFireAt *fireAt = nullptr,
                                       std::span<const ObservedReplyDefender> spent = {});
    PlanReplyRun runResolvedPlanReply(const ResolvedPlanReply & resolved);
    PlanReplyPrediction planReplyPrediction(const ResolvedPlanReply & resolved, const PlanReplyRun & run);
    PlanReplyPrediction predictPlanReply(std::span<const PlanReplyAction> actions, const ReplyBoard & board);
}
