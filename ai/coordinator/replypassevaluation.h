#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <vector>

#include "ai/coordinator/assignmentvaluation.h"
#include "ai/coordinator/capturedangerpricing.h"
#include "ai/coordinator/masterassignmentproblem.h"
#include "ai/coordinator/masterreplyactions.h"
#include "ai/coordinator/combatforecast.h"
#include "ai/coordinator/stockreplykeys.h"

namespace Coordinator
{
    enum class ReplyPassNoValue : std::int8_t
    {
        None,
        ReplayInvalid,
        ReplayIncomplete,
        UnownedAction,
        MissingFacts,
        UnsupportedAction,
        SelfService,
        TargetAlreadyGone,
        UnusablePlanChain,
        MissingNextShotBasis,
        KeyRejected,
        Arithmetic,
        NotEvaluated,
        MovementLimit,
    };

    inline constexpr std::array REPLY_PASS_NO_VALUE_NAMES{
        "NONE", "REPLAY_INVALID", "REPLAY_INCOMPLETE", "UNOWNED_ACTION", "MISSING_FACTS", "UNSUPPORTED_ACTION",
        "SELF_SERVICE", "TARGET_ALREADY_GONE", "UNUSABLE_PLAN_CHAIN", "MISSING_NEXT_SHOT_BASIS", "KEY_REJECTED",
        "ARITHMETIC", "NOT_EVALUATED", "MOVEMENT_LIMIT",
    };

    constexpr std::int32_t NO_REPLY_PASS_ACTOR = -1;

    struct ReplyPassTerms
    {
        MilliFunds actingSeated{0};
        MilliFunds ownCounterCorrection{0};
        MilliFunds replyCapitalLoss{0};
        MilliFunds replyCounterCapital{0};
        MilliFunds nextShotAfterReply{0};

        friend bool operator==(const ReplyPassTerms &, const ReplyPassTerms &) = default;
    };

    struct ReplyPassActor
    {
        std::int32_t actorSlot{NO_REPLY_PASS_ACTOR};
        std::int32_t engineUnitId{NO_UNIT};
        std::int32_t actionIndex{NO_ACTION};
        std::int32_t candidateIndex{NO_CANDIDATE};
        std::int32_t grantedDamage{0};
        OwnShotOutcome ownShot;
        std::int32_t dayStartSteps{0};
        std::int32_t stepsAfterOwnActions{0};
        std::int32_t stepsAfterReply{0};
        StockDeathCause destroyedBy{StockDeathCause::None};
        std::int32_t stockRow{NO_STOCK_ROW};
        ReplyPassTerms terms;
        bool repricedSurvivor{false};
        std::array<int, 2> survivorAmmo{};

        friend bool operator==(const ReplyPassActor &, const ReplyPassActor &) = default;
    };

    // Submitted defenders occupy the leading E0 target slots; later targets are observed spent units.
    struct ReplyPassShot
    {
        std::int32_t shooterIndex{NO_UNIT};
        std::size_t target{0};
        std::int32_t hpStepsBefore{0};
        std::int32_t hpStepsAfter{0};
        MilliFunds counterCapital{0};
        TilePoint firingTile{INVALID_TILE};
        double realBefore{}, realAfter{};
        MilliFunds targetCapital{};
        int targetKnowledge{NO_UNIT}, targetEngineUnitId{NO_UNIT};
        int counterWeapon{-1};

        friend bool operator==(const ReplyPassShot &, const ReplyPassShot &) = default;
    };

