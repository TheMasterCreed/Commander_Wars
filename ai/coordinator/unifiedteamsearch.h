#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <set>
#include <span>
#include <vector>

#include <QString>

#include "ai/coordinator/unifiedteamvalue.h"
#include "ai/coordinator/unifiedthreadpool.h"

namespace Coordinator
{
    inline constexpr int UNIFIED_DIMINISHING_ACTOR_PIVOT = 50;
    inline constexpr int UNIFIED_SEARCH_BASE_EVALS = 10000;
    inline constexpr int UNIFIED_EVALS_PER_ACTOR = 1000;
    inline constexpr int UNIFIED_LARGE_ARMY_MAX_EVALS = 4500;
    inline constexpr int UNIFIED_MIN_EVALS_PER_ACTOR = 20;
    inline constexpr int UNIFIED_SEARCH_HARD_MAX_EVALS =
        UNIFIED_SEARCH_BASE_EVALS + UNIFIED_DIMINISHING_ACTOR_PIVOT * UNIFIED_EVALS_PER_ACTOR;
    inline constexpr int UNIFIED_SEARCH_MAX_EVALS = UNIFIED_SEARCH_BASE_EVALS;
    inline constexpr int UNIFIED_PAIR_PASS_EVAL_RESERVE = 400;
    inline constexpr int UNIFIED_PAIR_PASS_RESERVE_DIVISOR = 6;
    inline constexpr int UNIFIED_WORK_RESERVE_DIVISOR = 4;
    inline constexpr std::int64_t UNIFIED_PAIR_PASS_WORK_RESERVE = 60'000'000;

    // WAVE1-TEST-SHIM: retained for combatmilestone.cpp and legacy budget tests until Wave 2 removal.
    inline constexpr int unifiedDynamicEvalBudget(int actorCount)
    {
        const int clamped = std::max(0, actorCount);
        if (clamped > UNIFIED_DIMINISHING_ACTOR_PIVOT)
            return std::max(UNIFIED_LARGE_ARMY_MAX_EVALS, clamped * UNIFIED_MIN_EVALS_PER_ACTOR);
        const int scaled = UNIFIED_SEARCH_BASE_EVALS + clamped * UNIFIED_EVALS_PER_ACTOR;
        return std::min(UNIFIED_SEARCH_HARD_MAX_EVALS, scaled);
    }

    using UnifiedAllowedFn = std::function<bool(const std::vector<int> &)>;

    enum class SeedKind : std::uint8_t
    {
        StartingTeam = 0,
        StartingTeamSanitized,
        SafeStockClearFactories,
        DirectUnified,
        FactoryPriority,
        CleanStockAndWait,
        AllWait,
    };

    QString seedKindName(SeedKind kind);

    struct UnifiedTeamSearchResult
    {
        std::vector<int> bestTeam;
        std::vector<CombatFireOrder> bestFireOrders;
        UnifiedTeamScore bestScore;
        UnifiedTeamScore baselineScore;
        bool improved{false};
        bool repairReplacementBudgetExhausted{false};
        int sweeps{0};
        int evals{0};
        int pruned{0};
        int pairImprovements{0};
        SeedKind winningSeedKind{SeedKind::StartingTeam};
        // WAVE1-SHIM: kept for combatmilestone.cpp until Wave 2 consumes winningSeedKind directly.
        QString winningSeed;
    };

    int findInPlaceWaitCandidate(const MasterActor & member);
    int findInPlaceHoldOrCaptureCandidate(const MasterActor & member);
    bool unifiedCanChangeSlot(const MasterAssignmentProblem & problem, const MasterActor & member);

    std::vector<int> buildCleanStockSeed(
        const MasterAssignmentProblem & problem,
        std::span<const int> baseline,
        std::span<const int> stockProposed);

    std::vector<int> buildAllWaitSeed(
        const MasterAssignmentProblem & problem,
        std::span<const int> baseline);

    std::vector<int> buildSafeStockAndClearFactoriesSeed(
        const MasterAssignmentProblem & problem,
        const BattlefieldKnowledge & knowledge,
        std::span<const PropertyFacts> properties,
        std::span<const int> baseline,
        std::span<const int> stockProposed,
        const UnifiedTeamEvaluator & evaluator);

    std::vector<int> buildDirectUnifiedSeed(
        const MasterAssignmentProblem & problem,
        const BattlefieldKnowledge & knowledge,
        std::span<const PropertyFacts> properties,
        std::span<const int> baseline,
        const UnifiedTeamEvaluator & evaluator);

    UnifiedTeamSearchResult optimizeUnifiedTeam(
        const MasterAssignmentProblem & problem,
        const BattlefieldKnowledge & knowledge,
        const PropertyStockField & field,
        std::span<const PropertyFacts> properties,
        CombatTerrain & local,
        const ReplyBoard & actingBoard,
        std::span<const int> startingTeam,
        std::span<const int> stockProposed,
        std::int64_t replayTariff,
        std::int64_t & work,
        UnifiedHqRankFn hqRankFn,
        UnifiedBuildSlotsFn buildSlotsFn,
        UnifiedAllowedFn allowedByPrior,
        const UnifiedProductionModel * productionModel = nullptr,
        UnifiedHqRankWorkerFactory hqRankWorkerFactory = {},
        bool disableDirtyDescent = false);
}
