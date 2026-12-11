#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <queue>
#include <span>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ai/coordinator/opentacticalrefinement.h"
#include "ai/coordinator/unifiedteamsearch.h"
#include "game/GameEnums.h"

namespace Coordinator
{
    inline constexpr std::size_t UNIFIED_PARALLEL_CHUNK_SIZE = 8U;
    inline constexpr std::size_t UNIFIED_MIN_PARALLEL_BATCH = 2U;
    inline constexpr std::int64_t UNIFIED_PREWARM_OPEN_SITE_MIN_WORK = 10000;
    inline constexpr std::uint64_t TEAM_HASH_OFFSET_BASIS = 14695981039346656037ULL;
    inline constexpr std::uint64_t TEAM_HASH_PRIME = 1099511628211ULL;
    inline constexpr std::uint64_t NOOP_MEMO_TILE_BITS = 16U;
    inline constexpr std::uint64_t NOOP_MEMO_COORD_MASK = 0xFFFFULL;
    inline constexpr int FACTORY_BLOCKER_PRIORITY_TIER = 0;
    inline constexpr int POSITIVE_FIRE_PRIORITY_TIER = 1;
    inline constexpr int EXPOSED_COMBAT_PRIORITY_TIER = 2;
    inline constexpr int SAFE_COMBAT_PRIORITY_TIER = 3;
    inline constexpr int ACTIVE_CAPPER_PRIORITY_TIER = 4;
    inline constexpr int SURPLUS_CAPPER_PRIORITY_TIER = 5;
    inline constexpr unsigned REGIME_SHIFT_OFF_PROP = 3U;
    inline constexpr unsigned REGIME_SHIFT_OFF_FAC = 4U;
    inline constexpr unsigned REGIME_SHIFT_IN_RING = 5U;
    inline constexpr unsigned REGIME_SHIFT_ORIGIN = 6U;
    inline constexpr unsigned REGIME_SHIFT_STARS = 7U;
    inline constexpr unsigned REGIME_SHIFT_DEF_STARS = 8U;
    inline constexpr unsigned REGIME_SHIFT_SAFE = 12U;
    inline constexpr unsigned BLOCKED_FIRE_KEY_SHIFT = 32U;
    inline constexpr std::size_t REGIME_HASH_TARGET_PRIME = 83492791U;

    using SearchPhaseProfile = std::function<void(const char *, const std::function<void()> &)>;

    bool isMultiOrSingleUnloadBundle(const ActionBundle & b);

    template <typename Fn>
    void forEachUnloadTile(const MasterCandidate & c, Fn && fn)
    {
        if (!isMultiOrSingleUnloadBundle(c.source.bundle))
        {
            return;
        }
        bool emittedAny = false;
        const auto & comps = c.source.bundle.components;
        for (std::size_t i = 0; i < comps.size(); ++i)
        {
            TilePoint uTile = comps[i].service.unloadTile;
            if (uTile == INVALID_TILE && comps.size() == 1)
            {
                uTile = c.target;
            }
            if (uTile == INVALID_TILE)
            {
                continue;
            }
            bool dup = false;
            for (std::size_t j = 0; j < i; ++j)
            {
                TilePoint prev = comps[j].service.unloadTile;
                if (prev == INVALID_TILE && comps.size() == 1)
                {
                    prev = c.target;
                }
                if (prev == uTile)
                {
                    dup = true;
                    break;
                }
            }
            if (dup)
            {
                continue;
            }
            emittedAny = true;
            fn(uTile);
        }
        if (!emittedAny && c.target != INVALID_TILE)
        {
            fn(c.target);
        }
    }

    template <typename Fn>
    void forEachConditionalUnloadPassKi(const MasterActor & trAct, const MasterCandidate & c, Fn && fn)
    {
        if (!isMultiOrSingleUnloadBundle(c.source.bundle))
        {
            return;
        }
        const auto & comps = c.source.bundle.components;
        for (const auto & comp : comps)
        {
            if (comp.service.partnerUnitId != NO_UNIT &&
                comp.service.partnerUnitId != trAct.knowledgeUnitIndex)
            {
                TilePoint uTile = comp.service.unloadTile;
                if (uTile == INVALID_TILE && comps.size() == 1)
                {
                    uTile = c.target;
                }
                fn(comp.service.partnerUnitId, uTile);
            }
        }
    }