    // actors run in execution order; exactNonStock holds only once reason is None.
    struct ReplyPassEvaluation
    {
        ReplyPassNoValue reason{ReplyPassNoValue::NotEvaluated};
        std::int32_t actorSlot{NO_REPLY_PASS_ACTOR};
        MasterAssignmentReplayResult replay;
        std::vector<ReplyPassActor> actors;
        std::vector<ReplyPassShot> shots;
        ContinuationKey afterOwnActions;
        ContinuationKey afterReply;
        MilliFunds exactNonStock{0};
        std::int64_t pairsExamined{0};
        std::optional<OpeningRecruitFight> openingRecruitFight;
        std::vector<TilePoint> openingRecruitFiringSquares;
        std::vector<OpeningRecruitWindow> openingRecruitWindows;
        std::vector<OpeningLaneAction> servicedStockShots;
        std::vector<TilePoint> combatLocations;
        CombatEncirclement encirclement;
        std::vector<LethalFiringThreat> lethalThreats;
        CaptureChips captureChips;
        int enemyWaiting{NO_UNIT};
        FlatIntMap<int> enemyReplyHp;
        FlatIntMap<int> enemyAfterOwn;
        FlatIntMap<double> realAfterReply;

        bool valued() const
        {
            return reason == ReplyPassNoValue::None;
        }
    };

    namespace ReplyPassEvaluationDetail
    {
        constexpr ReplyPassNoValue noValueOf(StockQuoteStatus status)
        {
            switch (status)
            {
                case StockQuoteStatus::Available:
                    return ReplyPassNoValue::None;
                case StockQuoteStatus::MissingField:
                case StockQuoteStatus::MissingActionFacts:
                    return ReplyPassNoValue::MissingFacts;
                case StockQuoteStatus::UnusablePlanChain:
                    return ReplyPassNoValue::UnusablePlanChain;
                case StockQuoteStatus::ReplayFailed:
                    return ReplyPassNoValue::ReplayInvalid;
                case StockQuoteStatus::CyclicOrdering:
                    return ReplyPassNoValue::ReplayIncomplete;
                case StockQuoteStatus::UnsupportedAction:
                    return ReplyPassNoValue::UnsupportedAction;
                case StockQuoteStatus::TargetAlreadyGone:
                    break;
            }
            return ReplyPassNoValue::TargetAlreadyGone;
        }

        ReplyPassEvaluation & refuse(ReplyPassEvaluation & result, ReplyPassNoValue reason,
                                     std::int32_t actorSlot = NO_REPLY_PASS_ACTOR);

        bool servesSelf(const ActionBundle & bundle);
        std::optional<MilliFunds> checkedBooking(MilliFunds cost, std::int32_t steps);
        // valueBundle booked the isolated counter; the plan replaces it with the counter the actor really took.
        std::optional<MilliFunds> ownCounterCorrection(const CandidateBundle & candidate,
                                                       std::int32_t measuredTaken);
        std::optional<MilliFunds> checkedReplyCapitalLoss(MilliFunds cost, std::int32_t replyStart,
                                                          std::int32_t finalSteps);
        std::optional<MilliFunds> scaledNextShot(MilliFunds best, std::int32_t finalSteps, std::int32_t basis);
        std::optional<MilliFunds> checkedTermSum(const ReplyPassTerms & terms);

        // P1's net is a booked shot less a counter cost and a capture cost.
        constexpr MilliFunds ONE_ACTION_NET_TERMS = 3;
        // A booking of UNIT_HP_STEPS steps rounds within range, and three such amounts still fit one net.
        constexpr MilliFunds ONE_ACTION_AMOUNT_LIMIT =
            std::min((std::numeric_limits<MilliFunds>::max() - UNIT_HP_STEPS / 2) / UNIT_HP_STEPS,
                     std::numeric_limits<MilliFunds>::max() / ONE_ACTION_NET_TERMS);
        // Counter bookings and the shooter hp factor are sized for a unit of at most UNIT_HP_STEPS steps.
        constexpr std::int32_t ONE_ACTION_SHOOTER_HP_LIMIT = UNIT_HP_STEPS;
        // terrainDefenseBonus multiplies stars by defense per star in int and converts the scaled product back.
        constexpr std::int64_t TERRAIN_PRODUCT_MAX = std::numeric_limits<std::int32_t>::max();
        constexpr std::int64_t TERRAIN_PRODUCT_MIN = std::numeric_limits<std::int32_t>::min();
        // With the terrain product in int range, offence, defence and the classic factor stay within this magnitude.
        constexpr double TERRAIN_TERM_LIMIT =
            NEUTRAL_DEFENSE + CLASSIC_DEFENSE_CEILING - static_cast<double>(TERRAIN_PRODUCT_MIN);
        // A base, luck or counter base this small keeps base * offence * classic finite, so no NaN reaches ceilHpSteps.
        constexpr double REPLY_FACTOR_LIMIT =
            std::numeric_limits<double>::max() / (TERRAIN_TERM_LIMIT * TERRAIN_TERM_LIMIT * TERRAIN_TERM_LIMIT);

