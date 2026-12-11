#pragma once

#include "ai/coordinator/opentacticalrefinement.h"
#include "ai/coordinator/propertystockfield.h"
#include "ai/coordinator/replystockcontext.h"
#include "ai/coordinator/townnativebindings.h"
#include "ai/coordinator/unifiedproduction.h"
#include <QString>
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <shared_mutex>
#include <span>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <vector>

namespace Coordinator
{
    // Exact game rules and search work budgets.
    inline constexpr MilliFunds UNIFIED_NEUTRAL_PROPERTY_INCOME = 1'000'000;
    inline constexpr std::int64_t UNIFIED_SEARCH_WORK_BUDGET = 240'000'000;
    inline constexpr std::int64_t UNIFIED_FULL_SEARCH_WORK_BUDGET = 1'000'000'000;
    inline constexpr std::int64_t UNIFIED_SEARCH_WORK_PER_ACTOR = 40'000'000;
    inline constexpr std::int64_t UNIFIED_FINAL_REPLAY_WORK_FLOOR = 2'000'000;
    inline constexpr std::int32_t UNIFIED_STOCK_TUNE_ROUNDS = 40;
    inline constexpr std::int32_t UNIFIED_CITY_REPAIR_STEPS = 2;
    inline constexpr std::int32_t UNIFIED_UNREACHABLE_COST = std::numeric_limits<std::int32_t>::max() / 4;
    inline constexpr std::int64_t UNIFIED_GEO_UNREACHABLE_CAP = 10'000;
    inline constexpr double UNIFIED_HP_STEPS_DOUBLE = 10.0;

    // Single-owner MilliFunds continuation ledger; total() is the sole source of worstEconomicValue.
    struct TeamEconomicLedger
    {
        MilliFunds realizedMaterial{0};
        MilliFunds postReplyPropertyAndStrategicPhi{0};
        MilliFunds forwardCombatPhi{0};
        MilliFunds productionOpenSitePhi{0};
        MilliFunds repairAndFuelPhi{0};
        MilliFunds transportMarginalPhi{0};
        MilliFunds breakableTerrainPhi{0};
        MilliFunds stealthUncertaintyPhi{0};

        MilliFunds total() const;
    };

    struct TileSweepForwardArc
    {
        int attackerKi{NO_UNIT};
        int targetKi{NO_UNIT};
        int turn{0};
        MilliFunds value{0};
    };

    struct TileSweepE0Shot
    {
        int shooterKi{NO_UNIT};
        int targetKi{NO_UNIT};
        TilePoint firingTile{INVALID_TILE};
        int hpBefore{0};
        int hpAfter{0};
        MilliFunds targetCapital{0};
        MilliFunds counterCapital{0};
        bool deterred{false};
    };

    struct TileSweepVacStrike
    {
        int attackerKi{NO_UNIT};
        TilePoint firingTile{INVALID_TILE};
        MilliFunds netGain{0};
        bool deterred{false};
    };

    struct TileSweepForwardCapture
    {
        MilliFunds ourF1{0};
        MilliFunds oppF1{0};
        MilliFunds dOurs2{0};
        MilliFunds dOpps2{0};
        MilliFunds net{0};
        std::vector<TileSweepForwardArc> ourArcs;
        std::vector<TileSweepForwardArc> oppArcs;
        std::vector<TileSweepE0Shot> e0Shots;
        std::vector<TileSweepVacStrike> vacStrikes;
        std::vector<int> f1DeterredShooters;
        std::vector<int> deterredShooters;
    };

    void setTileSweepForwardCapture(TileSweepForwardCapture * capture) noexcept;
    TileSweepForwardCapture * activeTileSweepForwardCapture() noexcept;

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
        static constexpr auto UnknownGeodesicProgress = std::numeric_limits<std::int64_t>::min();
        static constexpr auto UnknownIndirectScreen = std::numeric_limits<std::int64_t>::min();
        std::int64_t geodesicProgress{UnknownGeodesicProgress};
        std::int64_t indirectScreenProgress{UnknownIndirectScreen};
        MilliFunds realizedMaterial{0};
        MilliFunds postReplyStock{0};
        MilliFunds forwardCoverage{0};
        // WAVE1-TEST-SHIM: telemetry mirrors populated from ledger subterms without altering worstEconomicValue.
        MilliFunds enemyDenial{0};
        MilliFunds ownCaptureRisk{0};
        MilliFunds factoryValue{0};
        MilliFunds ownFactoryValue{0};
        MilliFunds ownServiceSpend{0};
        MilliFunds transportValue{0};
        int affordableBuildSlots{0};
        TacticalReply bindingPolicy{TacticalReply::Economic};
        int bindingTargetUnit{NO_UNIT};
        TeamEconomicLedger ledger{};