    bool hasAnyConditionalUnload(const MasterActor & trAct, const MasterCandidate & c);
    bool isRepairOrSupportServiceKind(ServiceActionKind kind);
    bool isRepairOrSupportBundle(const ActionBundle & b);
    bool isPureWaitCandidate(const MasterCandidate & c);
    bool isInPlaceWaitCandidate(const MasterCandidate & c);
    bool tileInVec(std::span<const TilePoint> vec, TilePoint t);

    struct TeamVectorHash
    {
        std::size_t operator()(const std::vector<int> & v) const noexcept
        {
            std::uint64_t h = TEAM_HASH_OFFSET_BASIS;
            for (const int x : v)
            {
                h ^= static_cast<std::uint64_t>(static_cast<std::uint32_t>(x));
                h *= TEAM_HASH_PRIME;
            }
            return static_cast<std::size_t>(h);
        }
    };

    struct DirectRegimeKey
    {
        std::int32_t targetId{NO_UNIT};
        std::uint8_t isCap{0};
        std::uint8_t isLoad{0};
        std::uint8_t isUnload{0};
        std::uint8_t safe{0};
        std::uint8_t offProp{0};
        std::uint8_t offFac{0};
        std::uint8_t inRing{0};
        std::uint8_t isOrigin{0};
        std::int8_t defStars{0};

        bool operator==(const DirectRegimeKey &) const = default;
    };

    struct DirectRegimeKeyHash
    {
        std::size_t operator()(const DirectRegimeKey & k) const noexcept
        {
            std::size_t h = static_cast<std::size_t>(k.targetId) * REGIME_HASH_TARGET_PRIME;
            h ^= (static_cast<std::size_t>(k.isCap) << 1) ^
                 (static_cast<std::size_t>(k.isLoad) << 2) ^
                 (static_cast<std::size_t>(k.isUnload) << REGIME_SHIFT_OFF_PROP) ^
                 (static_cast<std::size_t>(k.offProp) << REGIME_SHIFT_OFF_FAC) ^
                 (static_cast<std::size_t>(k.offFac) << REGIME_SHIFT_IN_RING) ^
                 (static_cast<std::size_t>(k.inRing) << REGIME_SHIFT_ORIGIN) ^
                 (static_cast<std::size_t>(k.isOrigin) << REGIME_SHIFT_STARS) ^
                 (static_cast<std::size_t>(static_cast<std::uint8_t>(k.defStars)) << REGIME_SHIFT_DEF_STARS) ^
                 (static_cast<std::size_t>(k.safe) << REGIME_SHIFT_SAFE);
            return h;
        }
    };

    struct IncrementalTeamIndex
    {
        const MasterAssignmentProblem & problem;
        const CombatTerrain & local;
        int width{0};
        int height{0};
        std::size_t cellCount{0};
        std::vector<int> occCount;
        std::vector<int> occSlotSum;
        std::vector<std::int32_t> targetHpByKi;
        std::vector<std::int64_t> teamDmgByKi;
        std::vector<std::int64_t> teamNonCyclicDmgByKi;
        std::unordered_map<std::int32_t, int> kiByEngineId;
        std::unordered_map<std::int32_t, std::int32_t> targetHpByEngineId;
        std::unordered_map<std::int32_t, std::int64_t> extraDmgByEngineId;
        std::unordered_map<std::int32_t, std::int64_t> extraNonCyclicDmgByEngineId;
        std::vector<int> slotOpt;
        std::vector<int> slotTargetKi;
        std::vector<std::int32_t> slotTargetEngineId;
        std::vector<std::int32_t> slotFireDmg;
        std::vector<std::uint8_t> slotSelfReq;

        IncrementalTeamIndex(const MasterAssignmentProblem & prob,
                             const BattlefieldKnowledge & knowledge,
                             const CombatTerrain & terrain,
                             std::span<const int> initialTeam);

        bool onGrid(TilePoint t) const
        {
            return t.x >= 0 && t.y >= 0 && t.x < width && t.y < height;
        }

        std::size_t cellIndex(TilePoint t) const
        {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(t.x);
        }