        bool actorRealHpFits(double realHp);
        bool onBoard(const TilePoint & tile, const ReplyBoard & board);
        bool replyTilesOnBoard(const CandidateBundle & candidate, const ReplyBoard & board);

        constexpr bool oneActionAmountFits(MilliFunds amount)
        {
            return amount >= -ONE_ACTION_AMOUNT_LIMIT && amount <= ONE_ACTION_AMOUNT_LIMIT;
        }

        bool replyFactorFits(double value);

        constexpr bool terrainFits(const TerrainDefenseRule & rule)
        {
            const std::int64_t product = static_cast<std::int64_t>(rule.stars) * rule.defensePerStar;
            return product >= TERRAIN_PRODUCT_MIN && product <= TERRAIN_PRODUCT_MAX;
        }

        bool shooterHpFits(const ResolvedPlanReply & resolved, std::int32_t shooterIndex);
        bool replySlotFits(const ResolvedPlanReply & resolved, const ReplySlotFacts & slot,
                           const ResolvedReplyShot & shot);
        std::optional<std::size_t> oneActionOverflowTarget(const ResolvedPlanReply & resolved);
    }

    struct CombatFireOrder
    {
        int first{NO_UNIT}, second{NO_UNIT};
        bool operator==(const CombatFireOrder &) const = default;
    };

    bool installCombatFireOrder(MasterAssignmentReplayResult & replay, CombatFireOrder order);
    void removeIncomingCombinedFireConflict(MasterAssignmentReplayResult & replay, CombatFireOrder order);
    void installCombatFireOrders(MasterAssignmentReplayResult & replay, std::span<const CombatFireOrder> orders);

    struct PreparedReplyPassPlan
    {
        ReplyPassNoValue reason{ReplyPassNoValue::NotEvaluated};
        std::int32_t actorSlot{NO_REPLY_PASS_ACTOR};
        MasterAssignmentReplayResult replay;
        MasterReplyActions owned;
        ResolvedPlanReply resolved;
        std::vector<ReplyPassActor> initialActors;
        std::vector<std::int32_t> combatStartSteps;

        bool ready() const
        {
            return reason == ReplyPassNoValue::None;
        }
    };

    PreparedReplyPassPlan prepareReplyPassPlan(const MasterAssignmentProblem & problem,
                                               std::span<const std::int32_t> choices,
                                               const ReplyBoard & board, CombatFireOrder fireOrder = {},
                                               std::span<const CombatFireOrder> extraFireOrders = {},
                                               bool copyPaths = true);

    ReplyPassEvaluation finishReplyPassPlan(const PreparedReplyPassPlan & prepared,
                                            const MasterAssignmentProblem & problem,
                                            const ReplyBoard & board,
                                            bool includeReplay = true,
                                            std::optional<std::span<const OpeningLaneShot>> fixedShots = std::nullopt,
                                            const ReplyWaveExclusions & exclusions = {});

    // Pure: the replay runs without reply prediction, so the problem's shared tally is never touched.
    ReplyPassEvaluation evaluateReplyPassPlan(const MasterAssignmentProblem & problem,
                                              std::span<const std::int32_t> choices,
                                              const ReplyBoard & board, CombatFireOrder fireOrder = {},
                                              std::span<const CombatFireOrder> extraFireOrders = {});
}