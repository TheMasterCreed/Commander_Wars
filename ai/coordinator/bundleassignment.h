#pragma once

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <vector>

#include <QString>

#include "ai/coordinator/assignmentvaluation.h"
#include "ai/coordinator/bundlebuilder.h"
#include "ai/coordinator/bundlevaluation.h"
#include "ai/coordinator/coordinatorcommon.h"
#include "ai/coordinator/decisiontrace.h"
#include "ai/coordinator/planstockvaluer.h"
#include "ai/coordinator/planidentity.h"
#include "ai/coordinator/refinementledger.h"
#include "ai/coordinator/relativestockaudit.h"
#include "ai/coordinator/replypredictionmode.h"
#include "ai/coordinator/turnplan.h"

#ifdef COW_COORDINATED_REFINEMENT_TESTING
class ArenaRelativeStockSupportAudit;
#endif

namespace Coordinator
{
    // Empty for a kind no single engine action performs.
    QString planActionIdFor(const PlanActionIds & actionIds, PlanBundleKind kind);

    struct AssignmentActor
    {
        std::int32_t knowledgeUnitIndex{NO_UNIT};
        std::int32_t engineUnitId{NO_UNIT};
        std::vector<CandidateBundle> candidates;
        // Candidates from this count on follow a unit off its tile; empty means every candidate is today's.
        std::optional<std::size_t> todayCandidates;
    };

    std::size_t todayCandidateCount(const AssignmentActor & actor);

    bool isFollowCandidate(const AssignmentActor & actor, std::size_t candidateIndex);

    std::span<const CandidateBundle> todayCandidateSpan(const AssignmentActor & actor);

    struct AssignmentInput
    {
        PlanActionIds actionIds;
        std::vector<KnownUnitLink> unitLinks;
        std::vector<AssignmentActor> actors;
        PlanStockValuer* pStockValuer{nullptr};
        DecisionTrace* pTrace{nullptr};
        bool measureTimings{false};
        std::int64_t relativeStockWorkLimit{DEFAULT_RELATIVE_STOCK_WORK_LIMIT};
        RelativeStockSchedule relativeStockSchedule{RelativeStockSchedule::Current};
        RelativeStockObserver* pRelativeStockObserver{nullptr};
        bool retainSelections{false};
        ReplyPredictionSetup replyPrediction;
    };

    MilliFunds planStockDelta(const AssignmentInput & input, const TurnPlan & plan);

    bool hasFollowCandidates(const AssignmentInput & input);

    void dropFollowCandidates(AssignmentInput & input);

    bool stockCoupled(const AssignmentInput & input, std::int32_t engineUnitId);

    struct AssignmentStats
    {
        std::int32_t assignedUnits{0};
        std::int32_t unassignedUnits{0};
        std::int32_t candidates{0};
        std::int32_t unsupportedCandidates{0};
        std::int32_t conflicts{0};
        std::int32_t overkillRejections{0};
        std::int32_t staleRejections{0};
        std::int32_t invalidActions{0};
        std::int32_t vacateConflicts{0};
        std::int32_t unorderedActions{0};
        std::int32_t settlingSweeps{0};
        std::int32_t settlingMoves{0};
        std::int32_t swapImprovements{0};
        std::int32_t clustersTotal{0};
        std::int32_t clustersEnumerated{0};
        std::int32_t clustersCapped{0};
        std::int32_t clustersSkippedStockBudget{0};
        std::int32_t enumerationStates{0};
        std::int32_t swapStates{0};
        std::int32_t replayFailures{0};
        RelativeStockStats stockPairs;
        LiveRefinementStats mixedPairs;
        RelativeStockStats stockJoints;

        friend bool operator==(const AssignmentStats &, const AssignmentStats &) = default;
    };

    enum class StockConstructionStatus : std::int8_t
    {
        NotRequested,
        Complete,
        Incomplete,
        InvalidInput,
        ArithmeticFailure,
        BudgetExhausted,
    };

    struct AssignmentResult
    {
        enum class SelectionPhase : std::int8_t
        {
            None,
            Greedy,
            Settling,
            PairRefinement,
            Cluster,
            Master,
        };