        std::int32_t targetHpStepsFor(std::int32_t engineId) const;
        int findKiByEngineId(std::int32_t engineId) const;
        void applySlotDelta(int slot, int opt, int sign);
        void rebuild(std::span<const int> team);
        void updateSlot(int slot, int opt);
        void syncTeam(std::span<const int> team);
        int occupantSlotAt(std::span<const int> team, TilePoint tile, int skipSlot) const;
        bool destinationTaken(std::span<const int> team, int skipSlot, TilePoint tile) const;
        bool isEnemyKilled(int skipSlot, int enemyKi) const;
        int countLiveShooters(const MasterCandidate & c) const;
        bool isSafe(const MasterCandidate & c, int skipSlot) const;
        std::int64_t totalDmgOn(std::int32_t reqId, int skipSlot = -1) const;
        bool breakthroughDepsMet(int skipSlot, const MasterCandidate & c) const;
    };

    struct DisplacementTileOccupant
    {
        std::pair<std::int32_t, std::int32_t> coordinates;
        int slot;
    };

    using CaptureRankTuple = std::tuple<int, int, int, int, int, qint32, int, MilliFunds>;
    using VacateRankKey = std::tuple<int, int, int, int, int, int, int, int>;
    using PosRankTuple = std::tuple<int, int, int, int>;
    using StagingKeyTuple = std::tuple<int, MilliFunds, int, int, int, int>;

    CaptureRankTuple captureSeedRank(const MasterCandidate & c,
                                     std::span<const PropertyFacts> properties,
                                     const BattlefieldKnowledge & knowledge);
    int findStayCaptureCandidate(const MasterActor & member);
    bool stayCaptureSurvivesE0(const MasterCandidate & stayCap,
                               const IncrementalTeamIndex * indexPtr = nullptr,
                               int skipSlot = -1);
    bool isProtectedActivePartialCapture(const MasterActor & member,
                                         std::span<const PropertyFacts> properties,
                                         const BattlefieldKnowledge & knowledge);
    void assignProtectedPartialCaptures(const MasterAssignmentProblem & prob,
                                        const BattlefieldKnowledge & knowledge,
                                        std::span<const PropertyFacts> properties,
                                        std::vector<int> & seedVec);
    void vacateBlockedCapturableTiles(const MasterAssignmentProblem & prob,
                                      const BattlefieldKnowledge & knowledge,
                                      std::span<const PropertyFacts> properties,
                                      const std::vector<TilePoint> & friendlyFactories,
                                      const UnifiedTeamEvaluator & evaluator,
                                      std::vector<int> & seedVec);
    void clearFriendlyFactoriesInSeed(const MasterAssignmentProblem & prob,
                                      const UnifiedTeamEvaluator & evaluator,
                                      const std::vector<TilePoint> & friendlyFactories,
                                      bool preferUnownedFactory,
                                      std::vector<int> & seedVec);

    struct KeyedFireScratch
    {
        MilliFunds key{0};
        bool safe{false};
        std::size_t origIndex{0};
        int opt{0};
    };

    struct SlotPrioKey
    {
        int tier{0};
        MilliFunds stake{0};
        int optCount{0};
        MilliFunds slot{0};
        auto operator<=>(const SlotPrioKey &) const = default;
    };

    int openRefinementOccupantSlot(
        const MasterAssignmentProblem & problem, std::span<const int> team, int skipSlot, TilePoint tile);

    struct CachedThreatEntry
    {
        MilliFunds stake{0};
        TilePoint tile{INVALID_TILE};
        int ownerSlot{-1};
    };

    struct SeedEntry
    {
        std::vector<int> team;
        SeedKind kind{SeedKind::StartingTeam};
    };

    struct UnifiedSearchContext
    {
        const MasterAssignmentProblem & problem;
        const BattlefieldKnowledge & knowledge;
        const PropertyStockField & field;
        std::span<const PropertyFacts> properties;
        CombatTerrain & local;
        const ReplyBoard & actingBoard;
        std::span<const int> startingTeam;
        std::span<const int> stockProposed;
        std::int64_t replayTariff;
        std::int64_t & work;
        UnifiedTeamEvaluator & evaluator;
        UnifiedAllowedFn allowedByPriorFn;
        UnifiedTeamSearchResult & out;

        IncrementalTeamIndex teamIndex;
        std::vector<int> slotByKi;
        std::unordered_map<std::int32_t, int> slotByEngineId;
        std::vector<int> conditionalUnloadActors;
        std::vector<int> supportServiceActors;
        std::vector<int> forwardLoadActors;

