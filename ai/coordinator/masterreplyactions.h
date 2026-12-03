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
    std::optional<MasterReplyActions> masterReplyActions(std::span<const MasterActor> actors,
                                                         std::span<const std::int32_t> choices,
                                                         const MasterAssignmentReplayResult & replay);
}