        struct CandidateCompleteValue
        {
            MilliFunds value{0};
            bool known{false};
        };

        struct Selection
        {
            std::int32_t knowledgeUnitIndex{NO_UNIT};
            std::int32_t engineUnitId{NO_UNIT};
            std::int32_t actionIndex{NO_ACTION};
            std::int32_t candidateIndex{-1};
            std::int32_t greedyCandidateIndex{-1};
            MilliFunds seatedValue{0};
            bool stockCoupled{false};
            SelectionPhase phase{SelectionPhase::None};
            std::vector<CandidateCompleteValue> completeValues;
        };

        struct PhaseTiming
        {
            std::int64_t prepareNanos{0};
            std::int64_t greedyNanos{0};
            std::int64_t settlingNanos{0};
            std::int64_t pairRefinementNanos{0};
            std::int64_t clusterNanos{0};
            std::int64_t finishPlanNanos{0};
            RelativeStockTiming stockPairs;
            RelativeStockTiming stockJoints;
        };

        TurnPlan plan;
        std::vector<std::int32_t> executionOrder;
        AssignmentStats stats;
        std::vector<Selection> selections;
        PhaseTiming phaseTiming;
        StockConstructionStatus stockConstructionStatus{StockConstructionStatus::NotRequested};
        std::int64_t stockConstructionWork{0};
        bool nonStockRefinementRolledBack{false};
    };

    QString traceSelectionPhase(AssignmentResult::SelectionPhase phase);

    KnownUnitLink linkOf(std::span<const KnownUnitLink> links, std::int32_t knowledgeUnitIndex);

    const BundleComponent* singleComponentOf(const ActionBundle & bundle);

    QString supportActionIdOf(SupportActionCode code);

    PlannedAction plannedActionFrom(const PlanActionIds & actionIds, std::span<const KnownUnitLink> links,
                                           std::int32_t engineUnitId, const CandidateBundle & candidate);

    bool isPlannableCandidate(const PlanActionIds & actionIds, std::span<const KnownUnitLink> links,
                                     const CandidateBundle & candidate);

    ReservationResult claimFor(TurnPlan & plan, std::int32_t actionIndex, const CandidateBundle & candidate,
                                      std::optional<std::int32_t> replayDamage = std::nullopt);

    ReservationResult claimOrRollback(TurnPlan & plan, std::int32_t actionIndex, const PlannedAction & action,
                                             const CandidateBundle & candidate);

    ReservationResult installCandidate(TurnPlan & plan, std::int32_t actionIndex, const PlannedAction & action,
                                              const CandidateBundle & candidate);

    void countRejection(AssignmentStats & stats, ReservationResult result);

    struct CandidateValueOrder
    {
        const std::vector<CandidateBundle>* pCandidates{nullptr};

        bool operator()(std::int32_t left, std::int32_t right) const
        {
            const std::vector<CandidateBundle> & candidates = *pCandidates;
            const CandidateBundle & leftCandidate =
                candidates[static_cast<std::size_t>(left)];
            const CandidateBundle & rightCandidate =
                candidates[static_cast<std::size_t>(right)];
            const MilliFunds leftValue =
                leftCandidate.valuation.value().economicValue;
            const MilliFunds rightValue =
                rightCandidate.valuation.value().economicValue;
            if (leftValue != rightValue)
            {
                return leftValue > rightValue;
            }
            return leftCandidate.vacatesActiveFriendlyProduction &&
                   !rightCandidate.vacatesActiveFriendlyProduction;
        }
    };

    std::vector<std::int32_t> plannableCandidateOrder(const PlanActionIds & actionIds,
                                                            std::span<const KnownUnitLink> links,
                                                            const std::vector<CandidateBundle> & candidates,
                                                            AssignmentStats & stats);

    bool replanAction(TurnPlan & plan, std::int32_t actionIndex, const PlanActionIds & actionIds,
                             std::span<const KnownUnitLink> links, const std::vector<CandidateBundle> & candidates,
                             AssignmentStats & stats, DecisionTrace* pTrace = nullptr,
                             std::int32_t* pSelectedCandidate = nullptr);

    std::vector<OccupancyEntry> planOccupancy(const TurnPlan & plan);
}