        std::vector<TilePoint> friendlyFactories;
        std::vector<TilePoint> enemyFactories;
        std::vector<TilePoint> unownedProps;
        std::vector<TilePoint> unownedFactories;
        std::vector<TilePoint> unownedStrategicProps;
        std::vector<TilePoint> friendlyRepairSites;
        std::vector<TilePoint> enemyHqs;
        std::vector<TilePoint> ownHqs;
        std::vector<TilePoint> enemyPositions;
        std::vector<TilePoint> allObjectiveTiles;
        std::vector<TilePoint> threatenedOwnHqs;

        std::vector<std::uint8_t> staticProtectedPartialCapSlots;
        std::unordered_map<int, ActivationField> originActivationByKi;
        ActivationField dropActivationScratch;
        std::unordered_map<std::uint64_t, bool> noopSameTurnMemo;

        ReplyPassEvaluation bestEconEval;
        int searchThreads{1};
        std::int64_t workBeforeSeeds{0};
        std::int64_t sweepWorkFloor{0};
        int maxEvals{std::numeric_limits<int>::max()};
        struct LosingTeamEntry
        {
            std::uint64_t tieBreakEpoch{0};
            UnifiedTeamScore::PrimaryRankingKey primaryUpperBound{};
        };
        std::vector<UnifiedTeamEvaluator::WorkerEvalScratch> workerScratches;
        std::vector<std::vector<int>> workerTrialBufs;
        std::vector<std::vector<int>> batchPrewarmTrialsBuf;
        std::vector<UnifiedTeamEvaluator::WorkerEvalResult> batchResults;
        std::unordered_map<std::vector<int>, LosingTeamEntry, TeamVectorHash> evaluatedLosingTeams;
        std::uint64_t losingTeamsEpoch{0};
        bool trackLosingTeams{false};
        std::vector<int> trialBuf;

        int gridWidth{0};
        int gridHeight{0};
        std::size_t gridCells{0};
        std::vector<std::uint8_t> friendlyFactoryMask;
        std::vector<std::uint8_t> enemyFactoryMask;
        bool hasActiveHazard{false};
        std::vector<std::uint8_t> activeHazardMask;
        std::vector<TilePoint> offGridHazards;
        std::vector<int> propIndexByCell;
        std::vector<std::uint32_t> capturableDestStamp;
        std::uint32_t curCapStamp{0};

        struct CachedVacateRank
        {
            std::uint64_t teamVersion{0};
            VacateRankKey rank;
        };
        mutable std::uint64_t vacateEnemyVersion{0};
        mutable std::vector<TilePoint> vacateEnemies;
        mutable std::vector<std::vector<CachedVacateRank>> vacateRanksBySlot;

        static constexpr int MULTI_OCCUPANT_CELL = NO_REPLY_PASS_ACTOR - 1;

        struct DisplacementScratch
        {
            std::vector<std::uint8_t> locked;
            std::vector<TilePoint> claimedTiles;
            std::vector<std::uint32_t> claimedGridStamp;
            std::vector<TilePoint> claimedOffGrid;
            std::uint32_t claimedGen{0};
            std::vector<int> displacedSlots;
            std::vector<std::uint32_t> displacedStamp;
            std::uint32_t displacedGen{0};
            std::vector<std::uint32_t> visitedStamp;
            std::uint32_t visitedGen{0};
            std::vector<int> parentSlot;
            std::vector<int> parentOpt;
            std::vector<int> bfsQueue;
            std::vector<std::uint32_t> ancestorGridStamp;
            std::vector<TilePoint> ancestorOffGrid;
            std::uint32_t ancestorGen{0};
            std::vector<std::uint32_t> edgeStamp;
            std::uint32_t edgeGen{0};
            std::vector<VacateRankKey> bestEdgeKey;
            std::vector<int> bestEdgeOpt;
            std::vector<std::pair<int, int>> chainMoves;
            std::vector<std::uint32_t> finalOccGridStamp;
            std::vector<TilePoint> finalOccOffGrid;
            std::uint32_t finalOccGen{0};
        };

