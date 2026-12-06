#pragma once

#include "ai/coordinator/battlefieldknowledge.h"
#include "ai/coordinator/combatforecast.h"
#include "ai/coordinator/masterassignmentproblem.h"
#include "ai/coordinator/propertyeconomics.h"
#include "ai/coordinator/propertystockfield.h"
#include "ai/coordinator/replypass.h"
#include "ai/coordinator/replypassevaluation.h"
#include <QJsonArray>
#include <QJsonObject>
#include <QScopeGuard>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <set>
#include <span>
#include <tuple>
#include <vector>

namespace Coordinator
{
    inline constexpr std::int32_t OPEN_REFINEMENT_MIN_CONTESTED_CAPTURE_HP = UNIT_HP_STEPS / 2;
    inline constexpr std::int64_t OPEN_REFINEMENT_CONTESTED_LOSS_WEIGHT = 2;
    inline constexpr std::int64_t OPEN_REFINEMENT_STOCK_OFFER = 200'000;
    inline constexpr std::size_t OPEN_REFINEMENT_MAX_SAFE_MOVES = 12;
    inline constexpr std::int32_t OPEN_REFINEMENT_MAX_VETO_ROUNDS = 4;
    inline constexpr std::int32_t OPEN_REFINEMENT_ENEMY_REPAIR_STEPS = 2;

    MilliFunds openRefinementCaptureContinuation(
        const MasterCaptureConsequence & capture, std::int32_t horizonTurns);

    struct OpenTacticalPolicySummary
    {
        bool valid{false};
        MilliFunds worstExactNonStock{std::numeric_limits<MilliFunds>::max()};
        MilliFunds worstRealizedMaterial{std::numeric_limits<MilliFunds>::max()};
        std::tuple<TerminalClass, int, int, MilliFunds> worstHqRank{
            TerminalClass::ForcedWin, std::numeric_limits<int>::max(), std::numeric_limits<int>::max(),
            std::numeric_limits<MilliFunds>::max()};
        std::int32_t actorMinHpAfterReply{UNIT_HP_STEPS};
        bool actorEverDestroyed{false};
        MilliFunds actorWorstReplyLoss{0};
        std::set<int> killedAllies;
        int economicTargetKnowledge{NO_UNIT};
        double economicTargetAfterHp{UNSET_REAL_HP};
    };

    bool openRefinementEnemyBuildingAt(const BattlefieldKnowledge & knowledge, TilePoint tile);
    std::optional<MilliFunds> openRefinementRealizedMaterial(
        const ReplyPassEvaluation & eval, const CombatTerrain & local, const BattlefieldKnowledge & knowledge);

    struct OpenCaptureInterruptInfo
    {
        bool capturesOwnHq{false};
        MilliFunds delayCredit{0};
    };

    OpenCaptureInterruptInfo openRefinementCaptureInterruptCredit(
        const BattlefieldKnowledge & knowledge, const PropertyStockField & field,
        std::span<const PropertyFacts> properties, int targetKnowledge, double targetHpAfterOwn);

    template <class HqRankFn>
    inline OpenTacticalPolicySummary evaluateOpenTacticalPolicies(
        const MasterAssignmentProblem & problem, const BattlefieldKnowledge & knowledge,
        std::span<const int> choices, CombatTerrain & local,
        const ReplyBoard & actingBoard, int focusUnitId, std::int64_t replayTariff, std::int64_t & work,
        HqRankFn hqRankFn)
    {
        OpenTacticalPolicySummary summary;
        const auto priorPolicy = local.policy;
        const int priorTarget = local.replyTarget;
        const int priorShooter = local.containShooter;
        const auto priorFrom = local.containFrom;
        const auto restore = qScopeGuard([&] {
            local.policy = priorPolicy;
            local.replyTarget = priorTarget;
            local.containShooter = priorShooter;
            local.containFrom = priorFrom;
        });
        local.containShooter = NO_UNIT;
        local.containFrom = INVALID_TILE;

        std::vector<std::pair<TacticalReply, int>> policies{
            {TacticalReply::Economic, NO_UNIT},
            {TacticalReply::InterruptCapture, NO_UNIT},
            {TacticalReply::ArmorAndInfantry, NO_UNIT},
        };
        if (focusUnitId != NO_UNIT)
            policies.emplace_back(TacticalReply::TargetUnit, focusUnitId);

        bool hasAny = false;
        for (const auto & [policy, targetId] : policies)
        {
            if (work < replayTariff) return summary;
            work -= replayTariff;
            local.policy = policy;
            local.replyTarget = targetId;
            const auto eval = evaluateReplyPassPlan(problem, choices, actingBoard);
            if (!eval.valued() || !eval.replay.valid() || !eval.replay.complete()) return summary;
            const auto realized = openRefinementRealizedMaterial(eval, local, knowledge);
            if (!realized) return summary;
            const auto rank = hqRankFn(eval);
            if (!rank) return summary;
            if (!hasAny)
            {
                summary.worstExactNonStock = eval.exactNonStock;
                summary.worstRealizedMaterial = *realized;
                summary.worstHqRank = *rank;
                hasAny = true;
            }
            else
            {
                summary.worstExactNonStock = std::min(summary.worstExactNonStock, eval.exactNonStock);
                summary.worstRealizedMaterial = std::min(summary.worstRealizedMaterial, *realized);
                if (*rank < summary.worstHqRank) summary.worstHqRank = *rank;
            }
            for (const auto & actor : eval.actors)
            {
                if (actor.stepsAfterReply <= 0) summary.killedAllies.insert(actor.engineUnitId);
                if (focusUnitId != NO_UNIT && actor.engineUnitId == focusUnitId)
                {
                    summary.actorMinHpAfterReply = std::min(summary.actorMinHpAfterReply, actor.stepsAfterReply);
                    if (actor.stepsAfterReply <= 0) summary.actorEverDestroyed = true;
                    summary.actorWorstReplyLoss = std::max(summary.actorWorstReplyLoss, actor.terms.replyCapitalLoss);
                    if (policy == TacticalReply::Economic && actor.ownShot.target != NO_UNIT)
                    {
                        summary.economicTargetKnowledge = actor.ownShot.target;
                        summary.economicTargetAfterHp = actor.ownShot.targetAfter;
                    }
                }
            }
        }
        summary.valid = hasAny;
        return summary;
    }

    bool hasOpenTacticalRefinementWork(
        const MasterAssignmentProblem & problem, const BattlefieldKnowledge & knowledge,
        const ReplyPassEvaluation & reference, std::span<const int> choices,
        std::span<const int> stockProposed);
    bool openRefinementDestinationTaken(
        const MasterAssignmentProblem & problem, std::span<const int> team, int skipSlot, TilePoint tile);
    bool openRefinementNoNewAllyDeaths(
        const std::set<int> & beforeKilled, const std::set<int> & afterKilled, int changedUnitId,
        bool changedPreviouslyDied);
}
