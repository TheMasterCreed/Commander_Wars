#pragma once

#include "ai/coordinator/opentacticalrefinement.h"
#include "ai/coordinator/propertystockfield.h"
#include "ai/coordinator/replystockcontext.h"
#include "ai/coordinator/unifiedproduction.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <span>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace Coordinator
{
    // Exact game rules and search work budgets.
    inline constexpr MilliFunds UNIFIED_NEUTRAL_PROPERTY_INCOME = 1'000'000;
    inline constexpr std::int64_t UNIFIED_SEARCH_WORK_BUDGET = 240'000'000;
    inline constexpr std::int64_t UNIFIED_SEARCH_WORK_PER_ACTOR = 40'000'000;
    inline constexpr std::int64_t UNIFIED_FINAL_REPLAY_WORK_FLOOR = 2'000'000;
    inline constexpr std::int32_t UNIFIED_STOCK_TUNE_ROUNDS = 40;
    inline constexpr std::int32_t UNIFIED_CITY_REPAIR_STEPS = 2;
    inline constexpr std::int32_t UNIFIED_UNREACHABLE_COST = std::numeric_limits<std::int32_t>::max() / 4;
    inline constexpr std::int64_t UNIFIED_GEO_UNREACHABLE_CAP = 10'000;
    inline constexpr std::int64_t UNIFIED_GEO_UNREACHABLE_MULT = 4;
    inline constexpr std::size_t UNIFIED_OPEN_SITE_MASK_BITS = 64;
    inline constexpr double UNIFIED_HP_STEPS_DOUBLE = 10.0;

    struct UnifiedTeamScore
    {
        bool valid{false};
        std::tuple<TerminalClass, int, int, MilliFunds> worstHqRank{
            TerminalClass::ForcedLoss, std::numeric_limits<int>::min(),
            std::numeric_limits<int>::min(), std::numeric_limits<MilliFunds>::min()};
        MilliFunds worstEconomicValue{std::numeric_limits<MilliFunds>::min()};
        // Prefer preserving in-progress captures over canceling them on exact-MilliFund ties.
        std::int32_t abandonedCapturePoints{0};
        // Negative path cost sum breaks exact-MilliFund ties beyond ETA >= H.
        std::int64_t geodesicProgress{std::numeric_limits<std::int64_t>::min()};
        MilliFunds realizedMaterial{0};
        MilliFunds postReplyStock{0};
        MilliFunds forwardCoverage{0};
        MilliFunds enemyDenial{0};
        MilliFunds ownCaptureRisk{0};
        MilliFunds factoryValue{0};
        MilliFunds transportValue{0};
        int affordableBuildSlots{0};
        TacticalReply bindingPolicy{TacticalReply::Economic};
        int bindingTargetUnit{NO_UNIT};

        auto rankingKey() const
        {
            return std::tuple{std::get<0>(worstHqRank), worstEconomicValue, -abandonedCapturePoints, geodesicProgress};
        }

        bool strictlyBetterThan(const UnifiedTeamScore & other) const
        {
            if (!valid) return false;
            if (!other.valid) return true;
            return rankingKey() > other.rankingKey();
        }

        bool notBetterThan(const UnifiedTeamScore & floor) const
        {
            if (!valid || !floor.valid) return false;
            return rankingKey() <= floor.rankingKey();
        }
    };

    std::vector<PlanRowAction> buildPostReplyStockActions(
        const MasterAssignmentProblem & problem, const BattlefieldKnowledge & knowledge,
        const ReplyPassEvaluation & eval);


    int mostValuableExposedUnit(
        const MasterAssignmentProblem & problem, const CombatTerrain & local, std::span<const int> choices);


    std::vector<int> allExposedUnits(
        const MasterAssignmentProblem & problem, const CombatTerrain & local, std::span<const int> choices);


    std::vector<int> allExposedActiveCappers(
        const MasterAssignmentProblem & problem, const BattlefieldKnowledge & knowledge,
        const CombatTerrain & local, std::span<const int> choices);


    struct VacateRetaliationStrike
    {
        int attackerKi{NO_UNIT};
        TilePoint firingTile{INVALID_TILE};
        MilliFunds netGain{0};
    };

    struct VacateRetaliationResult
    {
        MilliFunds totalLoss{0};
        std::vector<int> kills;
        std::vector<VacateRetaliationStrike> strikes;
    };

    struct F1RetaliationResult
    {
        MilliFunds total{0};
        MilliFunds minimaxTotal{0};
        MilliFunds shotsMinimaxTotal{0};
        std::map<int, double> enemyAfterF1;
        std::vector<int> usedFriendlies;
        std::map<int, TilePoint> friendlyNextPos;
        std::vector<int> deterredShooters;
        std::vector<int> deterredCapShooters;
        std::map<int, MilliFunds> deterredF1NetByShooter;
        std::map<int, MilliFunds> deterredE0RealizedByShooter;
        std::map<int, std::vector<std::pair<int, TilePoint>>> deterredRetaliatorsByShooter;
        std::map<int, double> executedEnemyAfterF1;
        std::vector<int> executedUsedFriendlies;
        std::map<int, TilePoint> executedFriendlyNextPos;
    };

    using UnifiedHqRankFn = std::function<std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>(const ReplyPassEvaluation &)>;
    using UnifiedHqRankWorkerFactory = std::function<UnifiedHqRankFn(std::int64_t *)>;
    using UnifiedBuildSlotsFn = std::function<int(const ReplyPassEvaluation &)>;

    class UnifiedTeamEvaluator
    {
    public:
        UnifiedTeamEvaluator(const MasterAssignmentProblem & problem, const BattlefieldKnowledge & knowledge,
                             const PropertyStockField & field, std::span<const PropertyFacts> properties,
                             CombatTerrain & local, const ReplyBoard & actingBoard, std::int64_t replayTariff,
                             std::int64_t & work, UnifiedHqRankFn hqRankFn, UnifiedBuildSlotsFn buildSlotsFn,
                             const UnifiedProductionModel * productionModel = nullptr,
                             UnifiedHqRankWorkerFactory hqRankWorkerFactory = {});

        static int pawnTravelGrid(const CombatPawn & pawn);

        std::span<const TilePoint> enemyPositionsFor(int ki) const;

        std::span<const TilePoint> alternateFrontAnchorsFor(int ki) const;

        std::vector<TilePoint> liveEnemyPositionsFor(int ki, std::span<const int> choices) const;

        int enemyPathDistance(int ki, TilePoint dest) const;

        int repairPathDistance(int ki, TilePoint dest) const;

        int unownedPropertyPathDistance(int ki, TilePoint dest) const;

        int unownedFactoryPathDistance(int ki, TilePoint dest) const;

        int combatObjectivePathDistance(int ki, TilePoint dest) const;

        int transportObjectivePathDistance(int ki, TilePoint dest, bool assumeLoaded = false,
                                           std::optional<bool> loadedOverride = std::nullopt) const;

        TilePoint transportWinningTarget(int ki, bool assumeLoaded = false) const;

        std::vector<TilePoint> transportTopTargets(
            int ki, bool assumeLoaded = false,
            std::size_t maxCount = std::numeric_limits<std::size_t>::max()) const;

        int transportPathDistanceToTarget(int ki, TilePoint dest, TilePoint targetTile) const;

        bool hasFriendlyTransports() const { return m_hasOwnFriendlyTransport; }

        int gridTileDistance(int gridId, TilePoint from, TilePoint goal, bool allowAdjacent = false) const;

        int tilePathDistance(int ki, TilePoint from, TilePoint goal, bool allowAdjacent = false) const;

        int gridTurnSteppedState(int gridId, TilePoint from, TilePoint goal, int movePoints,
                                 bool allowAdjacent = false) const;

        int unitTurnSteppedState(int ki, TilePoint from, TilePoint goal, int movePoints,
                                 bool allowAdjacent = false) const;

        int gridTurnSteppedTurns(int gridId, TilePoint from, TilePoint goal, int movePoints,
                                 bool allowAdjacent = false) const;

        int exactGridWalkTurns(int gridId, TilePoint from, TilePoint goal, int movePoints,
                               int precomputedCost) const;

        int unitTurnSteppedTurns(int ki, TilePoint from, TilePoint goal, int movePoints,
                                 bool allowAdjacent = false) const;

        int gridAttackRingTurnSteppedState(int gridId, TilePoint from, TilePoint target, int movePoints,
                                           int minRange, int maxRange) const;

        int unitAttackRingTurnSteppedState(int ki, TilePoint from, TilePoint target, int movePoints,
                                           int minRange, int maxRange) const;

        int gridAttackRingTurnSteppedTurns(int gridId, TilePoint from, TilePoint target, int movePoints,
                                           int minRange, int maxRange) const;

        int unitAttackRingTurnSteppedTurns(int ki, TilePoint from, TilePoint target, int movePoints,
                                           int minRange, int maxRange) const;

        int gridMoveCostForUnit(int ki, TilePoint from, TilePoint to) const;

        bool enemyFactoryThreatensTile(TilePoint f, TilePoint tile) const;

        bool canSpawnReachAttack(int gridId, int moveBudget, int minRange, int maxRange,
                                 TilePoint from, TilePoint target) const;

        std::pair<int, int> unitRangePublic(int ki) const;

        int attackRingPathCostPublic(int ki, TilePoint from, TilePoint target, int minR, int maxR) const;

        int tilePathDistancePublic(int ki, TilePoint from, TilePoint to, bool allowAdjacent) const;

        int indirectScreenContactCount(int ownKi, TilePoint ownPos, std::span<const int> choices = {}) const;

        bool isJammedInReachableBlindSpot(int ownKi, TilePoint ownPos, int minR,
                                          std::span<const int> choices = {}) const;

        bool isUnitConceded(int ki) const;

        bool indirectCoversMeleeSquares(int fcKi, TilePoint indirectPos, int moveBudget, int minR, int maxR,
                                        TilePoint defendedTile, std::uint8_t adjMask,
                                        std::uint32_t occEnemyGen = 0) const;

        bool canExertZocOn(int blockerKi, int moverKi) const;

        bool canScreenCaptureTile(int helperKi, TilePoint pos, TilePoint capDest,
                                  std::span<const TilePoint> firingTiles = {}) const;

        std::int64_t computeGeodesicProgress(std::span<const int> choices) const;

        // Orders same-target attackers by counter safety and damage efficiency so heavy openers soften targets first.
        std::vector<CombatFireOrder> buildDefaultFireOrders(std::span<const int> choices) const;

        UnifiedTeamScore evaluate(std::span<const int> choices, const UnifiedTeamScore * pruneFloor = nullptr,
                                  ReplyPassEvaluation * economicOut = nullptr,
                                  std::span<const CombatFireOrder> fireOrdersOverride = {},
                                  bool useDefaultFireOrders = true);

        struct WorkerEvalResult
        {
            struct PolicyStep
            {
                TacticalReply policy{TacticalReply::Economic};
                int targetId{NO_UNIT};
                std::int64_t workDelta{0};
                UnifiedTeamScore score;
            };

            struct TransportWinEntry
            {
                int trKi{NO_UNIT};
                TilePoint target{INVALID_TILE};
                std::uint8_t loaded{0};
            };

            UnifiedTeamScore score;
            ReplyPassEvaluation economicEval;
            std::int64_t workUsed{0};
            int evalsUsed{0};
            int prunedUsed{0};
            bool needsMainThreadEval{false};
            bool hasGeodesicProgress{false};
            std::int64_t geodesicProgress{0};
            std::vector<PolicyStep> policyTrace;
            std::vector<TransportWinEntry> transportWinTargets;
            std::vector<std::uint8_t> econConcededMask;
        };

        struct WorkerEvalScratch
        {
            WorkerEvalScratch();
            ~WorkerEvalScratch();
            WorkerEvalScratch(WorkerEvalScratch &&) noexcept;
            WorkerEvalScratch & operator=(WorkerEvalScratch &&) noexcept;
            WorkerEvalScratch(const WorkerEvalScratch &) = delete;
            WorkerEvalScratch & operator=(const WorkerEvalScratch &) = delete;

        private:
            friend class UnifiedTeamEvaluator;
            const UnifiedTeamEvaluator * owner{nullptr};
            std::unique_ptr<UnifiedTeamEvaluator> worker;
        };

        void prewarmCombatTables();

        bool supportsParallelEval() const;

        WorkerEvalScratch createWorkerScratch() const;

        WorkerEvalResult evaluateTeamConst(std::span<const int> choices, WorkerEvalScratch & scratch,
                                           bool allowMainThreadCallbacks = false,
                                           const UnifiedTeamScore * pruneFloor = nullptr,
                                           bool captureEconomicEval = false,
                                           std::span<const CombatFireOrder> fireOrdersOverride = {},
                                           bool useDefaultFireOrders = true,
                                           std::int64_t workBudget = -1,
                                           bool recordPolicyTrace = false) const;

        bool replayWorkerResultAgainstFloor(const WorkerEvalResult & res,
                                            const UnifiedTeamScore * currentFloor,
                                            const UnifiedTeamScore * batchFloor,
                                            UnifiedTeamScore & outScore,
                                            std::int64_t & outWorkUsed,
                                            int & outEvalsUsed,
                                            int & outPrunedUsed) const;

        void commitWorkerMetrics(std::int64_t workUsed, int evalsUsed, int prunedUsed);

        void commitWorkerTransportTargets(const WorkerEvalResult & res);

        void commitLastEvalTransportTargets();

        std::int64_t remainingWork() const { return m_work; }

        int evalCount() const { return m_evals; }
        int prunedCount() const { return m_pruned; }

        void refreshStockBaseline(const ReplyPassEvaluation & eval);

        MilliFunds testVacateRetaliationLoss(const ReplyPassEvaluation & eval) const;

        F1RetaliationResult testF1RetaliationResult(const ReplyPassEvaluation & eval) const;

        MilliFunds testProductionOpenSiteValue(const ReplyPassEvaluation & eval) const;

        int testEnemyPathDistance(int ki, TilePoint dest) const;

        MilliFunds testBreakableTerrainValue(const ReplyPassEvaluation & eval) const;

        std::vector<std::uint8_t> testComputeBlockedStockNodes(const ReplyPassEvaluation & eval) const;

        std::size_t testUnownedPropertyCount() const { return m_unownedProperties.size(); }
        std::size_t testEnemyFactoryCount() const { return m_enemyFactories.size(); }
        std::size_t testOwnCapturableCount() const { return m_ownCapturableProperties.size(); }

        std::pair<bool, MilliFunds> testOwnPropertyCaptureRisk(const ReplyPassEvaluation & eval) const;

        std::int64_t testComputeGeodesicProgress(std::span<const int> choices) const;

        MilliFunds breakableTerrainStake(int targetId) const;

        std::int32_t breakableTerrainHpSteps(int targetId) const;

        struct CaptureCoverActor
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            int moveBudget{0};
            int strikeRange{1};
            int maxRange{1};
            MilliFunds cost{0};
            int rawMove{0};
        };

        bool canMoverReachFiringSquare(int moverKi, TilePoint from, TilePoint sq, int moveBudget,
                                       std::uint32_t occGen, TilePoint ignoredTile,
                                       const std::vector<std::uint32_t> & genGrid,
                                       const std::vector<int> & kiGrid) const;

        bool canFriendlyReachFiringSquare(int ki, TilePoint from, TilePoint sq, int moveBudget,
                                          std::uint32_t occEnemyGen) const;

        bool canEnemyReachFiringSquare(int eKi, TilePoint from, TilePoint sq, int moveBudget,
                                       std::uint32_t occFriendlyGen, TilePoint ignoredFriendlyTile = INVALID_TILE) const;

        bool canMoverReachAttackOccupied(int moverKi, TilePoint from, TilePoint target, int moveBudget,
                                         int minRange, int maxRange, std::uint32_t occGen, TilePoint ignoredTile,
                                         const std::vector<std::uint32_t> & genGrid,
                                         const std::vector<int> & kiGrid) const;

        bool canFriendlyReachAttackOccupied(int ki, TilePoint from, TilePoint target, int moveBudget,
                                            int minRange, int maxRange, std::uint32_t occEnemyGen) const;

        bool canEnemyReachAttackOccupied(int eKi, TilePoint from, TilePoint target, int moveBudget,
                                         int minRange, int maxRange, std::uint32_t occFriendlyGen,
                                         TilePoint ignoredFriendlyTile = INVALID_TILE) const;

        std::optional<double> defenderHpAfterCover(const CaptureCoverActor & fc, const CaptureCoverActor & d,
                                                   TilePoint tile, std::uint32_t occEnemyGen = 0,
                                                   std::uint32_t occFriendlyGen = 0) const;

        bool isCaptureTileCovered(const CaptureCoverActor & fc, const CaptureCoverActor & d, TilePoint tile,
                                  std::uint32_t occEnemyGen = 0, std::uint32_t occFriendlyGen = 0) const;

        bool testCaptureTileCovered(const CaptureCoverActor & fc, const CaptureCoverActor & d, TilePoint tile) const;

        std::vector<std::uint8_t> testBlockedStockNodes(const ReplyPassEvaluation & eval) const;

        MilliFunds testFollowupTrapLoss(const ReplyPassEvaluation & eval) const;

        std::optional<MilliFunds> testUnifiedRealizedMaterial(const ReplyPassEvaluation & eval) const;

        MilliFunds testF1RetaliationValue(const ReplyPassEvaluation & eval) const;

        MilliFunds testRepairValue(const ReplyPassEvaluation & eval) const;

        MilliFunds testTransportContinuationValue(const ReplyPassEvaluation & eval) const;

        MilliFunds testStealthRevealValue(const ReplyPassEvaluation & eval) const;

        MilliFunds testForwardBoardCoverageValue(const ReplyPassEvaluation & eval) const;

        bool testIsJammedInReachableBlindSpot(int ownKi, TilePoint ownPos, int minR) const;

    private:
        MilliFunds propertyIncomeOneTurnSwingAt(TilePoint tile) const;
        MilliFunds propertyOneTurnSwingAt(TilePoint tile) const;
        MilliFunds ferryStrategicBonusAtTurn(TilePoint tile, bool canProduce, MilliFunds linearStratBonus,
                                             int ownTurn, int horizon, bool isOwnProp = false,
                                             bool forEnemy = false) const;

        void precomputeForwardEnemies();

        int attackRingPathCost(int ki, TilePoint from, TilePoint target, int minR, int maxR) const;

        TerrainDefenseRule bestMeleeFiringDefense(int ki, TilePoint from, TilePoint target,
                                                  int move, int maxCostBudget) const;

        // Pure Section 13 forward combat continuation Phi = D_ours - D_enemy over ETA < H (gamma = 1).
        MilliFunds computeForwardBoardCoverageValue(
            const ReplyPassEvaluation & eval,
            const F1RetaliationResult * f1Res = nullptr,
            std::span<const int> vacateKills = {},
            bool applyStockCommitments = false) const;
        bool isOnlyHitByDeterred(const ReplyPassEvaluation & eval, int targetKi,
                                 std::span<const int> deterredShooters, double & preDeterredHpOut) const;

        // Masks future nodes a lone capper cannot deliver without creating E0 lure or 1-HP chip cliffs.
        std::vector<std::uint8_t> computeBlockedStockNodes(
            const ReplyPassEvaluation & eval,
            std::span<const int> vacateKills = {},
            std::span<const int> deterredShooters = {},
            std::vector<std::uint8_t> * unstartedPokedStepsOut = nullptr) const;

        MilliFunds cachedPostReplyStock(const ReplyPassEvaluation & eval,
                                        std::span<const int> vacateKills = {},
                                        std::span<const int> deterredShooters = {});

        // Credits exact marginal capture value for Enemy HQs, Com Towers, Airports, Ports, and forward Factories.
        MilliFunds computeStrategicCaptureBonus(const ReplyPassEvaluation & eval,
                                                std::span<const std::uint8_t> blocked,
                                                const ReplyStockFloor * floor = nullptr,
                                                std::span<const int> vacateKills = {},
                                                std::span<const int> deterredShooters = {},
                                                std::span<const std::int32_t> cachedWitnessTurnByNode = {},
                                                std::span<const std::int32_t> cachedWitnessRowByNode = {},
                                                std::vector<std::pair<TilePoint, std::int32_t>> * matchedOwnTurnOut = nullptr,
                                                std::span<const SequentialRowWitness> cachedWitnessRows = {},
                                                std::span<const std::uint8_t> unstartedPokedSteps = {}) const;

        // Exact marginal value of open friendly production sites plus E0 denial from blocking enemy production sites.
        MilliFunds computeProductionOpenSiteValue(const ReplyPassEvaluation & eval,
                                                  std::span<const int> deterredShooters = {}) const;

        double maxWeaponBaseDamageUncached(int attackerKi, int defenderKi, int range) const;

        double maxWeaponBaseDamage(int attackerKi, int defenderKi, int range) const;

        void precomputeWeaponTables();

        // Prices E0 direct retaliation unlocked when an enemy blocker vacates or dies adjacent to our unit.
        VacateRetaliationResult computeVacateRetaliationLoss(
            const ReplyPassEvaluation & eval, std::span<const int> deterredShooters = {}) const;

        int gridMinStepCost(int effGrid) const;

        int gridMaxFiniteCost(int effGrid) const;

        int mapProdGridToLocalGrid(int prodGridId) const;

        int projectedSpawnAttackRingCost(int localGrid, TilePoint from, TilePoint target, int minR, int maxR) const;

        const std::vector<std::int32_t> * reverseTileDistField(int effGrid, TilePoint goal, bool allowAdjacent) const;

        const std::vector<std::int32_t> * reverseRingDistField(int effGrid, TilePoint target, int effMin, int effMax) const;

        std::vector<std::int32_t> buildForwardTurnSteppedTurns(int effGrid, TilePoint from, int movePoints) const;

        const std::vector<std::int32_t> * forwardTurnSteppedField(int effGrid, TilePoint from, int movePoints) const;

        int indirectScreenContactCountWithKilled(int ownKi, TilePoint ownPos, std::span<const int> choices,
                                                 std::span<const std::uint8_t> killed, bool anyKilled) const;

        bool hasAnyExposedActiveCapper(std::span<const int> choices) const;

        void fillKilledEnemiesInChoices(std::span<const int> choices, std::vector<std::uint8_t> & killed,
                                        bool & anyKilled) const;

        void populateEvalSnapshot(const ReplyPassEvaluation & eval) const;

        std::vector<std::uint8_t> killedEnemiesInChoices(std::span<const int> choices) const;

        // Prices E1 follow-up loss for trapped units with conserved 1-action-per-enemy capacity.
        MilliFunds computeFollowupTrapLoss(const ReplyPassEvaluation & eval,
                                           std::span<const int> vacateKills = {}) const;

        MilliFunds computeEnemyDenial(const ReplyPassEvaluation & eval);

        std::pair<int, int> unitAttackRangeUncached(int ki) const;

        std::pair<int, int> unitAttackRange(int ki) const;

        bool unitCanMoveAndFire(int ki) const;

        bool unitCanCounterOnRangeAttacks(int ki) const;

        bool unitCanCounterAtDistance(int defenderKi, int fireDist) const;

        static bool tileEnterable(const MobilityCostGrid & grid, TilePoint t);

        std::vector<std::int32_t> buildReversePathDistancesOnGrid(
            const MobilityCostGrid & grid, std::span<const TilePoint> targets, int minRange = 0, int maxRange = 0,
            int minStepCost = -1, int maxFiniteCost = -1) const;

        std::vector<std::int32_t> buildReversePathDistances(
            int gridId, std::span<const TilePoint> targets, int minRange = 0, int maxRange = 0) const;

        std::vector<std::int32_t> buildReverseTurnSteppedStateOnGrid(
            const MobilityCostGrid & grid, std::span<const TilePoint> targets, int movePoints,
            int minRange = 0, int maxRange = 0, int minStepCost = -1, int maxFiniteCost = -1) const;

        std::vector<std::int32_t> buildReverseTurnSteppedTurnsOnGrid(
            const MobilityCostGrid & grid, std::span<const TilePoint> targets, int movePoints,
            int minRange = 0, int maxRange = 0, int minStepCost = -1, int maxFiniteCost = -1) const;

        std::vector<std::int32_t> buildReverseTurnSteppedState(
            int gridId, std::span<const TilePoint> targets, int movePoints,
            int minRange = 0, int maxRange = 0) const;

        std::vector<std::int32_t> buildReverseTurnSteppedTurns(
            int gridId, std::span<const TilePoint> targets, int movePoints,
            int minRange = 0, int maxRange = 0) const;

        int cachedSetPathDistance(const std::map<int, std::vector<std::int32_t>> & table,
                                  std::span<const TilePoint> fallbackTargets, int ki, TilePoint dest) const;

        bool canUnitReachAttack(int ki, TilePoint from, TilePoint target, int moveBudget,
                                int minRange, int maxRange) const;

        void computeBreakableProfiles();

        MilliFunds computeBreakableTerrainValue(const ReplyPassEvaluation & eval) const;

        void buildPathDistances();

        // Flags uninterruptible HQ capture starts and prices exact income swings on other own properties.
        std::pair<bool, MilliFunds> computeOwnPropertyCaptureRisk(
            const ReplyPassEvaluation & eval, std::span<const int> vacateKills = {},
            MilliFunds * f1RescueOut = nullptr) const;

        int deployTurnsFromFactory(int ki, TilePoint tile) const;

        std::optional<MilliFunds> computeUnifiedRealizedMaterial(const ReplyPassEvaluation & eval) const;

        // Credits surviving second-line units ready to retaliate on F1 against E0 firing tiles.
        F1RetaliationResult computeF1RetaliationValue(
            const ReplyPassEvaluation & eval, std::span<const int> vacateKills = {},
            std::span<const VacateRetaliationStrike> vacateStrikes = {}) const;

        // Prices embodied forward-deployment capital and smooth 1..9 HP repair tempo directly in MilliFunds.
        MilliFunds computeRepairValue(const ReplyPassEvaluation & eval,
                                      std::span<const int> vacateKills = {},
                                      std::span<const int> deterredShooters = {}) const;

        void precomputeTransportFerry(const ContinuationKey & initCapKey = {});
        void precomputeContestedNeutrals();
        void precomputeUnitOperationalCosts();
        bool unitHasNativeWeapon(int unitKi) const;
        MilliFunds effectiveOperationalCost(int unitKi) const;
        MilliFunds effectiveEnemyReplacementCost(int enemyKi) const;
        MilliFunds computeMissileServiceValue(const ReplyPassEvaluation & eval) const;

        // Pure Section 13 multi-modal ferry continuation value (MilliFunds, gamma = 1, MobilityCostGrid).
        MilliFunds computeTransportContinuationValue(const ReplyPassEvaluation & eval,
                                                     std::span<const int> vacateKills = {},
                                                     std::span<const int> deterredShooters = {}) const;

        // Conserved team-union reveal-and-kill valuation for observed remembered stealth enemies.
        MilliFunds computeStealthRevealValue(const ReplyPassEvaluation & eval,
                                             std::span<const int> vacateKills = {},
                                             std::span<const int> deterredShooters = {}) const;

        // Expected E0 strike and path-trap risk from remembered stealth belief tiles (zero fog leaks).
        MilliFunds computeRememberedStealthRisk(const ReplyPassEvaluation & eval,
                                                std::span<const int> vacateKills = {},
                                                std::span<const int> deterredShooters = {}) const;

        // Prices conserved repair-pad and repair-fund capital on zero-production predeployed maps.
        MilliFunds computeZeroFactoryRepairPropertyValue(const ReplyPassEvaluation & eval,
                                                         std::span<const int> vacateKills = {},
                                                         std::span<const int> deterredShooters = {}) const;

        struct OwnCapturableProperty
        {
            TilePoint tile{INVALID_TILE};
            PropertyIncome income{};
            bool isHq{false};
        };
        struct ForwardEnemySummary
        {
            int ki{NO_UNIT};
            TilePoint initialTile{INVALID_TILE};
            MilliFunds cost{0};
            int move{0};
            int minRange{1};
            int maxRange{1};
            std::int32_t directAttackSlots{UNIFIED_PROD_OPEN_ADJACENT_SLOTS};
            bool canMoveAndFire{true};
            bool canCounterOnRangeAttacks{false};
            bool screenableByDirect{true};
            bool capper{false};
            MilliFunds fullFirstStrikeThreat{0};
            MilliFunds fullCapThreatPerTurn{0};
        };

        struct PathDistKey
        {
            int gridId{0};
            int x{0};
            int y{0};
            int minR{0};
            int maxR{0};

            friend bool operator==(const PathDistKey &, const PathDistKey &) = default;
        };
        struct PathDistKeyHash
        {
            static constexpr std::size_t HASH_MIX = 0x9e3779b97f4a7c15ULL;
            static constexpr std::size_t HASH_LEFT_SHIFT = 6;

            std::size_t operator()(const PathDistKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.gridId) * HASH_MIX;
                h ^= static_cast<std::size_t>(k.x) + HASH_MIX + (h << HASH_LEFT_SHIFT) + (h >> 2);
                h ^= static_cast<std::size_t>(k.y) + HASH_MIX + (h << HASH_LEFT_SHIFT) + (h >> 2);
                h ^= static_cast<std::size_t>(k.minR) + HASH_MIX + (h << HASH_LEFT_SHIFT) + (h >> 2);
                h ^= static_cast<std::size_t>(k.maxR) + HASH_MIX + (h << HASH_LEFT_SHIFT) + (h >> 2);
                return h;
            }
        };

        std::uint32_t nextBfsGen() const;

        std::uint32_t nextOccFriendlyGen() const;

        std::uint32_t nextOccEnemyGen() const;

        bool hasAdjacentZoc(TilePoint cur, int moverKi, std::uint32_t occGen, TilePoint ignoredTile,
                            const std::vector<std::uint32_t> & genGrid,
                            const std::vector<int> & kiGrid) const;

        bool boundedCanReachGoalOnOcc(int moverKi, int gridId, TilePoint start, TilePoint goal, int moveBudget,
                                      std::uint32_t occGen, TilePoint ignoredTile,
                                      const std::vector<std::uint32_t> & genGrid,
                                      const std::vector<int> & kiGrid) const;

        bool boundedCanReachGoal(int moverKi, int gridId, TilePoint start, TilePoint goal, int moveBudget,
                                 std::uint32_t occFriendlyGen, TilePoint ignoredFriendly, bool allowCollision) const;

        void collectEscapeTilesCore(int moverKi, int gridId, TilePoint start, int moveBudget,
                                    bool ignoresCollision, std::uint32_t blockerGen,
                                    const std::vector<std::uint32_t> & blockerGenGrid,
                                    const std::vector<int> & blockerKiGrid,
                                    bool skipSameSideOcc, std::uint32_t sameSideGen,
                                    const std::vector<std::uint32_t> * sameSideGenGrid) const;

        void collectReachableEscapeTiles(int victimKi, int gridId, TilePoint start, int moveBudget,
                                         bool ignoresCollision, std::uint32_t occEnemyGen) const;

        void collectEnemyEscapeTiles(int enemyKi, int gridId, TilePoint start, int moveBudget,
                                     bool ignoresCollision, std::uint32_t occFriendlyGen,
                                     std::uint32_t occEnemyGen) const;

        std::vector<std::uint8_t> buildActiveTransportOrServiceMask(const ReplyPassEvaluation & eval) const;

        MilliFunds scaleCapitalByEffectiveCost(MilliFunds rawCap, int ki, bool protectActive,
                                               std::span<const std::uint8_t> activeMask) const;

        bool resolveSurvivingEnemyState(const ReplyPassEvaluation & eval, int eKi, bool hasSnap,
                                        std::uint32_t snapGen, double & hpOut, bool & firedE0Out,
                                        TilePoint & posOut) const;

        struct SurvivingStealthFriendly
        {
            int ki{NO_UNIT};
            TilePoint origin{INVALID_TILE};
            TilePoint dest{INVALID_TILE};
            double hp{0.0};
            int move{0};
            int minR{1};
            int maxR{1};
            MilliFunds cost{0};
            MilliFunds rawCost{0};
            MilliFunds cargoCost{0};
            MilliFunds curActionNet{0};
            qint32 unitType{0};
            bool canPivotToKill{false};
            const std::vector<TilePoint> * path{nullptr};
        };

        std::vector<SurvivingStealthFriendly> collectSurvivingStealthFriendlies(
            const ReplyPassEvaluation & eval, std::span<const int> vacateKills,
            std::span<const int> deterredShooters) const;

        struct WorkerCloneTag {};

        UnifiedTeamEvaluator(const UnifiedTeamEvaluator & master, WorkerCloneTag);

        void bindWorkerCallbacks(bool allowMainThreadCallbacks);

        UnifiedTeamScore evaluateCore(std::span<const int> choices, const UnifiedTeamScore * pruneFloor,
                                      ReplyPassEvaluation * economicOut,
                                      std::span<const CombatFireOrder> fireOrdersOverride,
                                      bool useDefaultFireOrders,
                                      std::vector<WorkerEvalResult::PolicyStep> * policyTraceOut,
                                      bool * hasGeoOut,
                                      std::int64_t * geoOut);

        // Worker-owned backing state must precede reference members m_local, m_actingBoard, and m_work.
        std::shared_ptr<CombatTerrain> m_workerOwnedLocal;
        std::unique_ptr<ReplyBoard> m_workerOwnedBoard;
        std::int64_t m_workerOwnedWork{0};
        bool m_isWorkerClone{false};
        bool m_allowMainThreadCallbacks{true};
        mutable bool m_workerNeedsMainThread{false};
        const UnifiedTeamEvaluator * m_masterOwner{nullptr};
        std::uint64_t m_syncedBaselineVersion{0};
        std::size_t m_syncedUnblockedCount{0};

        const MasterAssignmentProblem & m_problem;
        const BattlefieldKnowledge & m_knowledge;
        PropertyStockField m_stockField;
        ReplyStockContext m_stockContext;
        bool m_stockTuned{false};
        ReplyStockFloor m_baselineFloor;
        std::span<const PropertyFacts> m_properties;
        CombatTerrain & m_local;
        const ReplyBoard & m_actingBoard;
        std::int64_t m_replayTariff{0};
        std::int64_t & m_work;
        UnifiedHqRankFn m_hqRankFn;
        UnifiedHqRankWorkerFactory m_hqRankWorkerFactory;
        UnifiedBuildSlotsFn m_buildSlotsFn;
        struct EvalStrategicProperty
        {
            TilePoint tile{INVALID_TILE};
            OwnerSign owner{OwnerSign::Neutral};
            bool isHq{false};
            bool isSilo{false};
            bool isFromProductionModel{false};
            MilliFunds hqStrategicBonus{0};
            MilliFunds enemyHqStrategicBonus{0};
            MilliFunds siloBonus{0};
            MilliFunds enemySiloBonus{0};
            int enemySiloTurn{UNIFIED_UNREACHABLE_COST};
        };
        const UnifiedProductionModel * m_productionModel{nullptr};
        std::vector<std::pair<TilePoint, OwnerSign>> m_strategicBonusTiles;
        std::vector<EvalStrategicProperty> m_evalStrategicProps;
        std::vector<TilePoint> m_siloRocketTiles;
        MilliFunds m_siloLaunchValueOwn{0};
        MilliFunds m_siloLaunchValueEnemy{0};
        MilliFunds m_siloFerrySwingOwn{0};
        MilliFunds m_siloFerrySwingEnemy{0};
        std::vector<MilliFunds> m_unitEffOperationalCost;
        mutable std::map<std::uint64_t, MilliFunds> m_openSiteValueCache;
        int m_maxDist{1};
        std::size_t m_unitCount{0};
        std::size_t m_cellCount{0};
        std::vector<std::pair<int, int>> m_unitRanges;
        std::vector<double> m_baseDmgRange1;
        std::vector<double> m_baseDmgMinRange;
        int m_sampleCapperKi{NO_UNIT};
        std::vector<TilePoint> m_enemyPositions;
        std::vector<std::pair<int, TilePoint>> m_enemyUnits;
        std::vector<TilePoint> m_unownedProperties;
        std::vector<TilePoint> m_enemyOwnedProperties;
        std::vector<TilePoint> m_unownedNeutralProperties;
        std::vector<TilePoint> m_unownedFactories;
        std::vector<TilePoint> m_deliverableNeutralProperties;
        std::vector<TilePoint> m_enemyFactories;
        std::vector<TilePoint> m_enemyCapperFactories;
        std::vector<TilePoint> m_friendlyFactories;
        std::vector<TilePoint> m_friendlyCapperFactories;
        std::vector<TilePoint> m_friendlyRepairSites;
        struct FerryPropertyEntry
        {
            TilePoint tile{INVALID_TILE};
            MilliFunds oneTurnSwing{0};
            MilliFunds strategicBonus{0};
            int walkClaimTurn{UNIFIED_UNREACHABLE_COST};
            int bestWalkerKi{NO_UNIT};
            int secondBestWalkTurn{UNIFIED_UNREACHABLE_COST};
            bool isNeutral{false};
            bool isSilo{false};
            MilliFunds rawIncomePerTurn{0};
            bool canProduce{false};
            bool isOwnProp{false};
            std::int32_t stockNodeIdx{-1};
            std::vector<std::pair<int, int>> opposingStrikers;
            std::vector<std::pair<int, int>> rivalCapFinish;
            std::vector<std::pair<int, int>> rivalTrCapFinish;
        };
        struct ContestedNeutralEntry
        {
            TilePoint tile{INVALID_TILE};
            std::int32_t stockNodeIdx{-1};
            MilliFunds rawIncomePerTurn{0};
            bool canProduce{false};
            std::vector<std::pair<int, int>> enemyCapFinish;
            std::vector<std::pair<int, int>> enemyTrCapFinish;
        };
        struct GuardedFerryPropertyEntry
        {
            TilePoint tile{INVALID_TILE};
            MilliFunds oneTurnSwing{0};
            MilliFunds strategicBonus{0};
            int walkClaimTurn{UNIFIED_UNREACHABLE_COST};
            MilliFunds enemyGuardCap{0};
            std::vector<int> guardEnemyKis;
            bool isOwnDefense{false};
            int threatCapTurn{UNIFIED_UNREACHABLE_COST};
            int minCapperArriveTurn{UNIFIED_UNREACHABLE_COST};
            bool canProduce{false};
            bool isOwnProp{false};
            int bombardClearTurn{-1};
        };
        struct FerryDropOption
        {
            TilePoint dropTile{INVALID_TILE};
            TilePoint unloadTile{INVALID_TILE};
            int passengerGridId{-1};
            bool forCapper{true};
            std::vector<std::pair<int, int>> propWalkCosts;
            std::vector<std::pair<int, int>> reachableEnemies;
            std::vector<std::pair<int, int>> guardedPropWalkCosts;
            int minEnemyWalkCost{UNIFIED_UNREACHABLE_COST};
            MilliFunds maxEnemyCapAtDrop{0};
            std::vector<std::int32_t> trDistToDrop;
        };
        struct FerryEmbarkOption
        {
            TilePoint embarkTile{INVALID_TILE};
            int passengerGridId{-1};
            int bestDropIdx{-1};
            int sailCostToBestDrop{UNIFIED_UNREACHABLE_COST};
            std::vector<std::int32_t> trDistToEmbark;
            std::vector<std::int32_t> pDistToEmbark;
        };
        struct VirtualFactoryPassenger
        {
            TilePoint siteTile{INVALID_TILE};
            int templateIdx{-1};
            int gridId{-1};
            int movement{1};
            int capTurns{2};
            bool isCapper{false};
            bool isCombat{false};
            MilliFunds cost{0};
            bool enemy{false};
        };
        struct FriendlyTransportPlanInfo
        {
            int trKi{NO_UNIT};
            int trGridId{-1};
            int trMove{1};
            int loadingPlace{0};
            std::vector<FerryDropOption> drops;
            std::vector<FerryEmbarkOption> embarks;
            std::vector<VirtualFactoryPassenger> virtualPassengers;
        };
        std::vector<FerryPropertyEntry> m_ferryProperties;
        std::vector<ContestedNeutralEntry> m_contestedNeutrals;
        std::vector<GuardedFerryPropertyEntry> m_guardedFerryProperties;
        std::size_t m_friendlyFerryPropEnd{0};
        std::size_t m_friendlyGuardedPropEnd{0};
        std::vector<FriendlyTransportPlanInfo> m_friendlyTransports;
        bool m_hasOwnFriendlyTransport{false};
        int m_ferryHorizon{DEFAULT_ECONOMIC_RELEVANCE_HORIZON};
        bool m_zeroFactoryRepairMode{false};
        std::vector<OwnCapturableProperty> m_ownCapturableProperties;
        std::vector<ForwardEnemySummary> m_forwardEnemies;
        struct BreakableProfile
        {
            std::int32_t targetId{NO_UNIT};
            TilePoint tile{INVALID_TILE};
            std::int32_t initialHpSteps{UNIT_HP_STEPS};
            std::int32_t maxSingleTurnSteps{1};
            std::vector<MilliFunds> surplusByBreachDelay;
        };

        std::map<int, std::vector<TilePoint>> m_targetableEnemiesByKi;
        std::map<int, std::vector<TilePoint>> m_assignedEnemyTargetsByKi;
        std::map<int, std::vector<TilePoint>> m_alternateFrontAnchorsByKi;
        std::vector<std::uint8_t> m_enemyClusterOverwhelmed;
        std::vector<std::uint8_t> m_unitOriginConceded;
        std::vector<int> m_prodGridToLocalGrid;
        std::map<std::tuple<int, int, int, std::vector<int>>, std::vector<std::int32_t>> m_enemyPathDistByTargetSet;
        std::map<int, const std::vector<std::int32_t> *> m_enemyPathDistByKi;
        std::map<int, std::vector<std::int32_t>> m_factoryPathDistByGrid;
        std::map<int, std::vector<std::int32_t>> m_repairPathDistByGrid;
        std::map<std::pair<int, std::vector<std::uint8_t>>, std::vector<std::int32_t>> m_repairDistCache;
        std::map<std::vector<std::uint8_t>, std::vector<std::uint8_t>> m_repairCellMaskCache;
        std::vector<const std::vector<std::int32_t> *> m_repairPathDistByKi;
        std::vector<const std::vector<std::uint8_t> *> m_repairSiteMaskByKi;
        std::vector<std::uint8_t> m_actorHasSafeCandidate;
        std::vector<std::uint8_t> m_actorHasSafeStayCapture;
        std::map<int, std::vector<std::int32_t>> m_unownedPropPathDistByGrid;
        std::map<int, std::vector<std::int32_t>> m_enemyPropPathDistByGrid;
        std::map<int, std::vector<std::int32_t>> m_openPropPathDistByGrid;
        std::map<int, std::vector<std::int32_t>> m_unownedFactoryPathDistByGrid;
        std::map<int, BreakableProfile> m_breakableProfiles;
        std::vector<TilePoint> m_valuableBreakables;
        mutable std::unordered_map<PathDistKey, std::vector<std::int32_t>, PathDistKeyHash> m_tilePathDistCache;
        mutable std::unordered_map<PathDistKey, std::vector<std::int32_t>, PathDistKeyHash> m_indirectTilePathCache;
        mutable std::unordered_map<PathDistKey, std::vector<std::int32_t>, PathDistKeyHash> m_turnSteppedCache;
        mutable std::vector<std::int32_t> m_bfsDist;
        mutable std::vector<std::uint32_t> m_bfsGen;
        mutable std::uint32_t m_curBfsGen{0};
        mutable std::vector<std::pair<std::int32_t, TilePoint>> m_bfsHeap;
        mutable std::vector<TilePoint> m_escapeTilesScratch;
        mutable std::vector<std::uint32_t> m_occFriendlyGen;
        mutable std::vector<int> m_occFriendlyKi;
        mutable std::uint32_t m_curOccFriendlyGen{0};
        mutable std::vector<std::uint32_t> m_occEnemyGen;
        mutable std::vector<int> m_occEnemyKi;
        mutable std::uint32_t m_curOccEnemyGen{0};
        struct CapperWitnessCommitment
        {
            int row{NO_STOCK_ROW};
            int firstTurn{0};
            TilePoint firstTile{INVALID_TILE};
            int lastTurn{0};
            TilePoint lastTile{INVALID_TILE};
        };
        struct SeqStockCacheEntry
        {
            MilliFunds baseStock{0};
            MilliFunds spawnGain{0};
            bool hasValidFloor{false};
            std::vector<std::int32_t> witnessTurnByNode;
            std::vector<std::int32_t> witnessRowByNode;
            std::vector<CapperWitnessCommitment> rowFirstSteps;
            std::vector<std::uint8_t> witnessCapturedNode;
            std::vector<SequentialRowWitness> witnessRows;
        };
        std::map<std::pair<ContinuationKey, std::vector<std::uint8_t>>, SeqStockCacheEntry> m_seqStockCache;
        mutable std::vector<CapperWitnessCommitment> m_lastStockCommitments;
        mutable std::vector<std::int32_t> m_lastStockWitnessTurnByNode;
        mutable std::vector<std::pair<TilePoint, std::int32_t>> m_lastStockStratTurnByTile;
        mutable std::vector<std::pair<int, int>> m_lastFwdCapperReadyByRow;
        std::vector<WorkerEvalResult::TransportWinEntry> m_committedTrWinTargets;
        std::vector<WorkerEvalResult::TransportWinEntry> m_lastEconTrWinEntries;
        mutable const std::vector<WorkerEvalResult::TransportWinEntry> * m_activeGeoTrWinOverride{nullptr};
        std::vector<std::uint8_t> m_committedConcededMask;
        bool m_hasCommittedConcededMask{false};
        std::vector<std::uint8_t> m_lastEconConcededMask;
        mutable const std::vector<std::uint8_t> * m_activeGeoConcededOverride{nullptr};
        int m_evals{0};
        int m_pruned{0};
        const char * m_profilePath{std::getenv("COW_UNIFIED_PROFILE")};
        bool m_profileEnabled{m_profilePath != nullptr && m_profilePath[0] != '\0'};
        mutable std::int64_t m_profScored{0};
        mutable std::int64_t m_profReused{0};
        mutable std::int64_t m_profReplyNs{0};
        mutable std::int64_t m_profHqNs{0};
        mutable std::int64_t m_profRealizedNs{0};
        mutable std::int64_t m_profVacateNs{0};
        mutable std::int64_t m_profF1Ns{0};
        mutable std::int64_t m_profStockNs{0};
        mutable std::int64_t m_profFwdCovNs{0};
        mutable std::int64_t m_profDenialNs{0};
        mutable std::int64_t m_profOwnRiskNs{0};
        mutable std::int64_t m_profTrapNs{0};
        mutable std::int64_t m_profFactoryNs{0};
        mutable std::int64_t m_profRepairBrkNs{0};
        mutable std::int64_t m_profTransportNs{0};
        mutable std::int64_t m_profGeoNs{0};
        mutable std::int64_t m_profCtorNs{0};
        struct FastCache;
        mutable std::shared_ptr<FastCache> m_fast;
        struct PrewarmedCombatTables;
        std::shared_ptr<const PrewarmedCombatTables> m_prewarmed;
        struct SharedPathCache;
        mutable std::shared_ptr<SharedPathCache> m_sharedPathCache;
        bool m_combatTablesPrewarmed{false};
        std::uint64_t m_stockBaselineVersion{0};
        mutable std::mutex m_hqRankMutex;

    public:
        ~UnifiedTeamEvaluator();
    };
}