        std::vector<int> order;
        std::vector<SlotPrioKey> prioBySlot;
        std::uint64_t bestTeamVersion{1};
        mutable std::uint64_t displacementOccupancyVersion{0};
        mutable std::vector<DisplacementTileOccupant> displacementOccupants;
        mutable std::vector<std::uint32_t> dispCellStamp;
        mutable std::vector<int> dispCellSlot;
        mutable std::uint32_t dispOccupancyGen{0};
        mutable bool dispBaseTeamHasNoOverlap{false};
        mutable DisplacementScratch dispScratch;
        mutable std::vector<std::uint32_t> blockedTileStamp;
        mutable std::vector<std::size_t> blockedTileIdx;
        mutable std::uint32_t blockedTileGen{0};
        std::uint64_t lastDescentVersion{0};
        std::uint64_t lastVacateVersion{0};
        std::uint64_t lastCoupledVersion{0};
        std::uint64_t econEvalVersion{1};
        std::uint64_t cachedThreatVersion{0};
        std::vector<CachedThreatEntry> cachedThreatEntries;
        std::uint64_t cachedFiringTilesVersion{0};
        std::vector<TilePoint> cachedUniqueFiringTiles;

        std::vector<int> partialCapStayOptBySlot;
        std::vector<TilePoint> partialCapOriginBySlot;

        std::vector<std::uint8_t> slSeen;
        std::vector<int> slotKillerOpt;
        std::vector<int> slFires;
        std::vector<int> slPositionals;
        std::vector<TilePoint> slOffGridCapturableDests;
        std::vector<KeyedFireScratch> slKeyedFires;
        std::vector<int> slSeenFireTargets;
        std::vector<int> slSafePositionals;
        std::vector<int> slExposedPositionals;
        std::vector<PosRankTuple> slExposedRanks;
        std::vector<std::pair<PosRankTuple, std::size_t>> slPosKeyed;
        std::vector<int> slPosSorted;
        std::vector<std::pair<StagingKeyTuple, int>> slStagingRanked;

        struct EnemyBasinEntry
        {
            std::int32_t engineUnitId{NO_UNIT};
            std::int32_t enemyKi{NO_UNIT};
            TilePoint tile{INVALID_TILE};
            std::int32_t movement{0};
            int minR{0};
            int maxR{0};
            std::vector<int> actorSlots;
        };

        std::vector<int> releasedByHandoff;
        std::vector<std::vector<int>> directPeerSlots;
        std::vector<std::pair<std::uint64_t, int>> factorTileSlots;
        std::vector<EnemyBasinEntry> enemyBasins;
        std::vector<std::vector<std::size_t>> enemyBasinIndicesBySlot;
        std::vector<int> stockActorSlots;
        std::vector<int> transportActorSlots;
        std::vector<int> repairActorSlots;
        std::vector<int> ownFactoryServiceActorSlots;
        std::vector<int> enemyFactoryActorSlots;
        std::vector<int> ownCaptureRiskActorSlots;
        std::vector<int> enemyHqCaptureActorSlots;
        std::vector<std::uint8_t> dirtyDescentSlots;
        std::vector<int> lastDescentTeam;
        std::vector<CombatFireOrder> lastDescentFireOrders;
        UnifiedTeamScore lastDescentScore;
        bool hasLastDescentState{false};
        std::vector<std::uint8_t> dirtyCoupledSlots;
        std::vector<int> lastCoupledTeam;
        std::vector<CombatFireOrder> lastCoupledFireOrders;
        UnifiedTeamScore lastCoupledScore;
        bool hasLastCoupledState{false};
        std::vector<std::uint8_t> dirtyVacateSlots;
        std::vector<std::uint64_t> slotVacateCleanVersion;
        std::uint64_t slotVacateCleanEpoch{0};
        std::vector<CombatFireOrder> slotVacateCleanFireOrders;
        std::vector<int> lastVacateTeam;
        std::vector<CombatFireOrder> lastVacateFireOrders;
        UnifiedTeamScore lastVacateScore;
        bool hasLastVacateState{false};
        bool disableDirtyDescent{false};

        UnifiedSearchContext(
            const MasterAssignmentProblem & prob,
            const BattlefieldKnowledge & know,
            const PropertyStockField & fld,
            std::span<const PropertyFacts> props,
            CombatTerrain & loc,
            const ReplyBoard & board,
            std::span<const int> startTeam,
            std::span<const int> stockProp,
            std::int64_t tariff,
            std::int64_t & workRef,
            UnifiedTeamEvaluator & evalRef,
            UnifiedAllowedFn allowFn,
            UnifiedTeamSearchResult & outRef,
            bool disableDirtyParam = false);

