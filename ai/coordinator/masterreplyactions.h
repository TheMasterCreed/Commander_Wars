#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "ai/coordinator/masterassignmentproblem.h"
#include "ai/coordinator/replyprediction.h"

namespace Coordinator
{
    // actorSlots runs parallel to actions.
    struct MasterReplyActions
    {
        std::vector<PlanReplyAction> actions;
        std::vector<std::size_t> actorSlots;
    };

    // The replay's live actions in execution order; empty when one has no actor with a chosen candidate.
    inline std::optional<MasterReplyActions> masterReplyActions(std::span<const MasterActor> actors,
                                                                std::span<const std::int32_t> choices,
                                                                const MasterAssignmentReplayResult & replay)
    {
        MasterReplyActions result;
        result.actions.reserve(replay.ordering.order.size());
        result.actorSlots.reserve(replay.ordering.order.size());
        const std::size_t noSlot = actors.size();
        const std::size_t actionBound = static_cast<std::size_t>(std::max<std::int32_t>(0, replay.plan.actionCount()));
        std::vector<std::size_t> slotByAction(actionBound, noSlot);
        for (std::size_t slot = 0; slot < replay.actionIndices.size(); ++slot)
        {
            const std::int32_t idx = replay.actionIndices[slot];
            if (idx >= 0 && static_cast<std::size_t>(idx) < actionBound && slotByAction[static_cast<std::size_t>(idx)] == noSlot)
            {
                slotByAction[static_cast<std::size_t>(idx)] = slot;
            }
        }
        for (const std::int32_t actionIndex : replay.ordering.order)
        {
            std::size_t slot = noSlot;
            if (actionIndex >= 0 && static_cast<std::size_t>(actionIndex) < actionBound)
            {
                slot = slotByAction[static_cast<std::size_t>(actionIndex)];
            }
            else
            {
                const auto found = std::find(replay.actionIndices.begin(), replay.actionIndices.end(), actionIndex);
                if (found != replay.actionIndices.end())
                {
                    slot = static_cast<std::size_t>(found - replay.actionIndices.begin());
                }
            }
            if (slot >= actors.size() || choices[slot] == NO_CANDIDATE)
            {
                return std::nullopt;
            }
            const MasterActor & actor = actors[slot];
            result.actions.push_back(PlanReplyAction{
                .pCandidate = &actor.candidates[static_cast<std::size_t>(choices[slot])].source,
                .engineUnitId = actor.engineUnitId,
                .actionIndex = actionIndex,
            });
            result.actorSlots.push_back(slot);
        }
        return result;
    }
}
