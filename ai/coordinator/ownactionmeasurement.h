#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <vector>

#include "ai/coordinator/capturedangerdecisions.h"
#include "ai/coordinator/capturedangerpricing.h"
#include "ai/coordinator/damageoracle.h"
#include "ai/coordinator/replyfacts.h"
#include "ai/fastbattleestimate.h"

namespace Coordinator
{
    enum class StockQuoteStatus : std::int8_t
    {
        Available,
        MissingField,
        UnusablePlanChain,
        ReplayFailed,
        CyclicOrdering,
        MissingActionFacts,
        UnsupportedAction,
        TargetAlreadyGone,
    };

    struct MeasuredCounter
    {
        StockQuoteStatus status{StockQuoteStatus::Available};
        std::int32_t isolatedSteps{0};
        std::int32_t steps{0};
        bool counterScaled{false};
        double hpAfter{0};
    };

    MeasuredCounter measuredCounter(const FireFacts & fire, std::int32_t targetHp,
                                    std::int32_t actorHp, double actorRealHp);

    constexpr std::int32_t UNKNOWN_ACTION_HP = -1;

    // shooterSlots index pFacts->tile->shooters, parallel to shots.
    struct PlanReplyEntry
    {
        const ReplyFacts* pFacts{nullptr};
        std::int32_t engineUnitId{NO_UNIT};
        std::int32_t actionIndex{NO_ACTION};
        std::int32_t hpStepsBefore{0};
        TilePoint destination{INVALID_TILE};
        std::vector<std::size_t> shooterSlots;
        std::vector<TilePoint> firingTiles;
        std::vector<ResolvedReplyShot> shots;
    };

    struct OwnShotOutcome
    {
        int target{NO_UNIT};
        double attackerBefore{}, attackerAfter{}, targetBefore{}, targetAfter{};
        OwnFireReport report;
        MilliFunds targetCapital{}, counterCapital{}, targetCost{}, actorCost{};
        bool operator==(const OwnShotOutcome &) const = default;
    };

    // Every vector runs parallel to the execution-ordered actions it measured.
    struct OwnActionMeasurement
    {
        StockQuoteStatus status{StockQuoteStatus::UnusablePlanChain};
        std::vector<StockQuoteStatus> ownStatus;
        PlanChainRun chain;
        std::vector<double> hpAfterActions;
        std::vector<MeasuredCounter> counters;
        std::vector<OwnShotOutcome> ownShots;
        std::map<int,double> targetRealAfter;
        std::map<int,std::array<int, 2>> targetAmmoAfter;
        std::int32_t certainCounterUnits{0};
        std::int32_t scaledCounterUnits{0};
        std::int32_t scaledCounterSurvivalDifferences{0};
    };

    // startKnown is replyStartKnown for the action; actorRealHp is its actor's real hp at day start.
    StockQuoteStatus ownActionFacts(const PlanChainEntry & entry, double actorRealHp, bool startKnown);

    // ordered and targets run in execution order; each target's hp enters as day start and leaves after own actions.
    OwnActionMeasurement measureOwnActions(std::span<const PlanChainEntry> ordered,
                                           std::span<ReplyTargetFacts> targets);

    // Combat candidates retain the uncapped native report for their first hit; subsequent hits use remaining HP/ammo.
    OwnActionMeasurement measureCombatOwnActions(std::span<const PlanChainEntry> ordered,
                                                 std::span<ReplyTargetFacts> targets, const OwnFireAt & fireAt);

    // unitAt(index) is the occupancy unit index of the actor of ordered action index.
    template <typename UnitAt>
    PlannedOccupancy withoutOwnActionDeaths(const PlannedOccupancy & live, const PlanChainRun & chain, UnitAt && unitAt)
    {
        std::vector<std::int32_t> dead;
        for (std::size_t index = 0; index < chain.outcomes.size(); ++index)
        {
            if (chain.outcomes[index].hpSteps <= 0)
            {
                dead.push_back(unitAt(index));
            }
        }
        if (dead.empty())
        {
            return live;
        }
        return live.withoutUnits(dead);
    }

    // Every tile shooter is listed against a survivor at its day start hp; the reply prices it at the chain's hp.
    template <typename UnitAt, typename ReplyAt>
    void prepareSurvivorReplies(const PlanChainRun & chain, const PlannedOccupancy & live, UnitAt && unitAt,
                                ReplyAt && replyAt, std::span<ReplyTargetFacts> targets)
    {
        bool anyDead = false;
        for (const ActionHpOutcome & outcome : chain.outcomes)
        {
            if (outcome.hpSteps <= 0)
            {
                anyDead = true;
                break;
            }
        }
        std::optional<PlannedOccupancy> filtered;
        if (anyDead)
        {
            filtered.emplace(withoutOwnActionDeaths(live, chain, unitAt));
        }
        const PlannedOccupancy & occupancy = filtered ? *filtered : live;
        for (std::size_t index = 0; index < targets.size(); ++index)
        {
            if (targets[index].target.hp <= 0)
            {
                continue;
            }
            PlanReplyEntry & reply = replyAt(index);
            const auto & facts = *reply.pFacts;
            const std::size_t shooterCount = facts.tile->shooters.size();
            reply.shooterSlots.reserve(reply.shooterSlots.size() + shooterCount);
            reply.firingTiles.reserve(reply.firingTiles.size() + shooterCount);
            reply.shots.reserve(reply.shots.size() + shooterCount);
            targets[index].shooters.reserve(targets[index].shooters.size() + shooterCount);
            for (std::size_t shooter = 0; shooter < shooterCount; ++shooter)
            {
                const auto & source = facts.tile->shooters[shooter];
                const auto firingTile = replyFiringTile(source, occupancy);
                reply.shooterSlots.push_back(shooter);
                reply.firingTiles.push_back(firingTile);
                reply.shots.push_back(resolveReplyShot(source, facts.shots[shooter], source.dayStartHpSteps,
                                                       firingTile, reply.destination));
                targets[index].shooters.push_back(replySlotFacts(source, reply.shots.back()));
            }
        }
    }
}