        bool allowedByPrior(const std::vector<int> & team) const;
        int findActorSlotByEngineId(std::int32_t engineId) const;
        bool isEnemyHqTile(TilePoint t) const;
        bool isThreatenedOwnHqTile(TilePoint t) const;
        int turnSteppedState(int unitKi, TilePoint from, TilePoint goal, bool allowAdjacent) const;
        int turnSteppedRingState(int unitKi, TilePoint from, TilePoint target, int minR, int maxR) const;
        static int stateToTurns(int state, int mp) noexcept;

        bool onSearchGrid(TilePoint t) const
        {
            return t.x >= 0 && t.y >= 0 && t.x < gridWidth && t.y < gridHeight;
        }

        std::size_t gridCell(TilePoint t) const
        {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(gridWidth) + static_cast<std::size_t>(t.x);
        }

        bool isFriendlyFactoryTile(TilePoint t) const;
        bool isEnemyFactoryTile(TilePoint t) const;
        bool isActiveHazardTile(TilePoint t) const;
        const PropertyFacts * propertyAt(TilePoint t) const;

        bool isStaticPartialCapAbandon(const MasterActor & act, const MasterCandidate & c) const;
        bool isNoopSameTurnUnload(int trKi, int passKi, TilePoint unloadTile);
        bool isDisallowedNoopCondUnload(const MasterActor & trAct, const MasterCandidate & c);
        bool areConditionalUnloadPassengersLoaded(const MasterActor & trAct, const MasterCandidate & trCand,
                                                  std::span<const int> team,
                                                  int forbiddenPassSlot = NO_REPLY_PASS_ACTOR);
        int occupantSlotInTeam(std::span<const int> team, TilePoint tile, int skipSlot,
                               std::span<const std::uint8_t> lockedMask = {}) const;
        int actorDefenseStars(int ki, TilePoint tile) const;
        bool isSupportServiceCandidateLegal(const std::vector<int> & team, int svcSlot) const;
        static TilePoint actorOriginOf(const MasterActor & a);
        TilePoint transportOriginByEngineId(std::int32_t engineUnitId) const;
        bool isForwardRendezvousLoad(const MasterCandidate & c) const;
        bool isForwardRendezvousTransportAt(const std::vector<int> & team, TilePoint passOrigin,
                                            const MasterCandidate & loadCand) const;
        bool enforceTeamActionConstraints(std::vector<int> & team) const;

        bool canParallelBatch(std::size_t itemCount) const;
        int ensureWorkerBuffers(std::size_t itemCount);
        void evaluateBatchOnPool(std::size_t itemCount,
                                 const UnifiedTeamScore * batchFloor,
                                 std::int64_t & batchStartWork,
                                 const std::function<void(std::vector<int> &, std::size_t)> & buildTrialAt);
        UnifiedTeamScore resolveBatchItem(UnifiedTeamEvaluator::WorkerEvalResult & res,
                                          std::span<const int> trial,
                                          const UnifiedTeamScore * currentFloor,
                                          const UnifiedTeamScore * batchFloor,
                                          std::int64_t batchStartWork,
                                          ReplyPassEvaluation & econOut,
                                          bool * usedWorkerOut = nullptr,
                                          bool tieBreakEpochChanged = false) const;
        void runParallelCandidates(
            std::size_t itemCount,
            UnifiedTeamScore & floorScore,
            const std::function<bool()> & checkBudget,
            const std::function<void(std::vector<int> &, std::size_t)> & applyItem,
            const std::function<bool(std::size_t, const std::vector<int> &, const UnifiedTeamScore &,
                                     ReplyPassEvaluation &&)> & onBetter);
        bool runBatchFirstImprovement(std::vector<std::vector<int>> & batchTrials);