        using PrimaryRankingKey = std::tuple<TerminalClass, int, MilliFunds, std::int32_t>;
        PrimaryRankingKey primaryRankingKey() const;
        std::tuple<TerminalClass, int, MilliFunds, std::int32_t, std::int64_t> rankingKey() const;
        bool strictlyBetterThan(const UnifiedTeamScore & other) const;
        bool notBetterThan(const UnifiedTeamScore & floor) const;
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
        std::vector<CombatBlockOrder> vacates{};
        int targetKi{NO_UNIT};
        double targetHp{0.0};
        double attackerHp{0.0};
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
        FlatIntMap<double> enemyAfterF1;
        std::vector<int> usedFriendlies;
        FlatIntMap<TilePoint> friendlyNextPos;
        FlatIntMap<double> friendlyAfterF1;
        std::vector<int> deterredShooters;
        std::vector<int> deterredCapShooters;
        FlatIntMap<MilliFunds> deterredF1NetByShooter;
        FlatIntMap<MilliFunds> executedF1NetByShooter;
        FlatIntMap<MilliFunds> deterredE0RealizedByShooter;
        FlatIntMap<MilliFunds> deterredVacateRealizedByShooter;
        FlatIntMap<std::vector<std::pair<int, TilePoint>>> deterredRetaliatorsByShooter;
        FlatIntMap<std::vector<std::tuple<int, TilePoint, double>>> deterredRetaliatorsDetailByShooter;
        FlatIntMap<double> deterredEnemyAfterF1ByShooter;
        FlatIntMap<double> executedEnemyAfterF1;
        std::vector<int> executedUsedFriendlies;
        FlatIntMap<TilePoint> executedFriendlyNextPos;
    };

    struct F1ForwardOutcome
    {
        std::vector<std::uint8_t> unitUsedInF1;
        std::vector<TilePoint> unitPosAfterF1;
        std::vector<double> unitHpAfterF1;
        std::vector<std::uint8_t> unitDiedInF1Counter;
    };

    struct ForwardEconomyGate
    {
        std::optional<MilliFunds> losingBelow;
        std::optional<MilliFunds> upperBound;
        std::int64_t remainingWork{0};
        bool pruned{false};
    };

    using UnifiedHqRankFn = std::function<std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>(const ReplyPassEvaluation &)>;
    using UnifiedHqRankWorkerFactory = std::function<UnifiedHqRankFn(std::int64_t *)>;
    using UnifiedBuildSlotsFn = std::function<int(const ReplyPassEvaluation &)>;

    namespace TeamValueDetail
    {
        inline constexpr std::size_t TEAM_BITS_PER_WORD = 64;
        inline constexpr std::size_t TEAM_BIT_WORD_SHIFT = 6;
        inline constexpr std::size_t TEAM_BIT_WORD_MASK = TEAM_BITS_PER_WORD - 1;
        inline constexpr std::int32_t MAX_DIAL_COST = 16;
        inline constexpr std::size_t DIAL_BUCKET_COUNT = static_cast<std::size_t>(MAX_DIAL_COST) + 1;
        inline constexpr std::size_t WALLBREAK_ADJ_STATE_COUNT = 1u << ENTRY_DIRECTIONS.size();
        inline constexpr std::int64_t BIPARTITE_FLOW_SCALE = 10'000;
        inline constexpr std::int64_t BIPARTITE_FLOW_INF = std::numeric_limits<std::int64_t>::max() / 4;
        inline constexpr std::int64_t GEO_UNREACHABLE_MULT = 4;
        inline constexpr int SILO_RELEVANCE_DEFAULT_HP_STEPS = 3;

        int turnSteppedTurns(std::int32_t state, int movePoints);
        int turnSteppedExtraTurns(std::int32_t state, int movePoints);
        int transportSailStartTurn(int trArriveTurn, int passArriveTurn);

        struct ProjectedArmyCapacity
        {
            MilliFunds ownLiveCombatCap{0};
            MilliFunds enemyLiveCombatCap{0};
            MilliFunds ownPerTurnProd{0};
            MilliFunds enemyPerTurnProd{0};
            MilliFunds ownInitFunds{0};
            MilliFunds enemyInitFunds{0};
            MilliFunds ownSiteCap{0};
            MilliFunds enemySiteCap{0};
            MilliFunds ownMaxBuildCost{0};
            MilliFunds enemyMaxBuildCost{0};

            MilliFunds deployedCombatCapAt(bool enemySide, int turn) const noexcept;
            MilliFunds projectedSiloSwingAt(bool attackerIsEnemy, int arrivalTurn) const noexcept;
        };

        ProjectedArmyCapacity buildProjectedArmyCapacity(
            const CombatTerrain & local,
            const BattlefieldKnowledge & knowledge,
            std::span<const PropertyFacts> properties,
            const UnifiedProductionModel * prodModel);

        class FastDivU64
        {
        public:
            explicit FastDivU64(std::uint64_t d = 1) noexcept : divisor(d)
            {
                Q_ASSERT(d != 0);
                if (std::has_single_bit(d))
                    shift = static_cast<unsigned>(std::countr_zero(d));
                else
                    reciprocal = std::numeric_limits<std::uint64_t>::max() / d;
            }
            static FastDivU64 prepared(std::uint64_t d) noexcept
            {
                static constexpr auto common = [] {
                    std::array<Magic, 65> table{};
                    for (std::uint64_t i = 1; i < table.size(); ++i)
                    {
                        table[i].divisor = i;
                        if (std::has_single_bit(i))
                            table[i].shift = static_cast<unsigned>(std::countr_zero(i));
                        else
                            table[i].reciprocal = std::numeric_limits<std::uint64_t>::max() / i;
                    }
                    return table;
                }();
                Q_ASSERT(d != 0);
                return d < common.size() ? FastDivU64(common[d]) : FastDivU64(d);
            }
            std::uint64_t quotient(std::uint64_t value) const noexcept
            {
                if (!reciprocal)
                    return value >> shift;
#if defined(__SIZEOF_INT128__)
                const auto q = static_cast<std::uint64_t>((static_cast<unsigned __int128>(value) * reciprocal) >> 64);
#else
                const auto a0 = static_cast<std::uint32_t>(value), b0 = static_cast<std::uint32_t>(reciprocal);
                const auto a1 = value >> 32, b1 = reciprocal >> 32;
                const auto cross = a1 * b0 + ((static_cast<std::uint64_t>(a0) * b0) >> 32);
                const auto carry = (static_cast<std::uint32_t>(cross) + a0 * b1) >> 32;
                const auto q = a1 * b1 + (cross >> 32) + carry;
#endif
                return q + (value - q * divisor >= divisor);
            }
            std::int64_t signedQuotient(std::int64_t value) const noexcept
            {
                if (value >= 0)
                    return static_cast<std::int64_t>(quotient(static_cast<std::uint64_t>(value)));
                const auto magnitude = std::uint64_t{0} - static_cast<std::uint64_t>(value);
                return std::bit_cast<std::int64_t>(std::uint64_t{0} - quotient(magnitude));
            }
        private:
            struct Magic { std::uint64_t divisor, reciprocal; unsigned shift; };
            constexpr explicit FastDivU64(Magic magic) noexcept
                : divisor(magic.divisor), reciprocal(magic.reciprocal), shift(magic.shift) {}
            std::uint64_t divisor;
            std::uint64_t reciprocal{};
            unsigned shift{};
        };

        struct BoardBitplane
        {
            std::size_t stride{};
            std::vector<std::uint64_t> words;
            void clear(int width, int height)
            {
                stride = (static_cast<std::size_t>(width) + 8) & ~std::size_t{7};
                words.assign((stride * static_cast<std::size_t>(height) + 63) / 64, 0);
            }
            void set(int x, int y) noexcept
            {
                const auto i = static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x);
                words[i >> TEAM_BIT_WORD_SHIFT] |= std::uint64_t{1} << (i & TEAM_BIT_WORD_MASK);
            }
            bool test(int x, int y) const noexcept
            {
                const auto i = static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x);
                return ((words[i >> TEAM_BIT_WORD_SHIFT] >> (i & TEAM_BIT_WORD_MASK)) & 1ULL) != 0ULL;
            }
            std::uint64_t rowWord(int x, int y) const noexcept
            {
                const auto i = static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x);
                const auto offset = i & TEAM_BIT_WORD_MASK;
                const auto word = i >> TEAM_BIT_WORD_SHIFT;
                auto result = words[word] >> offset;
                if (offset && word + 1 < words.size())
                    result |= words[word + 1] << (TEAM_BITS_PER_WORD - offset);
                return result;
            }
        };

        struct GridBitplanes
        {
            BoardBitplane enterable;
            std::array<BoardBitplane, ENTRY_DIRECTION_COUNT> entries;
            int stepCost{};
        };

        struct DefenseBoard
        {
            void build(const CombatTerrain & local, std::size_t units);
            const TerrainDefenseRule & at(std::size_t unit, std::size_t cell) const noexcept
            {
                const auto i = rowOffsets[unit] + cell;
                return rules[codes.empty() ? wideCodes[i] : codes[i]];
            }
            std::vector<std::size_t> rowOffsets;
            std::vector<TerrainDefenseRule> rules;
            std::vector<std::uint8_t> codes;
            std::vector<std::size_t> wideCodes;
            int minStars{};
            bool minBoundValid{};
        };

        struct BipartiteFlowArc
        {
            std::size_t left{0};
            std::size_t right{0};
            std::int64_t cap{0};
            MilliFunds unitProfitFull{0};
            bool consumesMeleeSlot{false};
            int maxMeleeSlots{0};
            friend bool operator==(const BipartiteFlowArc &, const BipartiteFlowArc &) = default;
        };

        struct ArcRows
        {
            struct Row
            {
                std::span<std::size_t> storage;
                std::size_t & used;
                std::size_t * begin() const noexcept { return storage.data(); }
                std::size_t * end() const noexcept { return used ? storage.data() + used : storage.data(); }
                std::size_t size() const noexcept { return used; }
                bool empty() const noexcept { return used == 0; }
                std::size_t & operator[](std::size_t i) const noexcept { return storage[i]; }
                void clear() noexcept { used = 0; }
                void push_back(std::size_t value)
                {
                    Q_ASSERT(used < storage.size());
                    storage[used++] = value;
                }
                void erase(std::size_t * pos)
                {
                    std::move(pos + 1, end(), pos);
                    --used;
                }
                void insert(std::size_t * pos, std::size_t value)
                {
                    Q_ASSERT(used < storage.size());
                    std::move_backward(pos, end(), end() + 1);
                    *pos = value;
                    ++used;
                }
            };
            std::vector<std::size_t> offsets, used, storage;
            void prepare(std::size_t rows, std::span<const BipartiteFlowArc> arcs, bool left);
            Row operator[](std::size_t row) noexcept
            {
                return {std::span(storage).subspan(offsets[row], offsets[row + 1] - offsets[row]), used[row]};
            }
        };

        struct BipartiteFlowScratch
        {
            struct ResidualEdge
            {
                int to{0};
                int rev{0};
                std::int64_t cap{0};
                std::int64_t cost{0};
            };
            struct TrackedArc
            {
                std::size_t edgeIdx{0};
                std::size_t left{0};
                std::size_t right{0};
                std::int64_t initCap{0};
                MilliFunds unitProfitFull{0};
            };
            std::vector<std::size_t> adjacencyOffsets;
            std::vector<std::size_t> adjacencyCursor;
            std::vector<int> adjacencyEdges;
            std::vector<ResidualEdge> edges;
            std::vector<TrackedArc> tracked;
            std::vector<std::int64_t> pot;
            std::vector<std::int64_t> dist;
            std::vector<int> parentNode;
            std::vector<int> parentEdge;
            std::vector<std::uint8_t> visited;
            std::vector<std::uint64_t> frontierWords;
            std::vector<std::int64_t> rightUsedFlow;
            std::vector<std::int64_t> leftUsedFlow;
            std::vector<MilliFunds> leftProfit;
            std::vector<MilliFunds> rightProfit;
            std::vector<int> leftPrimaryRight;
            std::vector<std::int64_t> leftPrimaryFlow;
            ArcRows ssaLeftAdj;
            ArcRows ssaRightCandArcs;
            std::vector<int> ssaRightMaxMelee;
            std::vector<std::size_t> ssaAssignedArc;
            ArcRows ssaRightArcs;
            std::vector<int> ssaRightMeleeUsed;
            std::vector<MilliFunds> ssaRightVal;
            std::vector<std::uint32_t> ssaRightVer;
            std::vector<std::size_t> ssaLeftBestR;
            std::vector<std::uint32_t> ssaLeftBestRVer;
            std::vector<MilliFunds> ssaLeftBestGain;
            std::vector<std::size_t> ssaLeftBestAi;
            std::vector<MilliFunds> ssaLeftBestNewRVal;
        };

        // Unassigned rows return columnCount and contribute zero.
        std::optional<std::vector<std::size_t>> solveMaxWeightUnitAssignment(
            std::span<const MilliFunds> weights, std::size_t columnCount, std::int64_t & work);

        MilliFunds solveMaxWeightBipartiteFlowWithScratch(
            std::size_t leftCount, std::size_t rightCount, std::span<const BipartiteFlowArc> arcs,
            BipartiteFlowScratch & scratch);

        MilliFunds hqEliminationCascadeValue(
            const std::vector<CombatPawn> & units,
            const BattlefieldKnowledge & knowledge,
            std::span<const PropertyFacts> properties,
            const PropertyFacts & prop,
            int horizon);

        bool resolveActorPlanFlags(const CandidateBundle & cand, bool & isLoadBundleOut, bool & firedWeaponOut);
    }

    class UnifiedTeamEvaluator
    {
    public:
        UnifiedTeamEvaluator(const MasterAssignmentProblem & problem, const BattlefieldKnowledge & knowledge,
                             const PropertyStockField & field, std::span<const PropertyFacts> properties,
                             CombatTerrain & local, const ReplyBoard & actingBoard, std::int64_t replayTariff,
                             std::int64_t & work, UnifiedHqRankFn hqRankFn, UnifiedBuildSlotsFn buildSlotsFn,
                             const UnifiedProductionModel * productionModel = nullptr,
                             UnifiedHqRankWorkerFactory hqRankWorkerFactory = {});
        ~UnifiedTeamEvaluator();

        struct DropLiveUnitView
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            MilliFunds cost{0};
            int move{0};
            int minR{1};
            int maxR{1};
            int grid{0};
            qint32 ownerId{NO_OWNER};
            bool enemy{false};
            bool hasWeapon{false};
            bool firedE0{false};
        };

        static int pawnTravelGrid(const CombatPawn & pawn);

        bool repairReplacementBudgetExhausted() const;
        std::span<const TilePoint> enemyPositionsFor(int ki) const;
        std::span<const TilePoint> alternateFrontAnchorsFor(int ki) const;
        std::vector<TilePoint> liveEnemyPositions(std::span<const int> choices) const;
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
        bool hasFriendlyTransports() const;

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
        bool unitThreatensInOneTurn(int ki, TilePoint from, TilePoint target, int movePoints,
                                    int minRange, int maxRange) const;
        int gridMoveCostForUnit(int ki, TilePoint from, TilePoint to) const;
        bool enemyFactoryThreatensTile(TilePoint f, TilePoint tile) const;
        bool canSpawnReachAttack(int gridId, int moveBudget, int minRange, int maxRange,
                                 TilePoint from, TilePoint target) const;

        std::pair<int, int> unitRangePublic(int ki) const;
        bool canUnitStrikePublic(int attackerKi, int defenderKi) const;
        int attackRingPathCostPublic(int ki, TilePoint from, TilePoint target, int minR, int maxR) const;
        int tilePathDistancePublic(int ki, TilePoint from, TilePoint to, bool allowAdjacent) const;
        int indirectScreenContactCount(int ownKi, TilePoint ownPos, std::span<const int> choices = {}) const;
        bool isJammedInReachableBlindSpot(int ownKi, TilePoint ownPos, int minR,
                                          std::span<const int> choices = {}) const;
        bool isUnitConceded(int ki) const;
        bool indirectCoversMeleeSquares(int fcKi, TilePoint indirectPos, int moveBudget, int minR, int maxR,
                                        TilePoint defendedTile, std::uint8_t adjMask,
                                        std::uint32_t occEnemyGen = 0) const;
        bool canScreenCaptureTile(int helperKi, TilePoint pos, TilePoint capDest,
                                  std::span<const TilePoint> firingTiles = {}) const;
        std::int64_t computeGeodesicProgress(std::span<const int> choices) const;
        std::vector<CombatFireOrder> buildDefaultFireOrders(std::span<const int> choices) const;

        UnifiedTeamScore evaluate(std::span<const int> choices, const UnifiedTeamScore * pruneFloor = nullptr,
                                  ReplyPassEvaluation * economicOut = nullptr,
                                  std::span<const CombatFireOrder> fireOrdersOverride = {},
                                  bool useDefaultFireOrders = true);

        struct TransportMemoState;
        struct StockMemoState;
        struct ForwardCombatMemoState;
        struct CoverEvalScratch;
        struct OpenSiteMemoDelta;
        struct PathCacheDelta;

        struct WorkerEvalResult
        {
            struct PolicyStep
            {
                TacticalReply policy{TacticalReply::Economic};
                int targetId{NO_UNIT};
                std::int64_t workDelta{0};
                UnifiedTeamScore score;
                bool hasEconGateBounds{false};
                bool prunedAtEconGate{false};
                std::int64_t gate1WorkDelta{0};
                std::int64_t gate2WorkDelta{0};
                std::int64_t gate2bWorkDelta{0};
                std::int64_t gate3aWorkDelta{0};
                MilliFunds gate1UpperBound{std::numeric_limits<MilliFunds>::max()};
                MilliFunds gate2UpperBound{std::numeric_limits<MilliFunds>::max()};
                MilliFunds gate2bUpperBound{std::numeric_limits<MilliFunds>::max()};
                MilliFunds gate3aUpperBound{std::numeric_limits<MilliFunds>::max()};
                MilliFunds gate3bUpperBound{std::numeric_limits<MilliFunds>::max()};
                std::tuple<TerminalClass, int, MilliFunds, std::int32_t> executePrefix;
                bool testedEarlyTie{false};
                bool ranDeterredEval{false};
                MilliFunds gate1bUpperBound{std::numeric_limits<MilliFunds>::max()};
                std::int64_t gate1bWorkDelta{0};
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
            std::int64_t geodesicWorkUsed{0};
            bool hasIndirectScreen{false};
            std::int64_t indirectScreenProgress{0};
            std::int64_t indirectScreenWorkUsed{0};
            std::vector<PolicyStep> policyTrace;
            std::vector<TransportWinEntry> transportWinTargets;
            std::vector<std::uint8_t> econConcededMask;
            std::shared_ptr<TransportMemoState> transportMemoDelta;
            std::shared_ptr<StockMemoState> stockMemoDelta;
            std::shared_ptr<ForwardCombatMemoState> forwardMemoDelta;
            std::shared_ptr<OpenSiteMemoDelta> openSiteMemoDelta;
            std::shared_ptr<PathCacheDelta> pathCacheDelta;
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
                                            int & outPrunedUsed,
                                            bool tieBreakEpochChanged = false) const;
        void commitWorkerMetrics(std::int64_t workUsed, int evalsUsed, int prunedUsed);
        void commitWorkerTransportTargets(const WorkerEvalResult & res);
        void commitLastEvalTransportTargets();
        void mergeWorkerMemoDeltas(const WorkerEvalResult & res);
        bool hasOpenSiteMemoCollision(const WorkerEvalResult & res) const;
        std::int64_t openSiteMemoCollisionWork(const WorkerEvalResult & res) const;
        void mergeWorkerOpenSiteMemoDelta(const WorkerEvalResult & res);
        void setBatchFrozen(bool frozen) const;
        void prewarmSeedOpenSiteValues(std::span<const std::vector<int>> seedTeams, int maxThreads);

        std::uint64_t committedStateEpoch() const noexcept;
        std::uint64_t primaryStateEpoch() const noexcept;
        std::uint64_t tieBreakStateEpoch() const noexcept;
        bool hasProductionFactories() const noexcept;
        std::int64_t remainingWork() const;
        std::uint64_t strategicTravelCacheHits() const noexcept;
        std::uint64_t strategicTravelCacheMisses() const noexcept;
        std::uint64_t transportValCacheHits() const noexcept;
        std::uint64_t transportValCacheMisses() const noexcept;
        int evalCount() const;
        int prunedCount() const;
        void refreshStockBaseline(const ReplyPassEvaluation & eval);

        // Public diagnostic test accessors (WAVE1-TEST-SHIM where flagged).
        MilliFunds testVacateRetaliationLoss(const ReplyPassEvaluation & eval) const;
        F1RetaliationResult testF1RetaliationResult(const ReplyPassEvaluation & eval) const;
        MilliFunds testProductionOpenSiteValue(const ReplyPassEvaluation & eval) const;
        int testEnemyPathDistance(int ki, TilePoint dest) const;
        MilliFunds testBreakableTerrainValue(const ReplyPassEvaluation & eval) const;
        struct WorkerTieBreakOut
        {
            bool hasGeo{false};
            std::int64_t geo{0};
            std::int64_t geoWork{0};
            bool hasScreen{false};
            std::int64_t screen{0};
            std::int64_t screenWork{0};
        };

        std::optional<std::int64_t> resolveGeoProgress(
            std::span<const int> choices, const ReplyPassEvaluation * economicReplay, bool hasEconGeoSnapshot,
            bool & hasComputedGeo, std::int64_t & cachedGeo,
            WorkerTieBreakOut * tieBreakOut) const;
        std::optional<std::int64_t> resolveIndirectScreenProgress(
            std::span<const int> choices, const ReplyPassEvaluation * economicReplay,
            bool & hasComputedScreen, std::int64_t & cachedScreen,
            WorkerTieBreakOut * tieBreakOut) const;
        std::vector<std::uint8_t> testComputeBlockedStockNodes(const ReplyPassEvaluation & eval) const;
        std::size_t testUnownedPropertyCount() const;
        std::size_t testEnemyFactoryCount() const;
        std::size_t testOwnCapturableCount() const;
        std::pair<bool, MilliFunds> testOwnPropertyCaptureRisk(const ReplyPassEvaluation & eval) const;
        std::int64_t testComputeGeodesicProgress(std::span<const int> choices) const;
        MilliFunds breakableTerrainStake(int targetId) const;
        std::int32_t breakableTerrainHpSteps(int targetId) const;
        void setTestDisableF1Pruning(bool disable);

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
                                                   std::uint32_t occFriendlyGen = 0,
                                                   MilliFunds savedStake = 0) const;
        bool isCaptureTileCovered(const CaptureCoverActor & fc, const CaptureCoverActor & d, TilePoint tile,
                                  std::uint32_t occEnemyGen = 0, std::uint32_t occFriendlyGen = 0) const;
        bool testCaptureTileCovered(const CaptureCoverActor & fc, const CaptureCoverActor & d, TilePoint tile) const;
        std::vector<std::uint8_t> testBlockedStockNodes(const ReplyPassEvaluation & eval) const;
        // WAVE1-TEST-SHIM: test-only wrapper, never invoked in evaluateCore.
        MilliFunds testFollowupTrapLoss(const ReplyPassEvaluation & eval) const;
        std::optional<MilliFunds> testUnifiedRealizedMaterial(const ReplyPassEvaluation & eval) const;
        MilliFunds testF1RetaliationValue(const ReplyPassEvaluation & eval) const;
        MilliFunds testRepairValue(const ReplyPassEvaluation & eval) const;
        MilliFunds testTransportContinuationValue(const ReplyPassEvaluation & eval) const;
        MilliFunds testStealthRevealValue(const ReplyPassEvaluation & eval) const;
        MilliFunds testForwardBoardCoverageValue(const ReplyPassEvaluation & eval) const;
        bool testIsJammedInReachableBlindSpot(int ownKi, TilePoint ownPos, int minR) const;

    private:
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
            bool isHq{false};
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
            int cachedPassMove{0};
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
            int capTurns{1};
            MilliFunds cost{0};
            bool isCapper{false};
            bool isEnemy{false};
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

        struct BreakableAttackerTiming
        {
            int firstShotTurns{0};
            std::int32_t shotDamage{0};
        };

        struct BreakableProfile
        {
            std::int32_t targetId{NO_UNIT};
            TilePoint tile{INVALID_TILE};
            std::int64_t maxSingleTurnDamage{0};
            std::vector<BreakableAttackerTiming> breachAttackers;
            std::vector<MilliFunds> surplusByBreachDelay;
        };

        struct CapperWitnessCommitment
        {
            int row{NO_STOCK_ROW};
            int firstTurn{0};
            TilePoint firstTile{INVALID_TILE};
            int lastTurn{0};
            TilePoint lastTile{INVALID_TILE};
        };

        struct EnemyNeutralCommitment
        {
            int ki{NO_UNIT};
            MilliFunds forgoneValue{0};
            TilePoint firstTile{INVALID_TILE};
            MilliFunds firstOneTurnSwing{0};
            TilePoint endTile{INVALID_TILE};
            int finishTurn{0};
        };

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

        struct EnemyPathTargetSetEntry
        {
            int effGrid{0};
            int minRange{1};
            int maxRange{1};
            std::vector<int> targetEnemyKis;
            std::vector<std::int32_t> distField;
        };

        struct RepairDistCacheEntry
        {
            int effGrid{0};
            std::vector<std::uint8_t> siteMask;
            std::vector<std::int32_t> distField;
        };

        struct RepairSiteMaskCacheEntry
        {
            std::vector<std::uint8_t> siteMask;
            std::vector<std::uint8_t> cellMask;
        };

        struct PrecomputedStealthSide
        {
            std::vector<int> beliefIndices;
            std::vector<TilePoint> anchorTiles;
            std::vector<std::uint8_t> dangerTileMask;
        };

        struct GeoCapperChoiceRef
        {
            int ki{NO_UNIT};
            TilePoint dest{INVALID_TILE};
            int move{1};
            int ownerId{NO_OWNER};
            bool own{true};
            bool capturingNow{false};
            bool sameTurnUnload{false};
            bool crossBarrierUnload{false};
            friend bool operator==(const GeoCapperChoiceRef &, const GeoCapperChoiceRef &) = default;
        };

        struct GeoCapPropPair
        {
            int arriveRound{0};
            int turnSlot{0};
            int dist{0};
            std::size_t ci{0};
            std::size_t pi{0};
        };

        // Shared canonical post-reply state passed across all 6 evaluation modules.
        struct PostReplyBoardState
        {
            const ReplyPassEvaluation * sourceEval{nullptr};
            std::size_t unitCount{0};
            std::vector<std::uint8_t> aliveAfterOwn;
            std::vector<std::uint8_t> aliveAfterReply;
            std::vector<double> hpAfterOwn;
            std::vector<double> hpAfterReply;
            std::vector<TilePoint> posAfterOwn;
            std::vector<TilePoint> posAfterReply;
            std::vector<std::uint8_t> isLoadBundled;
            std::vector<std::uint8_t> isVacateKilled;
            std::vector<std::uint8_t> isDeterredShooter;
            std::vector<std::uint8_t> firedInE0;
            std::vector<TilePoint> e0FiringTile;
            std::vector<MilliFunds> e0CounterCap;
            std::vector<MilliFunds> e0ShotNet;
            std::vector<int> actorSlotForKi;
            std::vector<std::uint8_t> ownTargetShotCount;
            std::vector<int> ownTargetSingleShooter;
            std::vector<double> ownTargetFirstRealBefore;
            std::vector<std::uint8_t> usedInF1;
            std::vector<std::uint8_t> diedInF1Counter;
            std::vector<std::uint8_t> preF1AliveAfterReply;
            std::vector<double> preF1HpAfterReply;
        };

        // Turn-invariant data built once on master and shared zero-copy with all worker clones.
        struct StaticCache
        {
            std::vector<TeamValueDetail::GridBitplanes> gridPlanes;
            TeamValueDetail::FastDivU64 widthDivider;
            std::vector<std::uint32_t> haloCells;
            std::array<std::ptrdiff_t, ENTRY_DIRECTION_COUNT> haloSteps{};
            std::size_t unitCount{0};
            std::size_t cellCount{0};
            int maxDist{1};

            std::vector<std::uint8_t> isOwnActorKi;
            std::vector<int> actorSlotByKi;
            std::vector<std::uint8_t> actorHasSafeCandidate;
            std::vector<std::uint8_t> actorHasSafeStayCapture;
            std::vector<std::int32_t> nodeIndexByCell;
            std::vector<std::int32_t> propIdxByCell;
            std::vector<qint32> propRepairMaskByCell;
            std::vector<std::int32_t> friendlyFactoryIdxByCell;
            std::vector<std::int32_t> enemyFactoryIdxByCell;
            bool hasActiveBreakableHazard{false};
            std::vector<std::uint8_t> hazardCellAny;
            bool hasObservedExposedCapper{false};

            std::vector<int> armedFriendlyKis;
            std::vector<int> armedEnemyKis;
            std::vector<int> friendlyIndirectKis;
            std::vector<int> enemyIndirectKis;
            std::vector<int> friendlyCappers;
            std::vector<int> enemyCappers;
            std::vector<int> enemyLoadedTransports;
            std::vector<TilePoint> enemyPositions;
            std::vector<std::pair<int, TilePoint>> enemyUnits;
            std::vector<std::pair<int, TilePoint>> friendlyUnits;
            std::vector<int> enemyKiByEngineId;
            std::vector<qint32> enemyEngineIdsSorted;

            std::vector<TilePoint> unownedProperties;
            std::vector<TilePoint> enemyOwnedProperties;
            std::vector<TilePoint> unownedNeutralProperties;
            std::vector<TilePoint> unownedFactories;
            std::vector<TilePoint> deliverableNeutralProperties;
            std::vector<TilePoint> enemyFactories;
            std::vector<TilePoint> enemyCapperFactories;
            std::vector<TilePoint> friendlyFactories;
            std::vector<TilePoint> friendlyCapperFactories;
            struct RepairReplacementField
            {
                int movement{0};
                std::vector<std::size_t> factoryCells;
                std::vector<std::int32_t> movementStates;
            };
            std::vector<RepairReplacementField> repairReplacementFields;
            std::vector<std::optional<std::size_t>> repairReplacementFieldByUnit;
            bool repairReplacementFieldsComplete{true};
            std::vector<TilePoint> friendlyRepairSites;
            std::vector<TilePoint> enemyRepairSites;
            std::vector<OwnCapturableProperty> ownCapturableProperties;
            std::vector<OwnCapturableProperty> enemyCapturableProperties;
            std::vector<std::pair<TilePoint, OwnerSign>> strategicBonusTiles;
            std::vector<EvalStrategicProperty> evalStrategicProps;
            std::vector<TilePoint> siloRocketTiles;
            MilliFunds siloLaunchValueOwn{0};
            MilliFunds siloLaunchValueEnemy{0};
            MilliFunds siloFerrySwingOwn{0};
            MilliFunds siloFerrySwingEnemy{0};
            MilliFunds ownedStrategicBaseline{0};

            std::vector<std::pair<int, int>> unitRanges;
            std::vector<double> baseDmgRange1;
            std::vector<double> baseDmgMinRange;
            std::vector<MilliFunds> unitDailyFuelCost;
            std::size_t threatBitWords{0};
            std::vector<std::uint64_t> unitThreat1T;
            std::vector<std::uint8_t> unitThreat1TValid;
            std::vector<int> unitThreat1TMove;

            struct DailyFuelSiteReq
            {
                TilePoint site{INVALID_TILE};
                int reqFuel{0};
            };
            struct DailyFuelSupReq
            {
                int supplierKi{NO_UNIT};
                TilePoint tile{INVALID_TILE};
                int reqFuel{0};
            };
            struct DailyFuelEntry
            {
                int ki{NO_UNIT};
                int starveT{UNIFIED_UNREACHABLE_COST};
                int fuelNext{0};
                bool onRefuelNow{false};
                std::vector<int> adjSupplierKis;
                std::vector<DailyFuelSiteReq> siteReqs;
                std::vector<DailyFuelSupReq> supplierReqs;
            };
            std::vector<DailyFuelEntry> dailyFuelFriendlies;
            std::vector<DailyFuelEntry> dailyFuelEnemies;
            std::vector<std::vector<TilePoint>> enemyE0StaticReachTiles;

            std::vector<int> prodGridToLocalGrid;
            std::vector<std::vector<TilePoint>> targetableEnemiesByKi;
            std::vector<std::vector<TilePoint>> assignedEnemyTargetsByKi;
            std::vector<std::vector<TilePoint>> alternateFrontAnchorsByKi;
            std::vector<EnemyPathTargetSetEntry> enemyPathTargetSets;
            std::vector<std::int32_t> enemyPathSetIdxByKi;
            std::vector<RepairDistCacheEntry> repairDistCache;
            std::vector<RepairSiteMaskCacheEntry> repairSiteMaskCache;
            std::vector<std::int32_t> repairDistIdxByKi;
            std::vector<std::int32_t> repairMaskIdxByKi;
            std::vector<std::vector<std::int32_t>> unownedPropPathDistByGrid;
            bool flatDefenseValid{false};
            bool flatDefenseMinBoundValid{false};
            int minDefenseStars{0};
            TeamValueDetail::DefenseBoard flatDefenseTable;
            std::vector<int> unitProdTmplIdx;
            bool econBoundsExact{false};
            bool stockOnlyBoundExact{false};
            MilliFunds staticStockUpperBound{0};
            MilliFunds staticStockOnlyUpperBound{0};
            std::vector<double> staticMaxBaseDmg;
            std::vector<MilliFunds> staticMaxShotCap;
            std::vector<int> staticUnitMaxAmmo;
            bool hasFriendlyTransport{false};
            bool hasFriendlyTransportVirtualPassengers{false};
            MilliFunds staticFriendlyTransportPropUb{0};
            std::vector<int> friendlyTransportCanBoardKis;
            std::vector<std::vector<std::int32_t>> enemyPropPathDistByGrid;
            std::vector<std::vector<std::int32_t>> openPropPathDistByGrid;
            std::vector<std::vector<std::int32_t>> unownedFactoryPathDistByGrid;

            std::vector<ForwardEnemySummary> forwardEnemies;
            std::vector<ForwardEnemySummary> forwardFriendlies;
            PrecomputedStealthSide ownStealthPre;
            PrecomputedStealthSide enemyStealthPre;

            std::vector<BreakableProfile> breakableProfilesFriendly;
            std::vector<BreakableProfile> breakableProfilesEnemy;
            std::vector<TilePoint> valuableBreakablesFriendly;
            std::vector<TilePoint> valuableBreakablesEnemy;

            std::vector<FerryPropertyEntry> ferryProperties;
            std::vector<MilliFunds> ferryPropValueTable;
            std::vector<ContestedNeutralEntry> contestedNeutrals;
            std::vector<GuardedFerryPropertyEntry> guardedFerryProperties;
            std::size_t friendlyFerryPropEnd{0};
            std::size_t friendlyGuardedPropEnd{0};
            std::vector<FriendlyTransportPlanInfo> friendlyTransports;
            std::vector<int> transportRelevantUnitKis;
            std::array<std::vector<int>, 2> transportRelevantUnitKisBySide;
            bool hasOwnFriendlyTransport{false};
            int ferryHorizon{DEFAULT_ECONOMIC_RELEVANCE_HORIZON};
        };

        struct WorkerCloneTag {};
        UnifiedTeamEvaluator(const UnifiedTeamEvaluator & master, WorkerCloneTag);

        void bindWorkerCallbacks(bool allowMainThreadCallbacks);
        void initStaticCache(StaticCache & cache);
        void buildPathDistances(StaticCache & cache);
        void precomputeWeaponTables(StaticCache & cache);
        void precomputeUnitThreatMasks(StaticCache & cache);
        void precomputeSideDailyFuel(StaticCache & cache, bool forEnemy);
        void precomputeForwardEnemies(StaticCache & cache, bool forEnemy);
        void computeBreakableProfiles(StaticCache & cache, bool forEnemy);
        static const BreakableProfile * findBreakableProfile(
            const std::vector<BreakableProfile> & list, int targetId);
        static MilliFunds sampleBreakableSurplus(const BreakableProfile * prof, std::int64_t hp);
        void precomputeTransportFerry(StaticCache & cache, const ContinuationKey & initCapKey = {});
        void precomputeContestedNeutrals(StaticCache & cache);
        void ensureFastCache() const;

        void buildPostReplyBoardStateInto(
            const ReplyPassEvaluation & eval,
            std::span<const int> vacateKills,
            std::span<const int> deterredShooters,
            PostReplyBoardState & st) const;
        static void applyVacateHandoffs(PostReplyBoardState &state, std::span<const VacateRetaliationStrike> strikes);
        PostReplyBoardState buildPostReplyBoardState(
            const ReplyPassEvaluation & eval,
            std::span<const int> vacateKills = {},
            std::span<const int> deterredShooters = {}) const;
        void reconcilePostF1BoardStateInto(
            const PostReplyBoardState & baseState,
            const F1RetaliationResult * f1Res,
            const F1ForwardOutcome & f1Fwd,
            PostReplyBoardState & st) const;
        PostReplyBoardState reconcilePostF1BoardState(
            const PostReplyBoardState & baseState,
            const F1RetaliationResult * f1Res,
            const F1ForwardOutcome & f1Fwd) const;
        PostReplyBoardState resolvePostReplyState(
            const ReplyPassEvaluation & eval,
            std::span<const int> vacateKills = {},
            std::span<const int> deterredShooters = {},
            const PostReplyBoardState * stateOverride = nullptr) const;

        MilliFunds propertyIncomeOneTurnSwingAt(TilePoint tile) const;
        MilliFunds propertyOneTurnSwingAt(TilePoint tile) const;
        MilliFunds ferryStrategicBonusAtTurn(TilePoint tile, bool canProduce, MilliFunds linearStratBonus,
                                             int ownTurn, int horizon, bool isOwnProp = false,
                                             bool forEnemy = false) const;

        int gridMinStepCost(int effGrid) const;
        int gridMaxFiniteCost(int effGrid) const;
        int mapProdGridToLocalGrid(int prodGridId) const;
        int projectedSpawnAttackRingCost(int localGrid, TilePoint from, TilePoint target, int minR, int maxR) const;
        const std::vector<std::int32_t> * reverseTileDistField(int effGrid, TilePoint goal, bool allowAdjacent) const;
        const std::vector<std::int32_t> * reverseRingDistField(int effGrid, TilePoint target, int effMin, int effMax) const;
        std::vector<std::int32_t> buildForwardTurnSteppedTurns(int effGrid, TilePoint from, int movePoints) const;
        std::vector<std::int32_t> buildForwardTurnSteppedTurns(
            int effGrid, std::span<const TilePoint> sources, int movePoints, std::int64_t * workLeft) const;
        const std::vector<std::int32_t> * forwardTurnSteppedField(int effGrid, TilePoint from, int movePoints) const;

        int attackRingPathCost(int ki, TilePoint from, TilePoint target, int minR, int maxR) const;
        TerrainDefenseRule bestMeleeFiringDefense(int ki, TilePoint from, TilePoint target,
                                                  int move, int maxCostBudget) const;

        // Module 1: Realized material + silo service.
        std::optional<MilliFunds> computeUnifiedRealizedMaterial(
            const ReplyPassEvaluation & eval,
            std::span<const int> deterredShooters = {}) const;
        MilliFunds computeMissileServiceValue(const ReplyPassEvaluation & eval) const;

        // Module 2: Vacate/wallbreak + F1 counter retaliation (symmetric by forEnemy).
        VacateRetaliationResult computeVacateRetaliationLoss(
            const ReplyPassEvaluation & eval,
            std::span<const int> deterredShooters = {},
            bool forEnemy = false) const;
        F1RetaliationResult computeF1RetaliationValue(
            const ReplyPassEvaluation & eval,
            std::span<const int> vacateKills = {},
            std::span<const VacateRetaliationStrike> vacateStrikes = {},
            bool forEnemy = false,
            std::span<const int> skipShooters = {}) const;

        void fillF1RetaliationValue(F1RetaliationResult & result, const ReplyPassEvaluation & eval,
                                    std::span<const int> vacateKills, std::span<const VacateRetaliationStrike> vacateStrikes,
                                    bool forEnemy, std::span<const int> skipShooters = {}) const;

        // Module 3: Forward combat continuation Phi = D_ours - D_enemy (symmetric by forEnemy).
        MilliFunds computeSideForwardCombat(
            const ReplyPassEvaluation & eval,
            const PostReplyBoardState & state,
            const F1RetaliationResult * f1Res,
            std::span<const int> vacateKills,
            bool applyStockCommitments,
            bool forEnemy,
            F1ForwardOutcome * f1Out = nullptr,
            ForwardEconomyGate * gate = nullptr) const;
        MilliFunds computeForwardBoardCoverageValue(
            const ReplyPassEvaluation & eval,
            const F1RetaliationResult * f1Res = nullptr,
            std::span<const int> vacateKills = {},
            bool applyStockCommitments = false) const;

        // Module 4: Post-reply property stock, strategic capture, and terminal HQ proof.
        std::optional<double> isOnlyHitByDeterred(const ReplyPassEvaluation & eval, int targetKi,
                                                  std::span<const int> deterredShooters) const;
        std::vector<std::uint8_t> computeBlockedStockNodes(
            const ReplyPassEvaluation & eval,
            std::span<const int> vacateKills = {},
            std::span<const int> deterredShooters = {},
            std::vector<std::uint8_t> * unstartedPokedStepsOut = nullptr,
            const PostReplyBoardState * stateOverride = nullptr,
            std::vector<std::uint8_t> * enemyBlockedColsOut = nullptr,
            std::vector<std::uint8_t> * finishingNowOut = nullptr) const;
        void computeBlockedStockNodesInto(
            const ReplyPassEvaluation & eval,
            std::span<const int> vacateKills,
            std::span<const int> deterredShooters,
            std::vector<std::uint8_t> & blockedOut,
            std::vector<std::uint8_t> * unstartedPokedStepsOut,
            const PostReplyBoardState * stateOverride,
            std::vector<std::uint8_t> * enemyBlockedColsOut,
            std::vector<std::uint8_t> * finishingNowOut) const;
        MilliFunds cachedPostReplyStock(const ReplyPassEvaluation & eval,
                                        std::span<const int> vacateKills = {},
                                        std::span<const int> deterredShooters = {},
                                        const PostReplyBoardState * stateOverride = nullptr);
        MilliFunds computeStrategicCaptureBonus(const ReplyPassEvaluation & eval,
                                                std::span<const std::uint8_t> blocked,
                                                const ReplyStockFloor * floor = nullptr,
                                                std::span<const int> vacateKills = {},
                                                std::span<const int> deterredShooters = {},
                                                std::span<const std::int32_t> cachedWitnessTurnByNode = {},
                                                std::span<const std::int32_t> cachedWitnessRowByNode = {},
                                                std::vector<std::pair<TilePoint, std::int32_t>> * matchedOwnTurnOut = nullptr,
                                                std::span<const SequentialRowWitness> cachedWitnessRows = {},
                                                std::span<const std::uint8_t> unstartedPokedSteps = {},
                                                const PostReplyBoardState * stateOverride = nullptr,
                                                std::vector<std::pair<int, std::pair<TilePoint, int>>> * capperRouteEndsOut = nullptr) const;
        std::pair<bool, MilliFunds> computeEnemyStrategicPropertyRisk(
            const ReplyPassEvaluation & eval,
            const PostReplyBoardState & state,
            std::span<const int> vacateKills,
            MilliFunds * enemyDenialTelemetryOut = nullptr,
            std::optional<bool> precomputedHqSafe = std::nullopt) const;
        struct UnstoppableHqMate
        {
            TerminalClass terminal{TerminalClass::Unresolved};
            int paceRank{0};
        };

        bool proveHqCaptureTerminal(
            const ReplyPassEvaluation & eval,
            const PostReplyBoardState & state,
            std::span<const int> vacateKills,
            std::span<const int> deterredShooters,
            bool forEnemy) const;
        UnstoppableHqMate proveUnstoppableHqMate(
            const ReplyPassEvaluation & eval,
            const PostReplyBoardState & state) const;

        // Module 5: Open-site production Phi (symmetric by forEnemy).
        std::optional<MilliFunds> computeSideOpenSiteValue(
            const ReplyPassEvaluation & eval,
            const PostReplyBoardState & state,
            bool forEnemy,
            MilliFunds * serviceSpendOut = nullptr) const;
        MilliFunds computeProductionOpenSiteValue(const ReplyPassEvaluation & eval,
                                                  std::span<const int> deterredShooters = {}) const;

        // Module 6: Repair, fuel, breakables, stealth, and multi-modal ferry continuation.
        MilliFunds computeSideRepairAndFuelValue(
            const ReplyPassEvaluation & eval,
            const PostReplyBoardState & state,
            bool forEnemy) const;
        MilliFunds computeRepairValue(const ReplyPassEvaluation & eval,
                                      std::span<const int> vacateKills = {},
                                      std::span<const int> deterredShooters = {}) const;
        MilliFunds computeSideStealthUncertainty(
            const ReplyPassEvaluation & eval,
            const PostReplyBoardState & state,
            bool forEnemy) const;
        MilliFunds computeBreakableTerrainValue(const ReplyPassEvaluation & eval) const;
        double postOvermatchSurvivalHpForUnit(int ki, bool forEnemy, double baseHp, MilliFunds cost, int checkTurn) const;
        MilliFunds survivingHqCascadeValue(TilePoint hqTile, int ownTurn, int horizon, const PostReplyBoardState & state) const;
        MilliFunds singleAttackerCounterUpperBound(
            const StaticCache & st, int pKi, double pHp, int attKi, MilliFunds attCost, double attHp,
            int attMinR, int attMaxR, bool ctrMelee, bool ctrRange) const;
        int simulateTransportDropCapperFinishTurn(
            TilePoint propTile,
            int arrT,
            int capPts,
            int minFinish,
            int capKi,
            double capHp,
            int virtualTemplateIdx,
            int virtualCapTurns,
            bool isSilo,
            bool forEnemy,
            qint32 transportOwnerId,
            std::span<const int> convoyGuardAttackers,
            std::span<const DropLiveUnitView> liveUnits,
            std::span<const std::uint8_t> friendlyOccCell,
            std::span<const std::uint8_t> enemyOccCell) const;

        std::optional<MilliFunds> computeTransportContinuationValue(const ReplyPassEvaluation & eval,
                                                     std::span<const int> vacateKills = {},
                                                     std::span<const int> deterredShooters = {},
                                                     const PostReplyBoardState * stateOverride = nullptr,
                                                     const MilliFunds * minNetForPrune = nullptr,
                                                     bool * prunedBeforeEnemyOut = nullptr,
                                                     MilliFunds * ownValOut = nullptr) const;

        // Shared weapon, path, occupancy, and escape primitives.
        double maxWeaponBaseDamageUncached(int attackerKi, int defenderKi, int range,
                                           bool ignoreZeroAmmo = false) const;
        double maxWeaponBaseDamage(int attackerKi, int defenderKi, int range) const;
        double queryEnvWeaponDamage(int attackerKi, TilePoint tile) const;
        std::optional<double> queryEnvWeaponByTerrainIdx(int attackerKi, int terrainIdx) const;
        std::pair<int, int> unitAttackRangeUncached(int ki) const;
        std::pair<int, int> unitAttackRange(int ki) const;
        bool unitHasNativeWeapon(int unitKi) const;
        bool unitCanMoveAndFire(int ki) const;
        bool unitCanCounterOnRangeAttacks(int ki) const;
        bool unitCanCounterAtDistance(int defenderKi, int fireDist) const;
        int effectiveGridId(int gridId) const;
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
        int cachedGridSetPathDistance(std::span<const std::vector<std::int32_t>> table,
                                      std::span<const TilePoint> fallbackTargets, int ki, TilePoint dest) const;
        bool canUnitReachAttack(int ki, TilePoint from, TilePoint target, int moveBudget,
                                int minRange, int maxRange) const;

        std::vector<TilePoint> screenFootprint(std::span<const int> choices, const ReplyPassEvaluation * replay) const;
        std::optional<int> indirectScreenContactCountWithKilled(
            int ownKi, TilePoint ownPos, std::span<const TilePoint> placement,
            std::span<const std::uint8_t> killed, bool anyKilled) const;
        std::optional<std::int64_t> quoteGeodesicProgress(
            std::span<const int> choices, const ReplyPassEvaluation * replay) const;
        std::optional<std::int64_t> quoteIndirectScreenProgress(
            std::span<const int> choices, const ReplyPassEvaluation * replay) const;
        void populateGeoKilled(std::span<const int> choices, const ReplyPassEvaluation * replay,
                               std::vector<std::uint8_t> & killed, bool & anyKilled) const;
        std::uint32_t populateGeoTransportGen(std::span<const int> choices) const;
        bool hasAnyExposedActiveCapper(std::span<const int> choices) const;
        void fillKilledEnemiesInChoices(std::span<const int> choices, std::vector<std::uint8_t> & killed,
                                        bool & anyKilled) const;
        void populateEvalSnapshot(const ReplyPassEvaluation & eval) const;
        std::vector<std::uint8_t> killedEnemiesInChoices(std::span<const int> choices) const;
        bool resolveSurvivingEnemyState(const ReplyPassEvaluation & eval, int eKi, bool hasSnap,
                                        std::uint32_t snapGen, double & hpOut, bool & firedE0Out,
                                        TilePoint & posOut) const;

        std::uint32_t nextBfsGen() const;
        std::uint32_t nextOccFriendlyGen() const;
        std::uint32_t nextOccEnemyGen() const;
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

        std::vector<SurvivingStealthFriendly> collectSurvivingStealthFriendlies(
            const ReplyPassEvaluation & eval, std::span<const int> vacateKills,
            std::span<const int> deterredShooters) const;
        void prewarmRepairReplacementPaths(StaticCache & cache);
        int deployTurnsFromFactories(int ki, TilePoint tile, int horizon) const;

        UnifiedTeamScore evaluateCore(std::span<const int> choices, const UnifiedTeamScore * pruneFloor,
                                      ReplyPassEvaluation * economicOut,
                                      std::span<const CombatFireOrder> fireOrdersOverride,
                                      bool useDefaultFireOrders,
                                      std::vector<WorkerEvalResult::PolicyStep> * policyTraceOut,
                                      WorkerTieBreakOut * tieBreakOut);

        // Worker-owned backing state must precede reference members m_local, m_actingBoard, and m_work.
        std::shared_ptr<CombatTerrain> m_workerOwnedLocal;
        std::unique_ptr<ReplyBoard> m_workerOwnedBoard;
        std::int64_t m_workerOwnedWork{0};
        bool m_isWorkerClone{false};
        bool m_allowMainThreadCallbacks{true};
        mutable bool m_workerNeedsMainThread{false};
        mutable bool m_strategicTravelBudgetExhausted{false};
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
        const UnifiedProductionModel * m_productionModel{nullptr};

        std::size_t m_unitCount{0};
        std::size_t m_cellCount{0};
        struct PrewarmedCombatTables
        {
            struct RingProfile
            {
                int effGrid{0};
                int minRange{1};
                int maxRange{1};
                friend bool operator==(const RingProfile &, const RingProfile &) = default;
            };
            struct StepProfile
            {
                int effGrid{0};
                int movePoints{1};
                friend bool operator==(const StepProfile &, const StepProfile &) = default;
            };
            struct IndirectSpan
            {
                int minR{0};
                int maxR{-1};
                std::size_t offset{0};
            };
            struct OwnFireCacheKey
            {
                int actor{0};
                int fromX{0};
                int fromY{0};
                int target{0};
                std::uint64_t actorHpBits{0};
                std::uint64_t targetHpBits{0};
                int targetAmmo0{0};
                int targetAmmo1{0};

                auto operator<=>(const OwnFireCacheKey &) const = default;
            };
            struct OwnFireCacheKeyHash
            {
                std::size_t operator()(const OwnFireCacheKey & k) const noexcept
                {
                    std::size_t h = hashCombine(0, static_cast<std::size_t>(k.actor));
                    h = hashCombine(h, static_cast<std::size_t>(k.fromX));
                    h = hashCombine(h, static_cast<std::size_t>(k.fromY));
                    h = hashCombine(h, static_cast<std::size_t>(k.target));
                    h = hashCombine(h, static_cast<std::size_t>(k.actorHpBits));
                    h = hashCombine(h, static_cast<std::size_t>(k.targetHpBits));
                    h = hashCombine(h, static_cast<std::size_t>(k.targetAmmo0));
                    return hashCombine(h, static_cast<std::size_t>(k.targetAmmo1));
                }
            };

            std::size_t unitCount{0};
            std::size_t cellCount{0};
            int width{0};
            int height{0};
            std::size_t flatGridCount{0};
            std::vector<int> gridMinStepCost;
            std::vector<int> gridMaxFiniteCost;
            std::vector<std::vector<std::int32_t>> flatTileDist;
            std::vector<std::vector<std::int32_t>> flatTileAdjDist;
            std::vector<RingProfile> ringProfiles;
            std::vector<std::vector<std::int32_t>> flatRingDist;
            std::vector<StepProfile> stepProfiles;
            std::vector<std::vector<std::int32_t>> flatTurnStepped;
            std::size_t breakableTerrainCount{0};
            std::vector<int> terrainIdxByCell;
            std::vector<double> envWeaponByAttackerTerrain;
            std::vector<int> terrainDefFlat;
            std::vector<std::uint8_t> enemyCoastTileMask;
            std::shared_ptr<const TownDefenseGrid> defenseGrid;
            TeamValueDetail::DefenseBoard flatDefense;
            bool hasFlatDefense{false};
            std::vector<std::int32_t> propIdxByCell;
            std::size_t propCount{0};
            std::vector<std::uint8_t> canRepairByUnitProp;
            bool hasCanRepairTable{false};
            std::vector<std::uint8_t> repairStepsByUnitProp;
            bool hasRepairStepsTable{false};
            std::vector<double> weaponRange1;
            std::vector<std::uint8_t> weaponRange1Valid;
            std::vector<std::array<double, 2>> weaponSlotsRange1;
            std::vector<std::uint8_t> weaponSlotsRange1Valid;
            std::vector<IndirectSpan> indirectSpans;
            std::vector<double> weaponIndirect;
            std::vector<std::uint8_t> weaponIndirectValid;
            std::vector<std::array<double, 2>> weaponSlotsIndirect;
            std::vector<std::uint8_t> weaponSlotsIndirectValid;
            mutable bool ownFireFrozenForBatch{false};
            mutable std::shared_mutex ownFireMutex;
            mutable std::unordered_map<OwnFireCacheKey, OwnFireReport, OwnFireCacheKeyHash> ownFireCache;

            static OwnFireCacheKey makeOwnFireKey(int a, TilePoint from, int b, double actorHp,
                                                  double targetHp, std::array<int, 2> targetAmmo) noexcept
            {
                return OwnFireCacheKey{
                    a, from.x, from.y, b,
                    std::bit_cast<std::uint64_t>(actorHp),
                    std::bit_cast<std::uint64_t>(targetHp),
                    targetAmmo[0], targetAmmo[1]};
            }

            bool tryDefense(int ki, TilePoint at, TerrainDefenseRule & out) const;
            bool tryCanRepair(int ki, TilePoint tile, bool & out) const;
            bool tryRepairSteps(int ki, TilePoint tile, std::int32_t & out) const;
            bool tryWeapon(int a, int b, int dist, double & out) const;
            bool tryWeaponSlots(int a, int b, int dist, std::array<double, 2> & out) const;
            bool tryEnvWeapon(int ki, TilePoint tile, double & out) const;
            bool tryOwnFire(int a, TilePoint from, int b, double actorHp,
                            double targetHp, std::array<int, 2> targetAmmo, OwnFireReport & out) const;
            void storeOwnFire(int a, TilePoint from, int b, double actorHp,
                              double targetHp, std::array<int, 2> targetAmmo, const OwnFireReport & report) const;
        };

        struct OccReachState;

        struct FastCache
        {
            F1RetaliationResult primaryF1Scratch;
            F1RetaliationResult branchF1Scratch;
            ActivationField strategicTravel;
            std::array<std::vector<std::uint32_t>, TeamValueDetail::DIAL_BUCKET_COUNT> revDialBuckets;
            std::array<std::vector<std::uint32_t>, TeamValueDetail::DIAL_BUCKET_COUNT> floodDialBuckets;
            std::uint32_t curVacIdxGen{0};
            std::vector<std::uint32_t> vacFriendlyIdxGen;
            std::vector<std::size_t> vacFriendlyIdx;
            std::vector<std::uint32_t> vacEnemyIdxGen;
            std::vector<std::size_t> vacEnemyIdx;
            std::uint32_t curKilledDmgGen{0};
            std::vector<std::uint32_t> killedDmgGen;
            std::vector<std::int32_t> killedDmgByKi;
            std::uint32_t curStratGen{0};
            std::vector<std::uint32_t> stratWitnessGen;
            std::vector<std::int32_t> stratWitnessTurn;
            std::vector<std::int32_t> stratWitnessRow;
            std::vector<std::uint32_t> stratEnemyOccGen;
            std::vector<int> gridMinStepCost;
            std::vector<int> gridMaxFiniteCost;
            std::vector<std::uint32_t> unscreenedApproachOccupancy;
            std::vector<std::uint8_t> geoKilledScratch;
            std::vector<GeoCapperChoiceRef> geoCappersScratch;
            std::vector<GeoCapPropPair> geoPairsScratch;
            std::vector<std::uint8_t> geoCapAssigned;
            std::vector<std::uint8_t> geoPropAssigned;
            std::vector<GeoCapperChoiceRef> lastGeoCappers;
            std::int64_t lastGeoCapperProgress{0};
            bool hasLastGeoCappers{false};
            std::uint32_t curGeoTrGen{0};
            std::vector<std::uint32_t> geoLoadGen;
            std::vector<std::uint32_t> geoUnloadGen;
            std::vector<std::uint32_t> geoUnloadedCargoGen;
            std::vector<TilePoint> geoUnloadedCargoTile;
            std::vector<std::pair<TacticalReply, int>> policiesScratch;
            std::vector<ReplyPassEvaluation> seenOutcomesScratch;
            std::vector<std::pair<MilliFunds, int>> exposedRankedScratch;
            std::vector<int> exposedScratch;
            std::vector<std::uint8_t> openSitesOccScratch;
            std::vector<TilePoint> openSitesTileScratch;
            std::vector<std::pair<std::int32_t, double>> safeEndThreatsScratch;
            std::vector<TilePoint> pullbackEscScratch;
            std::vector<TilePoint> pullbackSurvEscScratch;
            std::vector<std::vector<TilePoint>> pullbackDefEscCache;
            std::vector<std::uint8_t> pullbackDefEscReady;
            struct CoverSquareBounds
            {
                MilliFunds lower{0};
                MilliFunds upper{std::numeric_limits<MilliFunds>::max()};
            };
            std::uint32_t curCoverSqGen{0};
            std::vector<std::uint32_t> coverSqGen;
            std::vector<CoverSquareBounds> coverSqBounds;
            std::uint32_t curCoverSqFullGen{0};
            std::vector<std::uint32_t> coverSqGenFull;
            std::vector<CoverSquareBounds> coverSqBoundsFull;
            std::vector<std::pair<MilliFunds, std::size_t>> wingmanThreatsScratch;
            struct ForwardCombatScratch;
            std::shared_ptr<ForwardCombatScratch> fwdScratch;
            std::shared_ptr<CoverEvalScratch> coverScratch;
            std::uint32_t curTrSeenCapperGen{0};
            std::vector<std::uint32_t> trSeenCapperGen;
            std::vector<int> ferryPropGuardClearTurn;
            std::vector<std::vector<int>> ferryPropBombardGuardKis;
            std::uint32_t curRepairTileBlockedGen{0};
            std::vector<std::uint32_t> repairTileBlockedGen;
            std::vector<int> blockedCoverArrive;
            std::vector<std::int32_t> lastNodePokeExtraTurns;
            std::vector<std::int32_t> lastNodePokeFinalSteps;
            std::shared_ptr<OccReachState> friendlyReach;
            std::shared_ptr<OccReachState> enemyReach;
            std::shared_ptr<TransportMemoState> transportMemo;
            std::shared_ptr<StockMemoState> stockMemo;
            std::shared_ptr<ForwardCombatMemoState> forwardMemo;
            std::uint32_t curStratTargetGen{0};
            std::vector<std::uint32_t> stratTargetIdxGen;
            std::vector<std::size_t> stratTargetIdx;
            std::uint64_t strategicTravelHits{0};
            std::uint64_t strategicTravelMisses{0};
            std::uint64_t trValHits{0};
            std::uint64_t trValMisses{0};
            struct ForwardFlowMemo
            {
                TeamValueDetail::BipartiteFlowScratch scratch;
                std::vector<TeamValueDetail::BipartiteFlowArc> arcs;
                std::optional<MilliFunds> total;
            };
            ForwardFlowMemo openingFlow;
            ForwardFlowMemo replyFlow;
            struct OpenSiteCacheKey
            {
                DynamicBitMask openMask;
                MilliFunds spendable{0};
                bool forEnemy{false};
                friend bool operator==(const OpenSiteCacheKey &, const OpenSiteCacheKey &) = default;
            };
            struct OpenSiteCacheKeyHash
            {
                std::size_t operator()(const OpenSiteCacheKey & k) const noexcept
                {
                    const std::size_t h = hashCombine(
                        DynamicBitMask::hashMask(k.openMask.lo, k.openMask.hi), static_cast<std::size_t>(k.spendable));
                    return hashCombine(h, static_cast<std::size_t>(k.forEnemy ? 1U : 0U));
                }
            };
            struct BatchOpenSiteDedup;
            std::unordered_map<OpenSiteCacheKey, MilliFunds, OpenSiteCacheKeyHash> openSiteValueCache;
            std::unordered_map<OpenSiteCacheKey, std::int64_t, OpenSiteCacheKeyHash> openSiteWorkUsed;
            std::shared_ptr<BatchOpenSiteDedup> batchOpenSiteDedup;
            std::shared_ptr<PathCacheDelta> workerPathCache;
            std::shared_ptr<PathCacheDelta> workerPathDelta;
            PostReplyBoardState postReplyState;
            PostReplyBoardState evalStateScratch;
            PostReplyBoardState postF1StateScratch;

            struct OvermatchState
            {
                std::vector<MilliFunds> friendlyOvermatchLoss;
                std::vector<int> friendlyOvermatchTurn;
                std::vector<double> friendlyPostF1Hp;
                std::vector<double> friendlyCausalPostHp;
                std::vector<int> friendlyCausalTurn;
                std::vector<std::uint8_t> friendlyConcededMask;
                std::vector<std::uint8_t> friendlyUncommittedMask;
                std::vector<MilliFunds> enemyOvermatchLoss;
                std::vector<int> enemyOvermatchTurn;
                std::vector<double> enemyPostF1Hp;
                std::vector<double> enemyCausalPostHp;
                std::vector<int> enemyCausalTurn;
                std::vector<std::uint8_t> enemyConcededMask;
                std::vector<std::uint8_t> enemyUncommittedMask;
            };
            OvermatchState overmatch;
            bool hasRefilledAmmo{false};
            std::vector<std::uint8_t> ammoRefilledMask;
        };

        std::shared_ptr<const StaticCache> m_static;

        mutable std::vector<std::int32_t> m_bfsDist;
        mutable std::vector<std::uint32_t> m_bfsGen;
        mutable std::uint32_t m_curBfsGen{0};
        mutable std::vector<TilePoint> m_escapeTilesScratch;
        mutable std::vector<std::uint32_t> m_occFriendlyGen;
        mutable std::vector<int> m_occFriendlyKi;
        mutable std::uint32_t m_curOccFriendlyGen{0};
        mutable std::vector<std::uint32_t> m_occEnemyGen;
        mutable std::vector<int> m_occEnemyKi;
        mutable std::uint32_t m_curOccEnemyGen{0};

        mutable std::vector<CapperWitnessCommitment> m_lastStockCommitments;
        mutable std::vector<EnemyNeutralCommitment> m_lastEnemyNeutralCommitments;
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
        struct EvaluationProfile;
        std::unique_ptr<EvaluationProfile> m_evaluationProfile;

        mutable std::shared_ptr<FastCache> m_fast;
        std::shared_ptr<const PrewarmedCombatTables> m_prewarmed;
        struct SharedPathCache;
        mutable std::shared_ptr<SharedPathCache> m_sharedPathCache;
        bool m_combatTablesPrewarmed{false};
        bool m_disableF1Pruning{false};
        std::uint64_t m_stockBaselineVersion{0};
        std::uint64_t m_primaryEpoch{1};
        std::uint64_t m_tieBreakEpoch{1};
        std::uint64_t m_committedStateEpoch{1};

        // Shared helpers across physical TU shards.
        friend struct PathsHelper;
        friend struct CombatHelper;
        friend struct ForwardCombatHelper;
        friend struct StockHelper;
        friend struct TransportHelper;
        friend struct EvalCoreHelper;
        struct SharedPathCacheDeleter;
        static std::shared_ptr<OccReachState> createOccReachState(std::size_t unitCount);
        static void resetOccReachState(OccReachState * state);
        static std::shared_ptr<TransportMemoState> createTransportMemoState();
        static void clearTransportMemoState(TransportMemoState * state);
        static void beginWorkerTransportEval(TransportMemoState * state);
        static std::shared_ptr<TransportMemoState> extractWorkerTransportDelta(TransportMemoState * state);
        static void mergeTransportMemoDelta(TransportMemoState * dst, const TransportMemoState * delta);
        static std::shared_ptr<StockMemoState> createStockMemoState();
        static void clearStockMemoState(StockMemoState * state);
        static void beginWorkerStockEval(StockMemoState * state);
        static std::shared_ptr<StockMemoState> extractWorkerStockDelta(StockMemoState * state);
        static void mergeStockMemoDelta(StockMemoState * dst, const StockMemoState * delta);
        static std::shared_ptr<ForwardCombatMemoState> createForwardMemoState();
        static void clearForwardMemoState(ForwardCombatMemoState * state);
        static void beginWorkerForwardEval(ForwardCombatMemoState * state);
        static std::shared_ptr<ForwardCombatMemoState> extractWorkerForwardDelta(ForwardCombatMemoState * state);
        static void mergeForwardMemoDelta(ForwardCombatMemoState * dst, const ForwardCombatMemoState * delta);
        static std::shared_ptr<OpenSiteMemoDelta> extractWorkerOpenSiteDelta(FastCache * fast);
        static bool hasOpenSiteMemoCollision(const FastCache * dst, const OpenSiteMemoDelta * delta);
        static std::int64_t openSiteMemoCollisionWork(const FastCache * dst, const OpenSiteMemoDelta * delta);
        static void mergeOpenSiteMemoDelta(FastCache * dst, const OpenSiteMemoDelta * delta);
        static void setBatchOpenSiteDedup(FastCache * fast, bool active);
        static void resetWorkerPathDelta(std::shared_ptr<PathCacheDelta> & slot);
        static std::shared_ptr<PathCacheDelta> extractWorkerPathDelta(std::shared_ptr<PathCacheDelta> & slot);
        void mergePathCacheDelta(const PathCacheDelta * delta);
        void setSharedPathFrozen(bool frozen) const;
        void initSharedPathCache();
        void prewarmSharedPathTables();
    };
}