        void setBestTeam(std::span<const int> nextTeam);
        void setBestTeamSlot(int slot, int opt);
        void setBestEconEval(ReplyPassEvaluation nextEval);
        void refreshThreatCache();
        void refreshUniqueFiringTilesCache();
        int occupantSlotAt(TilePoint tile, int skipSlot) const;
        bool isUnownedPropTile(TilePoint t) const;
        std::int32_t targetHpStepsFor(std::int32_t engineId) const { return teamIndex.targetHpStepsFor(engineId); }
        bool isSafeForBestTeam(const MasterCandidate & c, int skipSlot) const { return teamIndex.isSafe(c, skipSlot); }
        bool isSafeCand(const MasterCandidate & c) const { return teamIndex.isSafe(c, NO_REPLY_PASS_ACTOR); }
        bool breakthroughDepsMetBest(int skipSlot, const MasterCandidate & c) const;
        bool isProtectedPartialCapperAt(const MasterActor & member, TilePoint targetTile) const;
        bool isDisallowedPartialCapAbandonAt(const MasterActor & member, const MasterCandidate & c) const;

        bool canLoadOntoTransportAt(std::span<const int> team, const MasterCandidate & loadCand) const;
        bool polishSingleSlotVariant(int slot, int opt, const std::vector<CombatFireOrder> & orders);

        // Phase entry points implemented across shards:
        // unifiedteamsearch.cpp
        void initializeBaselineAndSeeds();
        void initializeSearchGeometry();

        // unifiedteamsearch_descent.cpp
        void pickBestRepairSiteOption(const MasterActor & member, int ki, const std::vector<int> & pool,
                                      std::span<const TilePoint> actorEnemies,
                                      const std::function<void(int)> & addOpt);
        bool isInF1FiringBand(TilePoint dest, std::span<const TilePoint> f1Enemies, int uMinR, int uMaxR) const;
        void addTopFrontOptionsForAnchor(const MasterActor & member, int ki, TilePoint anchor, int uMinR, int uMaxR,
                                         const std::vector<int> & pool, const std::function<void(int)> & addOpt);
        void addBestTransportTargetOption(const MasterActor & member, int ki, TilePoint tTarget,
                                          const std::vector<int> & pool, const std::function<void(int)> & addOpt);
        std::pair<int, int> addBestStealthRevealAndApproach(const MasterActor & member, int ki,
                                                            const RememberedStealthEnemy & re,
                                                            const std::vector<int> & pool,
                                                            const std::function<void(int)> & addOpt);
        void appendShortlistDirectAndStockOptions(const MasterActor & member, int slot,
                                                  const std::function<void(int)> & addOpt);
        PosRankTuple computeShortlistPosRank(const MasterActor & member, int ki, int opt, bool indirectActor,
                                             bool hasDeadF0Enemies, bool isTransportActor,
                                             TilePoint trWinningTarget, std::span<const TilePoint> actorEnemies,
                                             std::span<const TilePoint> liveActorEnemies,
                                             std::span<const TilePoint> stealthHunterBeliefTiles,
                                             int uMinR, int uMaxR);
        void sortShortlistPositionals(const MasterActor & member, int ki, std::vector<int> & list,
                                      std::vector<PosRankTuple> * outRanks, bool indirectActor, bool hasDeadF0Enemies,
                                      bool isTransportActor, TilePoint trWinningTarget,
                                      std::span<const TilePoint> actorEnemies,
                                      std::span<const TilePoint> liveActorEnemies,
                                      std::span<const TilePoint> stealthHunterBeliefTiles, int uMinR, int uMaxR);
        bool computeNeedsFuelReturn(int ki);
        void appendShortlistStrategicAndFinalPositionals(const MasterActor & member, int ki, int currentOpt,
                                                         std::span<const int> safePositionals,
                                                         std::span<const int> exposedPositionals,
                                                         std::span<const PosRankTuple> exposedRanks,
                                                         const std::function<void(int)> & addOpt);
        std::vector<int> shortlistForActor(const MasterActor & member, int slot, int currentOpt);
        void appendRepairAndSupportOptions(const MasterActor & member, int ki,
                                           const std::vector<int> & safePositionals,
                                           const std::vector<int> & exposedPositionals,
                                           bool needsFuelReturn, bool isDamaged,
                                           const std::function<void(int)> & addOpt);
        void appendSupportScreenAndThreatOptions(const MasterActor & member, int ki,
                                                 const std::vector<int> & positionals,
                                                 const std::vector<int> & safePositionals,
                                                 const std::function<void(int)> & addOpt);
        void appendFiringBandAndFrontOptions(const MasterActor & member, int ki,
                                             int uMinR, int uMaxR, bool indirectActor,
                                             const std::vector<TilePoint> & liveActorEnemies,
                                             const std::vector<int> & safePositionals,
                                             const std::vector<int> & exposedPositionals,
                                             const std::function<void(int)> & addOpt);
        void appendTransportAndStealthOptions(const MasterActor & member, int ki, bool isTransportActor,
                                              const std::vector<int> & safePositionals,
                                              const std::vector<int> & exposedPositionals,
                                              const std::function<void(int)> & addOpt);
        void addDirectPeerEdge(int slotA, int slotB);
        void buildFactorNeighbors();
        void markTileAdjDirty(TilePoint t, std::vector<std::uint8_t> * targetDirty = nullptr);
        void markScoreDeltaDirty(const UnifiedTeamScore & prevScore, const UnifiedTeamScore & nextScore,
                                 std::vector<std::uint8_t> * targetDirty = nullptr);
        void markTransitionDirty(int slot, int prevOpt, int nextOpt,
                                 const UnifiedTeamScore & prevScore, const UnifiedTeamScore & nextScore,
                                 std::vector<std::uint8_t> * targetDirty = nullptr);
        void markAllSlotsDirty(std::vector<std::uint8_t> * targetDirty = nullptr);
        bool anyDirtyDescentSlot() const;
        static bool hasGlobalScoreShift(const UnifiedTeamScore & prevScore, const UnifiedTeamScore & nextScore);
        bool isGlobalDescentChange(const UnifiedTeamScore & prevScore, const UnifiedTeamScore & nextScore,
                                   int slot, int prevOpt, int nextOpt) const;
        void syncDirtyDescentFromExternal();
        void syncDirtyCoupledSlots();
        void propagateDirtyVacateChains();
        void markVacateDeltaDirty(const std::vector<int> & prevTeam, const UnifiedTeamScore & prevScore);
        void syncLosingTeamsCache();
        bool isKnownLosingTeam(const std::vector<int> & team, bool * tieBreakDependentOut = nullptr);
        void recordLosingTeam(const std::vector<int> & team, std::uint64_t primaryEpoch,
                              std::uint64_t tieBreakEpoch, const UnifiedTeamScore & triedScore,
                              const UnifiedTeamScore & floorScore);
        void syncDirtyVacateSlots();
        void runCoordinateDescent(bool enforceSweepCap = false);

        // unifiedteamsearch_vacate.cpp
        const std::vector<TilePoint> & cachedVacateEnemies() const;
        VacateRankKey rankVacateCandidateWithEnemies(int uSlot, const MasterCandidate & c,
                                                     std::span<const TilePoint> enemiesForSlot) const;
        VacateRankKey rankVacateCandidate(int slot, int option) const;
        bool resolveDisplacementsForLockedTeam(const std::vector<int> & baseTeam,
                                               std::span<const std::pair<int, int>> lockedMoves,
                                               std::vector<int> & outTeam) const;
        void collectAugmentingVacateTrials(int slotA, int optA, int slotB,
                                           std::vector<std::vector<int>> & outTrials);
        void runUnownedPropertyBlockerVacatePass();
        int runGeneralVacateAndCyclePass();
        void runEnemyFactoryRefillPass();
        void runOpenCaptureHelperPass();
        void runE0RetreatAndPlugSwapPass();
        int runCoupledComponentEscapePass();
        void runFireHandoffPass();

        // unifiedteamsearch_waves.cpp
        void runTransportChainPass();
        void runResupplyRendezvousPass();
        void runEmbarkVacateDockPass();
        void runFocusFireWavePass();
        void runWallbreakReadyPass();
        void runWallbreakBlockerSetPass(std::span<const std::int32_t> blockerSet);
        void runWallbreakRoleSwapPass();
        void runWallbreakPass();
        void polishSameTileWaitCandidates(bool allowUnloadAndMissile, bool testFireOrders);
        void runSameTargetFireTileSwapPass();
        void runPostPairConvergenceLoop(const SearchPhaseProfile * profile);
        void runRelayCapturePreservationPass();
        void runOpenTilePositiveFirePolishPass();
        void runFireOrderPolishPass();
        void polishOpenHqCaptures();
        void runPostPairConvergenceAndPolish(const SearchPhaseProfile * profile);
    };
}
