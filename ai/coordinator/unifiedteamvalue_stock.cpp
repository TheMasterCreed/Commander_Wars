#include "ai/coordinator/unifiedteamvalue.h"
#include "ai/coordinator/coordinatorcommon.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <tuple>
#include <unordered_map>

namespace Coordinator
{
    namespace
    {
        constexpr int ADJACENT_DIRECTION_COUNT = static_cast<int>(ENTRY_DIRECTIONS.size());
        constexpr int ADJACENT_SUBSET_MASK_COUNT = 1 << ADJACENT_DIRECTION_COUNT;
        constexpr unsigned HALF_WORD_BITS = static_cast<unsigned>(TeamValueDetail::TEAM_BITS_PER_WORD / 2);
        constexpr std::size_t STOCK_MEMO_INITIAL_BUCKETS = 128;
        constexpr std::size_t ETA_CACHE_INITIAL_BUCKETS = 64;
        constexpr std::int32_t DEFAULT_CAP_PTS = UNIT_HP_STEPS * 2;
        constexpr std::int64_t STRATEGIC_TRAVEL_HIT_WORK = 1;
        constexpr std::uint8_t BLOCKED_COMBAT_BIT = 1;
        constexpr std::uint8_t BLOCKED_NONCOMBAT_BIT = 2;

        struct SeqStockCacheKey
        {
            ContinuationKey key;
            std::vector<std::uint64_t> blockedWords;
            std::vector<std::uint64_t> enemyBlockedWords;
            std::vector<std::int32_t> removedEnemyIndices;

            friend bool operator==(const SeqStockCacheKey &, const SeqStockCacheKey &) = default;
        };

        struct SeqStockCacheKeyHash
        {
            std::size_t operator()(const SeqStockCacheKey & k) const noexcept
            {
                std::size_t h = k.key.size();
                for (const auto & a : k.key)
                    h = hashCombine(h, a.hashValue());
                for (const std::uint64_t w : k.blockedWords)
                    h = hashCombine(h, w);
                for (const std::uint64_t w : k.enemyBlockedWords)
                    h = hashCombine(h, w);
                for (const auto enemy : k.removedEnemyIndices)
                    h = hashCombine(h, static_cast<std::size_t>(enemy));
                return h;
            }
        };

        int roundUpCapTurns(int capPtsNeeded, int rate)
        {
            const int effRate = std::max(1, rate);
            return std::max(1, (std::max(0, capPtsNeeded) + effRate - 1) / effRate);
        }

        struct ConservedEnemyEtaKey
        {
            std::vector<std::uint64_t> aliveWords;
            std::vector<std::uint64_t> blockedFacWords;

            friend bool operator==(const ConservedEnemyEtaKey &, const ConservedEnemyEtaKey &) = default;
        };

        struct ConservedEnemyEtaKeyHash
        {
            std::size_t operator()(const ConservedEnemyEtaKey & k) const noexcept
            {
                std::size_t h = k.aliveWords.size();
                for (const std::uint64_t w : k.aliveWords)
                    h = hashCombine(h, w);
                for (const std::uint64_t w : k.blockedFacWords)
                    h = hashCombine(h, w);
                return h;
            }
        };

        struct StockCoverActor
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            int moveBudget{0};
            int strikeRange{1};
            int maxRange{1};
            MilliFunds cost{0};
            int rawMove{0};
            int capTurnsBusy{0};
        };

        struct UncoveredDefender
        {
            const StockCoverActor * d{nullptr};
            double effHp{0.0};
            double baseDmg{0.0};
            std::uint8_t adjMask{0};
            int attackTurn{1};
        };

        struct StockCapperState
        {
            int ki{NO_UNIT};
            int capperKi{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double realHp{0.0};
            int steps{UNIT_HP_STEPS};
            int move{0};
            int grid{-1};
            int carried{0};
            int capRate{UNIT_HP_STEPS};
            int origHp{UNIT_HP_STEPS};
            int busyTurns{0};
            bool firedE0{false};
            bool fromLoadedTransport{false};
        };

        struct ActiveNodeCapInfo
        {
            int capperKi{NO_UNIT};
            int carried{0};
            double realHp{static_cast<double>(UNIT_HP_STEPS)};
            int steps{UNIT_HP_STEPS};
            int capRate{UNIT_HP_STEPS};
            int origHp{UNIT_HP_STEPS};
        };

        struct SingleTargetHazardCand
        {
            std::size_t n{0};
            TilePoint tile{INVALID_TILE};
            bool isActive{false};
            bool isNeutral{false};
            MilliFunds nodeValue{0};
            int carriedBeforeE1{0};
            double baseHp{static_cast<double>(UNIT_HP_STEPS)};
            int baseSteps{UNIT_HP_STEPS};
            int capOrigRate{UNIT_HP_STEPS};
            int capOrigHp{UNIT_HP_STEPS};
            std::int32_t tileAoeDmg{0};
            TerrainDefenseRule defRule{};
            std::vector<std::pair<double, double>> defHits;
        };

        struct SurplusCandidateNode
        {
            std::size_t n{0};
            TilePoint tile{INVALID_TILE};
            int capKi{NO_UNIT};
            int capFinishTurn{0};
            int baseCarried{0};
            double baseHp{static_cast<double>(UNIT_HP_STEPS)};
            int capOrigRate{UNIT_HP_STEPS};
            int capOrigHp{UNIT_HP_STEPS};
            bool isActive{false};
            MilliFunds nodeValue{0};
        };

        struct StockDefUnitPair
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            MilliFunds cost{0};
            int moveBudget{0};
            int minR{1};
            int maxR{1};
            bool canMoveAndFire{true};
            bool firedE0{false};
        };

        struct EnemyRiskTarget
        {
            TilePoint tile{INVALID_TILE};
            OwnerSign owner{OwnerSign::Ours};
            bool isHq{false};
            bool isSilo{false};
            int epIndex{NO_UNIT};
            MilliFunds plainOneTurn{0};
            int neutralOurBestTurn{UNIFIED_UNREACHABLE_COST};
        };

        struct StratCapper
        {
            int ki{NO_UNIT};
            int row{NO_STOCK_ROW};
            TilePoint pos{INVALID_TILE};
            TilePoint activeCapTile{INVALID_TILE};
            int move{1};
            int grid{-1};
            double hp{UNIFIED_HP_STEPS_DOUBLE};
            int steps{UNIT_HP_STEPS};
            int origRate{UNIT_HP_STEPS};
            int origHp{UNIT_HP_STEPS};
            int carried{0};
            int capTurns{2};
            int baseDelay{0};
            int stockFirstTurn{UNIFIED_UNREACHABLE_COST};
            bool fromLoadedTransport{false};
            bool firedInE0{false};
            int cargoKi{NO_UNIT};
        };

        struct StratDefUnit
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            MilliFunds cost{0};
            int moveBudget{0};
            int minR{1};
            int maxR{1};
            bool canMoveAndFire{true};
            bool firedE0{false};
        };

        struct SupportActionInfo
        {
            int ki{NO_UNIT};
            TilePoint dest{INVALID_TILE};
            int partnerKi{NO_UNIT};
            TilePoint targetTile{INVALID_TILE};
            bool refillsFuel{false};
            bool refillsAmmo{false};
            int healSteps{0};
            MilliFunds healCost{0};
            bool singleTarget{false};
        };

        struct CapturingRepairPad
        {
            TilePoint tile{INVALID_TILE};
            qint32 repairTypeMask{0};
            int turnsUntilOwned{0};
            MilliFunds incomePerTurn{0};
        };

        struct StealthSideUnit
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
            bool ignoresCollision{false};
            bool canPivotToKill{false};
            const std::vector<TilePoint> * path{nullptr};
        };

        struct CapThreatDef
        {
            int sortKey{NO_UNIT};
            int maxR{1};
            double hp{0.0};
            double baseDmg{0.0};
            int attackT{UNIFIED_UNREACHABLE_COST};
            TerrainDefenseRule counterDef{};
            double counterBase{0.0};
            int ovKi{NO_UNIT};
            bool ovIsEnemy{false};
            double ovOrigHp{0.0};
            MilliFunds ovCost{0};
        };

        struct FactorySpawnCacheKey
        {
            TilePoint tile{INVALID_TILE};
            int capTmplIdx{NO_UNIT};
            int firstStrikeTurn{0};
            int minFinish{0};
            qint32 excludedOwnerId{NO_OWNER};
            bool defenderIsEnemy{false};
            bool capCountersMelee{false};
            std::uint64_t attSiteMask{0};
            std::uint64_t defSiteMask{0};

            friend bool operator==(const FactorySpawnCacheKey &, const FactorySpawnCacheKey &) = default;
        };

        struct FactorySpawnCacheKeyHash
        {
            std::size_t operator()(const FactorySpawnCacheKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.tile.x);
                h = hashCombine(h, static_cast<std::size_t>(k.tile.y));
                h = hashCombine(h, static_cast<std::size_t>(k.capTmplIdx));
                h = hashCombine(h, static_cast<std::size_t>(k.firstStrikeTurn));
                h = hashCombine(h, static_cast<std::size_t>(k.minFinish));
                h = hashCombine(h, static_cast<std::size_t>(k.excludedOwnerId));
                h = hashCombine(h, static_cast<std::size_t>(k.defenderIsEnemy) |
                                       (static_cast<std::size_t>(k.capCountersMelee) << 1));
                h = hashCombine(h, static_cast<std::size_t>(k.attSiteMask));
                h = hashCombine(h, static_cast<std::size_t>(k.defSiteMask));
                return h;
            }
        };

        bool pathTrapsTile(
            const std::vector<TilePoint> * path,
            TilePoint origin, TilePoint dest,
            bool unitIgnoresCollision, bool targetIgnoresCollision, TilePoint bt)
        {
            if (dest == origin || unitIgnoresCollision || targetIgnoresCollision || bt == origin)
                return false;
            if (dest == bt)
                return true;
            if (path != nullptr && !path->empty())
                return std::ranges::find(*path, bt) != path->end();
            return false;
        }

        bool enemyShotHitInE0(const ReplyPassEvaluation & eval, int eKi)
        {
            return std::ranges::any_of(eval.shots, [eKi](const ReplyPassShot & s) { return s.shooterIndex == eKi; });
        }

        int arriveTurnWithMove(bool canMoveAndFire, int turnsNeeded, int readyTurn, int movePts, int horizon)
        {
            if (turnsNeeded >= UNIFIED_UNREACHABLE_COST)
                return UNIFIED_UNREACHABLE_COST;
            if (turnsNeeded == 0)
                return readyTurn;
            if (movePts <= 0)
                return horizon;
            return canMoveAndFire ? std::max(readyTurn, readyTurn - 1 + turnsNeeded)
                                  : readyTurn + std::max(1, turnsNeeded);
        }

        bool actorFiredWeapon(const ReplyPassEvaluation & eval, const MasterAssignmentProblem & problem, int slot)
        {
            if (slot < 0 || static_cast<std::size_t>(slot) >= eval.actors.size())
                return false;
            const auto & act = eval.actors[static_cast<std::size_t>(slot)];
            if (act.actorSlot < 0 || static_cast<std::size_t>(act.actorSlot) >= problem.actors().size())
                return false;
            const auto & mem = problem.actors()[static_cast<std::size_t>(act.actorSlot)];
            if (act.candidateIndex < 0 || static_cast<std::size_t>(act.candidateIndex) >= mem.candidates.size())
                return false;
            for (const auto & bc : mem.candidates[static_cast<std::size_t>(act.candidateIndex)].source.bundle.components)
            {
                if (bc.kind == ComponentKind::Fire)
                    return true;
            }
            return false;
        }
    } // namespace

    struct UnifiedTeamEvaluator::StockMemoState
    {
        struct SeqStockCacheEntry
        {
            MilliFunds baseStock{0};
            MilliFunds spawnGain{0};
            bool hasValidFloor{false};
            std::vector<std::int32_t> witnessTurnByNode;
            std::vector<std::int32_t> witnessRowByNode;
            std::vector<SequentialRowWitness> witnessRows;
            std::vector<UnifiedTeamEvaluator::CapperWitnessCommitment> rowFirstSteps;
            std::vector<UnifiedTeamEvaluator::EnemyNeutralCommitment> enemyNeutralCommitments;
            std::vector<std::uint8_t> effectiveEnemyBlocked;
        };

        enum class StrategicTravelContext { OwnCapture, EnemyCapture, EnemySiloRace, Count };
        static constexpr std::size_t OVERFLOW_TRAVEL_RING_CAP = 64;
        static constexpr std::size_t CHAINED_OVERFLOW_TRAVEL_CAP = 64;
        static constexpr std::size_t MAX_FACTORY_SPAWN_CACHE_ENTRIES = 4096;
        static constexpr std::size_t FACTORY_SITE_MASK_MAX_SITES = 64;
        static constexpr std::size_t FACTORY_SPAWN_CACHE_INITIAL_BUCKETS = 256;

        struct StrategicTravelRecord
        {
            static constexpr int INVALID_GRID = -1;
            int grid{INVALID_GRID};
            TilePoint origin{INVALID_TILE};
            TilePoint capperOrigin{INVALID_TILE};
            int movement{0};
            int window{0};
            bool ignoresCollision{false};
            bool hasOccupiedStops{false};
            std::shared_ptr<const std::vector<TilePoint>> targets;
            std::vector<std::uint64_t> oppCheckMask;
            std::vector<std::uint64_t> oppMasked;
            std::vector<std::uint64_t> alliedCheckMask;
            std::vector<std::uint64_t> alliedMasked;
            std::vector<int> activations;
            std::int64_t work{0};
        };
        struct StrategicTravelSlot
        {
            std::array<StrategicTravelRecord, 2> entries;
        };
        struct OverflowTravelRing
        {
            std::vector<StrategicTravelRecord> entries;
            std::size_t cursor{0};
        };
        using TravelRecords = std::vector<StrategicTravelSlot>;
        std::array<TravelRecords, static_cast<std::size_t>(StrategicTravelContext::Count)> strategicTravel;
        std::array<std::vector<OverflowTravelRing>, static_cast<std::size_t>(StrategicTravelContext::Count)> overflowTravel;
        std::array<OverflowTravelRing, static_cast<std::size_t>(StrategicTravelContext::Count)> chainedOverflowTravel;
        std::vector<std::pair<std::size_t, std::size_t>> workerTravelDeltaSlots;

        struct EnemyRepairUnitSig
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            std::uint64_t hpBits{0};
            std::uint64_t preHpBits{0};
            std::uint8_t alive{0};
            std::uint8_t preAlive{0};
            std::uint8_t usedInF1{0};
            std::uint8_t ovActive{0};
            std::int32_t ovTurn{0};
            MilliFunds ovLoss{0};
            std::uint64_t f1HpBits{0};
            std::uint64_t cHpBits{0};
            std::int32_t cTurn{0};

            friend bool operator==(const EnemyRepairUnitSig &, const EnemyRepairUnitSig &) = default;
        };

        struct EnemyRepairFuelKey
        {
            std::vector<std::uint64_t> blockedSiteWords;
            std::vector<EnemyRepairUnitSig> units;
            std::vector<std::uint64_t> extraWords;
            std::size_t hash{0};

            friend bool operator==(const EnemyRepairFuelKey & a, const EnemyRepairFuelKey & b)
            {
                return a.hash == b.hash && a.blockedSiteWords == b.blockedSiteWords &&
                    a.units == b.units && a.extraWords == b.extraWords;
            }
        };

        struct EnemyRepairFuelKeyHash
        {
            std::size_t operator()(const EnemyRepairFuelKey & k) const noexcept { return k.hash; }
        };

        struct RevTurnSteppedKey
        {
            int gridId{0};
            int tx{0};
            int ty{0};
            int move{1};
            int minR{0};
            int maxR{0};

            friend bool operator==(const RevTurnSteppedKey &, const RevTurnSteppedKey &) = default;
        };

        struct RevTurnSteppedKeyHash
        {
            std::size_t operator()(const RevTurnSteppedKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.gridId);
                h = hashCombine(h, static_cast<std::size_t>(k.tx));
                h = hashCombine(h, static_cast<std::size_t>(k.ty));
                h = hashCombine(h, static_cast<std::size_t>(k.move));
                h = hashCombine(h, static_cast<std::size_t>(k.minR));
                h = hashCombine(h, static_cast<std::size_t>(k.maxR));
                return h;
            }
        };

        struct EnemyStratRiskKey
        {
            std::vector<std::uint64_t> words;
            std::size_t hash{0};

            friend bool operator==(const EnemyStratRiskKey & a, const EnemyStratRiskKey & b)
            {
                return a.hash == b.hash && a.words == b.words;
            }
        };

        struct EnemyStratRiskKeyHash
        {
            std::size_t operator()(const EnemyStratRiskKey & k) const noexcept { return k.hash; }
        };

        struct EnemyStratRiskVal
        {
            MilliFunds risk{0};
            std::int64_t chargedWork{0};
        };

        static constexpr std::size_t WORKER_RISK_CACHE_MAX_ENTRIES = 512;

        std::unordered_map<SeqStockCacheKey, SeqStockCacheEntry, SeqStockCacheKeyHash> seqStockCache;
        std::unordered_map<ConservedEnemyEtaKey, std::vector<int>, ConservedEnemyEtaKeyHash> conservedEnemyEtaCache;
        std::unordered_map<EnemyRepairFuelKey, MilliFunds, EnemyRepairFuelKeyHash> enemyRepairCache;
        std::unordered_map<FactorySpawnCacheKey, std::vector<CapThreatDef>, FactorySpawnCacheKeyHash> factorySpawnCache;
        std::unordered_map<RevTurnSteppedKey, std::vector<std::int32_t>, RevTurnSteppedKeyHash> revTurnSteppedCache;
        std::unordered_map<EnemyStratRiskKey, EnemyStratRiskVal, EnemyStratRiskKeyHash> enemyStratRiskCache;
        std::vector<std::pair<EnemyStratRiskKey, EnemyStratRiskVal>> deltaEnemyStratRisk;
        std::vector<StockDefUnitPair> stratFriendlyDefs;
        std::vector<StockDefUnitPair> stratEnemyDefs;
        std::vector<StratCapper> stratEnemyCappers;
        std::vector<TilePoint> stratCoveredHqTiles;
        std::vector<EnemyRiskTarget> stratRiskTargets;
        std::vector<UnifiedTeamEvaluator::EnemyNeutralCommitment> stratCapperNeutral;
        EnemyStratRiskKey stratRiskKeyScratch;
        std::vector<std::uint8_t> stockBlockedScratch;
        std::vector<std::uint8_t> stockUnstartedPokedScratch;
        std::vector<std::uint8_t> stockEnemyBlockedColsScratch;
        std::vector<std::uint8_t> stockFinishingNowScratch;

        void init()
        {
            seqStockCache.reserve(STOCK_MEMO_INITIAL_BUCKETS);
            conservedEnemyEtaCache.reserve(ETA_CACHE_INITIAL_BUCKETS);
            factorySpawnCache.reserve(FACTORY_SPAWN_CACHE_INITIAL_BUCKETS);
            enemyStratRiskCache.reserve(STOCK_MEMO_INITIAL_BUCKETS);
        }

        void clear()
        {
            seqStockCache.clear();
            conservedEnemyEtaCache.clear();
            enemyRepairCache.clear();
            factorySpawnCache.clear();
            revTurnSteppedCache.clear();
            enemyStratRiskCache.clear();
            deltaEnemyStratRisk.clear();
            for (auto & records : strategicTravel)
                records.clear();
            for (auto & rings : overflowTravel)
                rings.clear();
            for (auto & ring : chainedOverflowTravel)
            {
                ring.entries.clear();
                ring.cursor = 0;
            }
            workerTravelDeltaSlots.clear();
        }
    };

    struct StockHelper
    {
        static std::int32_t activeAoeHazardDmgAt(
            const UnifiedTeamEvaluator & self,
            std::span<const BreakableTerrainTile * const> activeAoeHazards,
            TilePoint tile)
        {
            if (activeAoeHazards.empty() || !self.m_static)
                return 0;
            if (!self.m_static->hazardCellAny.empty() &&
                tile.x >= 0 && tile.x < self.m_local.width && tile.y >= 0 && tile.y < self.m_local.height)
            {
                const std::size_t cIdx = static_cast<std::size_t>(tile.y) * static_cast<std::size_t>(self.m_local.width) +
                    static_cast<std::size_t>(tile.x);
                if (cIdx < self.m_static->hazardCellAny.size() && self.m_static->hazardCellAny[cIdx] == 0)
                    return 0;
            }
            std::int32_t dmgSum = 0;
            for (const BreakableTerrainTile * bt : activeAoeHazards)
            {
                if (std::ranges::find(bt->hazardTiles, tile) != bt->hazardTiles.end())
                    dmgSum += bt->hazardDamageSteps;
            }
            return dmgSum;
        }

        static bool hasSingleTargetHazardAt(
            const UnifiedTeamEvaluator & self,
            std::span<const BreakableTerrainTile * const> activeSingleHazards,
            TilePoint tile)
        {
            if (activeSingleHazards.empty() || !self.m_static)
                return false;
            if (!self.m_static->hazardCellAny.empty() &&
                tile.x >= 0 && tile.x < self.m_local.width && tile.y >= 0 && tile.y < self.m_local.height)
            {
                const std::size_t cIdx = static_cast<std::size_t>(tile.y) * static_cast<std::size_t>(self.m_local.width) +
                    static_cast<std::size_t>(tile.x);
                if (cIdx < self.m_static->hazardCellAny.size() && self.m_static->hazardCellAny[cIdx] == 0)
                    return false;
            }
            for (const BreakableTerrainTile * bt : activeSingleHazards)
            {
                if (std::ranges::find(bt->hazardTiles, tile) != bt->hazardTiles.end())
                    return true;
            }
            return false;
        }

        static bool hazardKillsWithinHorizon(
            std::int32_t totalDmg, int horizon, int capPts, double hazardMinHp,
            bool isNeutral, double baseHp, int baseSteps, int capOrigRate, int capOrigHp,
            int carriedBeforeE1, const TerrainDefenseRule & defRule,
            std::span<const std::pair<double, double>> defHits)
        {
            double curHp = isNeutral ? static_cast<double>(UNIT_HP_STEPS) : baseHp;
            int curSteps = isNeutral ? UNIT_HP_STEPS : baseSteps;
            int carried = isNeutral ? 0 : carriedBeforeE1;
            const int effOrigRate = isNeutral ? UNIT_HP_STEPS : capOrigRate;
            const int effOrigHp = isNeutral ? UNIT_HP_STEPS : capOrigHp;
            for (int t = 1; t < horizon && curSteps > 0; ++t)
            {
                if (!isNeutral || t > 1)
                {
                    for (const auto & [dBase, dEffHp] : defHits)
                    {
                        const double hit = engineShotDamage(terrainReducedDamage(defRule, dBase, dEffHp, curSteps));
                        curHp = engineHpAfterReply(curHp, hit);
                        curSteps = ceilHpSteps(curHp);
                        if (curSteps <= 0)
                            return true;
                    }
                    if (totalDmg > 0 && curHp > hazardMinHp)
                    {
                        curHp = std::max(hazardMinHp, curHp - static_cast<double>(totalDmg));
                        curSteps = ceilHpSteps(curHp);
                    }
                    if (curSteps <= 0)
                        return true;
                }
                const int r = replyCaptureRate(effOrigRate, std::max(0, effOrigHp - curSteps), false, effOrigHp);
                if (r <= 0)
                    return true;
                carried += r;
                if (carried >= capPts)
                    return false;
            }
            return true;
        }

        static void resolveSingleTargetHazards(
            const UnifiedTeamEvaluator & self,
            std::vector<SingleTargetHazardCand> & singleTargetCands,
            std::span<const BreakableTerrainTile * const> activeSingleHazards,
            int horizon, int capPts, double hazardMinHp,
            std::vector<std::uint8_t> & blocked)
        {
            if (singleTargetCands.empty() || activeSingleHazards.empty())
                return;
            std::stable_sort(singleTargetCands.begin(), singleTargetCands.end(),
                             [](const SingleTargetHazardCand & a, const SingleTargetHazardCand & b) {
                                 if (a.isActive != b.isActive)
                                     return a.isActive;
                                 if (a.nodeValue != b.nodeValue)
                                     return a.nodeValue > b.nodeValue;
                                 return a.n < b.n;
                             });
            std::vector<std::uint8_t> spentSingleHazard(activeSingleHazards.size(), 0);
            for (const auto & hc : singleTargetCands)
            {
                if (blocked[hc.n] != 0)
                    continue;
                std::vector<std::size_t> coveringHazards;
                for (std::size_t hi = 0; hi < activeSingleHazards.size(); ++hi)
                {
                    if (spentSingleHazard[hi] != 0)
                        continue;
                    const auto & hTiles = activeSingleHazards[hi]->hazardTiles;
                    if (std::ranges::find(hTiles, hc.tile) != hTiles.end())
                        coveringHazards.push_back(hi);
                }
                if (coveringHazards.empty())
                    continue;
                std::stable_sort(coveringHazards.begin(), coveringHazards.end(), [&](std::size_t a, std::size_t b) {
                    if (activeSingleHazards[a]->hazardDamageSteps != activeSingleHazards[b]->hazardDamageSteps)
                        return activeSingleHazards[a]->hazardDamageSteps > activeSingleHazards[b]->hazardDamageSteps;
                    return a < b;
                });
                std::int32_t addedDmg = 0;
                for (std::size_t ci = 0; ci < coveringHazards.size(); ++ci)
                {
                    addedDmg += activeSingleHazards[coveringHazards[ci]]->hazardDamageSteps;
                    if (hazardKillsWithinHorizon(
                            hc.tileAoeDmg + addedDmg, horizon, capPts, hazardMinHp, hc.isNeutral,
                            hc.baseHp, hc.baseSteps, hc.capOrigRate, hc.capOrigHp,
                            hc.carriedBeforeE1, hc.defRule, hc.defHits))
                    {
                        blocked[hc.n] |= BLOCKED_NONCOMBAT_BIT;
                        for (std::size_t si = 0; si <= ci; ++si)
                            spentSingleHazard[coveringHazards[si]] = 1;
                        break;
                    }
                }
            }
        }

        static double postOvermatchSurvivalHp(
            const UnifiedTeamEvaluator & self,
            int ki,
            bool forEnemy,
            double baseHp,
            MilliFunds cost,
            int checkTurn)
        {
            if (baseHp <= 0.0 || !self.m_fast || ki < 0)
                return baseHp;
            const auto & ov = self.m_fast->overmatch;
            const auto & oTurn = forEnemy ? ov.enemyOvermatchTurn : ov.friendlyOvermatchTurn;
            const auto & oLoss = forEnemy ? ov.enemyOvermatchLoss : ov.friendlyOvermatchLoss;
            const auto & f1Hp = forEnemy ? ov.enemyPostF1Hp : ov.friendlyPostF1Hp;
            const auto & cTurn = forEnemy ? ov.enemyCausalTurn : ov.friendlyCausalTurn;
            const auto & cHp = forEnemy ? ov.enemyCausalPostHp : ov.friendlyCausalPostHp;
            const std::size_t idx = static_cast<std::size_t>(ki);
            // Derive survival continuously from causal HP and undiscounted overmatch loss without binary concededMask cliffs.
            double survHp = baseHp;
            if (checkTurn >= 1 && idx < f1Hp.size())
                survHp = std::min(survHp, f1Hp[idx]);
            if (idx < cTurn.size() && cTurn[idx] <= checkTurn && idx < cHp.size())
                survHp = std::min(survHp, cHp[idx]);
            if (survHp <= 0.0)
                return 0.0;
            if (idx >= oTurn.size() || oTurn[idx] > checkTurn)
                return survHp;
            const MilliFunds ovLoss = (idx < oLoss.size()) ? oLoss[idx] : 0;
            if (ovLoss <= 0)
                return survHp;
            if (cost <= 0)
                return 0.0;
            const MilliFunds liveCap = combatCapitalLoss(cost, baseHp, 0.0);
            if (liveCap <= 0)
                return 0.0;
            const int horizon = self.m_stockField.horizonTurns() > 0
                ? self.m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
            const int ovT = std::clamp(oTurn[idx], 0, std::max(0, horizon - 1));
            const int remH = std::max(1, horizon - ovT);
            const MilliFunds undiscountedLoss = static_cast<MilliFunds>(
                (static_cast<__int128>(ovLoss) * static_cast<__int128>(horizon)) / static_cast<__int128>(remH));
            if (undiscountedLoss >= liveCap)
                return 0.0;
            const double ratioHp = baseHp * std::max(0.0, 1.0 - static_cast<double>(undiscountedLoss) / static_cast<double>(liveCap));
            return std::min(survHp, ratioHp);
        }

        static int lethalOvermatchRepairHorizon(
            const UnifiedTeamEvaluator & self,
            int ki,
            bool forEnemy,
            double baseHp,
            MilliFunds cost,
            int checkTurn,
            int horizon)
        {
            if (postOvermatchSurvivalHp(self, ki, forEnemy, baseHp, cost, checkTurn) <= 0.0)
                return 0;
            if (!self.m_fast || ki < 0)
                return horizon;
            const auto & ov = self.m_fast->overmatch;
            const auto & oTurn = forEnemy ? ov.enemyOvermatchTurn : ov.friendlyOvermatchTurn;
            const auto & cTurn = forEnemy ? ov.enemyCausalTurn : ov.friendlyCausalTurn;
            const auto idx = static_cast<std::size_t>(ki);
            int effH = horizon;
            if (idx < cTurn.size() && cTurn[idx] > checkTurn && cTurn[idx] < effH &&
                postOvermatchSurvivalHp(self, ki, forEnemy, baseHp, cost, cTurn[idx]) <= 0.0)
            {
                effH = cTurn[idx];
            }
            if (idx < oTurn.size() && oTurn[idx] > checkTurn && oTurn[idx] < effH &&
                postOvermatchSurvivalHp(self, ki, forEnemy, baseHp, cost, oTurn[idx]) <= 0.0)
            {
                effH = oTurn[idx];
            }
            return effH;
        }

        static void resolveOvermatchSurplusOverruns(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            std::vector<SurplusCandidateNode> & surplusCandidates,
            std::span<const StockCoverActor> coverUnits,
            std::span<const StockCapperState> survivingCappers,
            std::uint32_t occEnemyGen,
            std::uint32_t occFriendlyGen,
            int horizon, int capPts,
            std::vector<std::uint8_t> & blocked)
        {
            if (!self.m_fast || surplusCandidates.empty())
                return;
            const auto & ov = self.m_fast->overmatch;
            struct OverrunRaider
            {
                int ki{NO_UNIT};
                TilePoint pos{INVALID_TILE};
                double hp{0.0};
                MilliFunds cost{0};
                int move{0};
                int minR{1};
                int maxR{1};
                bool canMoveAndFire{true};
                int readyTurn{1};
            };
            std::vector<OverrunRaider> raiders;
            for (std::size_t e = 0; e < self.m_local.units.size(); ++e)
            {
                const auto & ep = self.m_local.units[e];
                if (!ep.enemy || state.aliveAfterReply[e] == 0 || state.hpAfterReply[e] <= 0.0 ||
                    state.posAfterReply[e] == INVALID_TILE || ep.capper || !self.unitHasNativeWeapon(static_cast<int>(e)))
                    continue;
                const bool uncommittedE0 = (state.firedInE0[e] == 0 || state.isDeterredShooter[e] != 0);
                const int readyT = uncommittedE0 ? 1 : 2;
                const auto [eMinR, eMaxR] = self.unitAttackRange(static_cast<int>(e));
                raiders.push_back({
                    static_cast<int>(e), state.posAfterReply[e], state.hpAfterReply[e], ep.replacementCost,
                    std::max(0, ep.movement), eMinR, eMaxR, self.unitCanMoveAndFire(static_cast<int>(e)), readyT,
                });
            }
            if (raiders.empty())
                return;

            struct OverrunCover
            {
                int ki{NO_UNIT};
                TilePoint pos{INVALID_TILE};
                double hp{0.0};
                MilliFunds cost{0};
                int rawMove{0};
                int strikeRange{1};
                int maxRange{1};
                bool canMoveAndFire{true};
                int readyTurn{1};
            };
            std::vector<OverrunCover> coverPool;
            coverPool.reserve(coverUnits.size() + survivingCappers.size());
            for (const auto & fc : coverUnits)
            {
                if (fc.ki < 0 || fc.hp <= 0.0)
                    continue;
                const std::size_t kiIdx = static_cast<std::size_t>(fc.ki);
                if (kiIdx < ov.friendlyUncommittedMask.size() && ov.friendlyUncommittedMask[kiIdx] == 0)
                    continue;
                coverPool.push_back({
                    fc.ki, fc.pos, fc.hp, fc.cost, std::max(0, fc.rawMove),
                    fc.strikeRange, fc.maxRange, self.unitCanMoveAndFire(fc.ki), 1,
                });
            }
            for (const auto & sc : survivingCappers)
            {
                if (sc.ki < 0 || static_cast<std::size_t>(sc.ki) >= self.m_unitCount || sc.realHp <= 0.0)
                    continue;
                const std::size_t kiIdx = static_cast<std::size_t>(sc.ki);
                if (kiIdx < ov.friendlyUncommittedMask.size() && ov.friendlyUncommittedMask[kiIdx] == 0)
                    continue;
                const auto & fp = self.m_local.units[kiIdx];
                if (!self.unitHasNativeWeapon(sc.ki) || fp.replacementCost <= 0)
                    continue;
                const auto [minR, maxR] = self.unitAttackRange(sc.ki);
                coverPool.push_back({
                    sc.ki, sc.pos, sc.realHp, fp.replacementCost, std::max(0, fp.movement),
                    minR, maxR, self.unitCanMoveAndFire(sc.ki), 1 + sc.busyTurns,
                });
            }
            (void)occEnemyGen;
            (void)occFriendlyGen;

            std::stable_sort(surplusCandidates.begin(), surplusCandidates.end(),
                             [](const SurplusCandidateNode & a, const SurplusCandidateNode & b) {
                                 if (a.isActive != b.isActive)
                                     return a.isActive;
                                 if (a.capFinishTurn != b.capFinishTurn)
                                     return a.capFinishTurn < b.capFinishTurn;
                                 if (a.nodeValue != b.nodeValue)
                                     return a.nodeValue > b.nodeValue;
                                 return a.n < b.n;
                             });

            struct ActiveOverrunRaider
            {
                std::size_t ri{0};
                int arriveTurn{1};
                double hp{0.0};
                double baseDmg{0.0};
                int minR{1};
                double capRetBase{0.0};
                bool fired{false};
            };
            std::vector<std::uint8_t> spentRaider(raiders.size(), 0);
            std::vector<std::uint8_t> spentCover(coverPool.size(), 0);
            std::vector<ActiveOverrunRaider> hittingRaiders;
            auto & coverArriveCache = self.m_fast->blockedCoverArrive;

            for (const auto & candNode : surplusCandidates)
            {
                if (blocked[candNode.n] != 0 || candNode.capFinishTurn >= horizon)
                    continue;
                const TerrainDefenseRule defRule = self.m_local.defense
                    ? self.m_local.defense(candNode.capKi, candNode.tile) : TerrainDefenseRule{};
                coverArriveCache.assign(coverPool.size(), -1);
                hittingRaiders.clear();
                for (std::size_t ri = 0; ri < raiders.size(); ++ri)
                {
                    if (spentRaider[ri] != 0)
                        continue;
                    const auto & r = raiders[ri];
                    const double bDmg = self.maxWeaponBaseDamage(r.ki, candNode.capKi, r.minR);
                    if (bDmg <= 0.0)
                        continue;
                    const int eTurns = self.unitAttackRingTurnSteppedTurns(r.ki, r.pos, candNode.tile, r.move, r.minR, r.maxR);
                    const int eArrive = arriveTurnWithMove(r.canMoveAndFire, eTurns, r.readyTurn, r.move, horizon);
                    if (eArrive > candNode.capFinishTurn || eArrive >= horizon)
                        continue;
                    const double rHp = postOvermatchSurvivalHp(self, r.ki, true, r.hp, r.cost, eArrive);
                    if (rHp <= 0.0)
                        continue;

                    std::size_t matchedCover = coverPool.size();
                    const TerrainDefenseRule rDef = self.m_local.defense
                        ? self.m_local.defense(r.ki, r.pos) : TerrainDefenseRule{};
                    for (std::size_t ci = 0; ci < coverPool.size(); ++ci)
                    {
                        if (spentCover[ci] != 0)
                            continue;
                        const auto & fc = coverPool[ci];
                        if (fc.ki == candNode.capKi)
                            continue;
                        const double cBase = self.maxWeaponBaseDamage(fc.ki, r.ki, fc.strikeRange);
                        if (cBase <= 0.0)
                            continue;
                        int cArrive = coverArriveCache[ci];
                        if (cArrive < 0)
                        {
                            const int cTurns = self.unitAttackRingTurnSteppedTurns(
                                fc.ki, fc.pos, candNode.tile, fc.rawMove, fc.strikeRange, fc.maxRange);
                            cArrive = arriveTurnWithMove(fc.canMoveAndFire, cTurns, fc.readyTurn, fc.rawMove, horizon);
                            coverArriveCache[ci] = cArrive;
                        }
                        if (cArrive >= UNIFIED_UNREACHABLE_COST || cArrive > eArrive)
                            continue;
                        const double fcHp = postOvermatchSurvivalHp(self, fc.ki, false, fc.hp, fc.cost, cArrive);
                        if (fcHp <= 0.0)
                            continue;
                        const double cRaw = terrainReducedDamage(rDef, cBase, fcHp, ceilHpSteps(rHp));
                        const double cHit = engineShotDamage(cRaw);
                        if (cHit <= 0.0)
                            continue;
                        const double rAfter = engineHpAfterReply(rHp, cHit);
                        const MilliFunds rLoss = combatCapitalLoss(r.cost, rHp, rAfter);
                        MilliFunds fcCtr = 0;
                        if (rAfter > 0.0 && self.unitCanCounterAtDistance(r.ki, fc.strikeRange))
                        {
                            const double rRet = self.maxWeaponBaseDamage(r.ki, fc.ki, fc.strikeRange);
                            if (rRet > 0.0)
                            {
                                const TerrainDefenseRule fcDef = self.m_local.defense
                                    ? self.m_local.defense(fc.ki, fc.pos) : TerrainDefenseRule{};
                                const double rawRet = sameActionCounterDamage(fcDef, rRet, rHp, cRaw, ceilHpSteps(fcHp));
                                fcCtr = combatCapitalLoss(fc.cost, fcHp, engineHpAfterReply(fcHp, engineShotDamage(rawRet)));
                            }
                        }
                        if (rLoss > 0 && rLoss >= fcCtr)
                        {
                            matchedCover = ci;
                            break;
                        }
                    }
                    if (matchedCover < coverPool.size())
                    {
                        spentCover[matchedCover] = 1;
                        spentRaider[ri] = 1;
                        continue;
                    }
                    const double capRetBase = (r.minR <= 1 && self.unitCanCounterAtDistance(candNode.capKi, r.minR))
                        ? self.maxWeaponBaseDamage(candNode.capKi, r.ki, r.minR) : 0.0;
                    hittingRaiders.push_back({ri, eArrive, rHp, bDmg, r.minR, capRetBase, false});
                }
                if (hittingRaiders.empty())
                    continue;
                std::stable_sort(hittingRaiders.begin(), hittingRaiders.end(),
                                 [](const ActiveOverrunRaider & a, const ActiveOverrunRaider & b) {
                                     if (a.arriveTurn != b.arriveTurn)
                                         return a.arriveTurn < b.arriveTurn;
                                     const double sa = a.baseDmg * a.hp;
                                     const double sb = b.baseDmg * b.hp;
                                     if (sa != sb)
                                         return sa > sb;
                                     return a.ri < b.ri;
                                 });
                double simHp = candNode.baseHp;
                int carried = candNode.baseCarried;
                const int defaultCapTurns = roundUpCapTurns(capPts, candNode.capOrigRate);
                const int capStartTurn = candNode.isActive
                    ? 1 : std::max(1, candNode.capFinishTurn - (defaultCapTurns - 1));
                for (int turn = capStartTurn; turn < horizon && simHp > 0.0 && carried < capPts; ++turn)
                {
                    if (!candNode.isActive || turn > 1)
                    {
                        const int remSteps = ceilHpSteps(simHp);
                        const int remRate = replyCaptureRate(
                            candNode.capOrigRate, std::max(0, candNode.capOrigHp - remSteps), remSteps <= 0, candNode.capOrigHp);
                        carried += remRate;
                        if (carried >= capPts)
                            break;
                    }
                    for (auto & hr : hittingRaiders)
                    {
                        if (hr.arriveTurn > turn || hr.hp <= 0.0 || simHp <= 0.0)
                            continue;
                        const double hpBefore = simHp;
                        const double rawHit = terrainReducedDamage(defRule, hr.baseDmg, hr.hp, ceilHpSteps(hpBefore));
                        const double hit = engineShotDamage(rawHit);
                        if (hit <= 0.0)
                            continue;
                        hr.fired = true;
                        simHp = engineHpAfterReply(hpBefore, hit);
                        if (simHp > 0.0 && hr.minR <= 1 && hr.capRetBase > 0.0)
                        {
                            const TerrainDefenseRule hrDef = self.m_local.defense
                                ? self.m_local.defense(raiders[hr.ri].ki, raiders[hr.ri].pos) : TerrainDefenseRule{};
                            const double ctrRaw = sameActionCounterDamage(
                                hrDef, hr.capRetBase, hpBefore, rawHit, ceilHpSteps(hr.hp));
                            hr.hp = engineHpAfterReply(hr.hp, engineShotDamage(ctrRaw));
                        }
                    }
                }
                if (simHp <= 0.0 || carried < capPts)
                {
                    blocked[candNode.n] |= BLOCKED_NONCOMBAT_BIT;
                    for (const auto & hr : hittingRaiders)
                    {
                        if (hr.fired)
                            spentRaider[hr.ri] = 1;
                    }
                }
            }
        }

        static bool trCanDropAt(
            const UnifiedTeamEvaluator & self, const StockCapperState & cap,
            const MobilityCostGrid & trCostGrid, std::uint32_t occOppGen, int turnWindow, TilePoint drop)
        {
            if (drop.x < 0 || drop.x >= self.m_local.width || drop.y < 0 || drop.y >= self.m_local.height)
                return false;
            if (const auto uIt = self.m_local.transportUnloadTerrainMask.find(cap.ki);
                uIt != self.m_local.transportUnloadTerrainMask.end())
            {
                const std::size_t dIdx = static_cast<std::size_t>(drop.y) * static_cast<std::size_t>(self.m_local.width) +
                    static_cast<std::size_t>(drop.x);
                if (dIdx < uIt->second.size() && uIt->second[dIdx] == 0)
                    return false;
            }
            if (!trCostGrid.onGrid(drop.x, drop.y) || !UnifiedTeamEvaluator::tileEnterable(trCostGrid, drop))
                return false;
            if (drop != cap.pos)
            {
                const auto & trP = self.m_local.units[static_cast<std::size_t>(cap.ki)];
                const int trGrid = UnifiedTeamEvaluator::pawnTravelGrid(trP);
                if (turnWindow <= 1)
                {
                    if (!self.boundedCanReachGoalOnOcc(
                            cap.ki, trGrid, cap.pos, drop, trP.movement, occOppGen, INVALID_TILE,
                            self.m_occFriendlyGen, self.m_occFriendlyKi))
                        return false;
                }
                else if (self.gridTurnSteppedTurns(trGrid, cap.pos, drop, trP.movement, false) > turnWindow)
                {
                    return false;
                }
            }
            return true;
        }

        static bool canEnemyThreatReachGoal(
            const UnifiedTeamEvaluator & self, const StockCapperState & cap, TilePoint goal,
            std::uint32_t occOppGen, int turnWindow = 1)
        {
            if (cap.pos == goal)
                return true;
            if (!cap.fromLoadedTransport)
            {
                if (turnWindow <= 1)
                {
                    return !self.boundedCanReachGoalOnOcc(
                        cap.ki, cap.grid, cap.pos, goal, cap.move, occOppGen, INVALID_TILE,
                        self.m_occFriendlyGen, self.m_occFriendlyKi)
                        ? false : true;
                }
                const int turns = self.unitTurnSteppedTurns(cap.ki, cap.pos, goal, cap.move, false);
                return turns < UNIFIED_UNREACHABLE_COST && turns <= turnWindow;
            }
            const auto & trP = self.m_local.units[static_cast<std::size_t>(cap.ki)];
            const int trGrid = UnifiedTeamEvaluator::pawnTravelGrid(trP);
            if (trGrid < 0 || static_cast<std::size_t>(trGrid) >= self.m_local.grids.size() || trP.movement <= 0)
                return false;
            const auto & trCostGrid = self.m_local.grids[static_cast<std::size_t>(trGrid)];
            const int capGridId = (cap.grid >= 0 && static_cast<std::size_t>(cap.grid) < self.m_local.grids.size())
                ? cap.grid : -1;
            const auto * pCostGrid = capGridId >= 0 ? &self.m_local.grids[static_cast<std::size_t>(capGridId)] : nullptr;
            if (pCostGrid != nullptr && (!pCostGrid->onGrid(goal.x, goal.y) || !UnifiedTeamEvaluator::tileEnterable(*pCostGrid, goal)))
                return false;
            // Transports always unload onto an orthogonally adjacent landing tile from a dock both units can enter.
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const TilePoint drop{goal.x + step.dx, goal.y + step.dy};
                if (pCostGrid != nullptr && (!pCostGrid->onGrid(drop.x, drop.y) || !UnifiedTeamEvaluator::tileEnterable(*pCostGrid, drop)))
                    continue;
                if (trCanDropAt(self, cap, trCostGrid, occOppGen, turnWindow, drop))
                    return true;
            }
            return false;
        }

        static bool canCoverHqBlockerSubset(
            std::span<const std::uint8_t> blockerDirMasks,
            const std::array<std::uint8_t, ADJACENT_DIRECTION_COUNT> & bits,
            std::size_t bitCount,
            std::vector<int> & matchBlocker,
            std::vector<std::uint8_t> & seen,
            std::size_t bitIdx)
        {
            for (std::size_t bi = 0; bi < blockerDirMasks.size(); ++bi)
            {
                if (seen[bi] != 0 || (blockerDirMasks[bi] & (1u << bits[bitIdx])) == 0)
                    continue;
                seen[bi] = 1;
                if (matchBlocker[bi] < 0 ||
                    canCoverHqBlockerSubset(blockerDirMasks, bits, bitCount, matchBlocker, seen,
                                            static_cast<std::size_t>(matchBlocker[bi])))
                {
                    matchBlocker[bi] = static_cast<int>(bitIdx);
                    return true;
                }
            }
            return false;
        }

        using StockDefUnitPair = Coordinator::StockDefUnitPair;

        static void buildSideDefendersInto(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            bool defenderIsEnemy,
            std::vector<StockDefUnitPair> & out)
        {
            out.clear();
            out.reserve(self.m_unitCount);
            for (int u = 0; u < static_cast<int>(self.m_local.units.size()); ++u)
            {
                const std::size_t uu = static_cast<std::size_t>(u);
                const auto & p = self.m_local.units[uu];
                if (p.enemy != defenderIsEnemy || state.aliveAfterReply[uu] == 0)
                    continue;
                if (!p.enemy && state.isLoadBundled[uu] != 0)
                    continue;
                const TilePoint pos = state.posAfterReply[uu];
                const double hp = state.hpAfterReply[uu];
                if (hp <= 0.0 || pos == INVALID_TILE)
                    continue;
                const auto [minR, maxR] = self.unitAttackRange(u);
                const int mb = self.unitCanMoveAndFire(u) ? std::max(0, p.movement) : 0;
                out.push_back({u, pos, hp, p.replacementCost, mb, minR, maxR,
                               self.unitCanMoveAndFire(u), state.firedInE0[uu] != 0});
            }
        }

        static std::vector<StockDefUnitPair> buildSideDefenders(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            bool defenderIsEnemy)
        {
            std::vector<StockDefUnitPair> out;
            buildSideDefendersInto(self, state, defenderIsEnemy, out);
            return out;
        }

        struct SpentHqResponder
        {
            double hp{0.0};
            double baseDmg{0.0};
            double eCounterBase{0.0};
            TerrainDefenseRule frDef{};
            bool ranged{false};
            double hqDefenderDmgBase{0.0};
            double hqDefenderHp{0.0};
        };

        static bool multiTurnHqCapturePrevented(
            const TerrainDefenseRule & defRule,
            int startPts, int initProgress, int capPts, int maxFollow,
            int threatRate, int threatSteps, double remHpAfterWave1,
            std::span<const SpentHqResponder> spentStates)
        {
            double curEnemyHp = remHpAfterWave1;
            int carried = startPts + initProgress;
            if (ceilHpSteps(curEnemyHp) <= 0)
                return true;
            std::vector<SpentHqResponder> simStates(spentStates.begin(), spentStates.end());
            for (int t = 1; t <= maxFollow; ++t)
            {
                const int curSteps = ceilHpSteps(curEnemyHp);
                if (curSteps <= 0)
                    return true;
                const int curRate = replyCaptureRate(
                    threatRate, std::max(0, threatSteps - curSteps), false, threatSteps);
                if (curRate <= 0)
                    return true;
                carried += curRate;
                if (carried >= capPts)
                    return false;
                if (t == maxFollow)
                    break;
                for (auto & st : simStates)
                {
                    if (st.hp <= 0.0)
                        continue;
                    if (st.hqDefenderDmgBase > 0.0 && st.hqDefenderHp > 0.0)
                    {
                        const double edHit = engineShotDamage(terrainReducedDamage(
                            st.frDef, st.hqDefenderDmgBase, st.hqDefenderHp, ceilHpSteps(st.hp)));
                        st.hp = engineHpAfterReply(st.hp, edHit);
                        if (st.hp <= 0.0)
                            continue;
                    }
                    const double rawH = terrainReducedDamage(defRule, st.baseDmg, st.hp, ceilHpSteps(curEnemyHp));
                    const double h = engineShotDamage(rawH);
                    if (h <= 0.0)
                        continue;
                    const double nextE = engineHpAfterReply(curEnemyHp, h);
                    if (nextE > 0.0 && st.eCounterBase > 0.0)
                    {
                        const double rawC = sameActionCounterDamage(
                            st.frDef, st.eCounterBase, curEnemyHp, rawH, ceilHpSteps(st.hp));
                        st.hp = engineHpAfterReply(st.hp, engineShotDamage(rawC));
                    }
                    curEnemyHp = nextE;
                    if (curEnemyHp <= 0.0)
                        return true;
                }
            }
            return true;
        }

        static std::uint32_t storeStrategicOccupancy(const UnifiedTeamEvaluator & self,
                                                     std::span<const StockDefUnitPair> units, bool enemy)
        {
            const std::uint32_t generation = enemy ? self.nextOccEnemyGen() : self.nextOccFriendlyGen();
            auto & occGen = enemy ? self.m_occEnemyGen : self.m_occFriendlyGen;
            auto & occKi = enemy ? self.m_occEnemyKi : self.m_occFriendlyKi;
            for (const auto & unit : units)
            {
                const std::size_t cell = static_cast<std::size_t>(unit.pos.y) * static_cast<std::size_t>(self.m_local.width) +
                    static_cast<std::size_t>(unit.pos.x);
                occGen[cell] = generation;
                occKi[cell] = unit.ki;
            }
            return generation;
        }

        using StrategicTravelContext = UnifiedTeamEvaluator::StockMemoState::StrategicTravelContext;
        using StrategicTravelRecord = UnifiedTeamEvaluator::StockMemoState::StrategicTravelRecord;
        using StrategicTravelSlot = UnifiedTeamEvaluator::StockMemoState::StrategicTravelSlot;

        struct StrategicTravelFields
        {
            static constexpr std::size_t BIT_WORD_BITS = 64;
            static constexpr std::size_t BIT_WORD_SHIFT = 6;
            static constexpr std::size_t BIT_WORD_MASK = 63;

            StrategicTravelContext context;
            std::span<const StockDefUnitPair> alliedUnits;
            std::span<const StockDefUnitPair> opposingUnits;
            std::span<const std::uint32_t> occupiedStops;
            std::uint32_t stopGeneration{0};
            std::vector<TilePoint> targets;
            std::vector<std::uint32_t> localTargetIdxGen;
            std::vector<std::size_t> localTargetIdx;
            std::vector<std::uint32_t> * targetIdxGenPtr{nullptr};
            std::vector<std::size_t> * targetIdxPtr{nullptr};
            std::uint32_t targetIdxGen{0};

            void bindTargetIndex(const UnifiedTeamEvaluator & self)
            {
                if (targetIdxGenPtr != nullptr)
                    return;
                if (self.m_fast != nullptr && self.m_cellCount > 0)
                {
                    if (self.m_fast->stratTargetIdxGen.size() != self.m_cellCount)
                    {
                        self.m_fast->stratTargetIdxGen.assign(self.m_cellCount, 0);
                        self.m_fast->stratTargetIdx.assign(self.m_cellCount, 0);
                        self.m_fast->curStratTargetGen = 0;
                    }
                    if (++self.m_fast->curStratTargetGen == 0)
                    {
                        std::ranges::fill(self.m_fast->stratTargetIdxGen, 0);
                        self.m_fast->curStratTargetGen = 1;
                    }
                    targetIdxGen = self.m_fast->curStratTargetGen;
                    targetIdxGenPtr = &self.m_fast->stratTargetIdxGen;
                    targetIdxPtr = &self.m_fast->stratTargetIdx;
                }
                else
                {
                    localTargetIdxGen.assign(self.m_cellCount, 0);
                    localTargetIdx.assign(self.m_cellCount, 0);
                    targetIdxGen = 1;
                    targetIdxGenPtr = &localTargetIdxGen;
                    targetIdxPtr = &localTargetIdx;
                }
            }

            void addTarget(const UnifiedTeamEvaluator & self, TilePoint tile, int width)
            {
                bindTargetIndex(self);
                const std::size_t c = cellOf(tile, width);
                if (c < targetIdxGenPtr->size() && (*targetIdxGenPtr)[c] != targetIdxGen)
                {
                    (*targetIdxGenPtr)[c] = targetIdxGen;
                    (*targetIdxPtr)[c] = targets.size();
                    targets.push_back(tile);
                    targetsPtr.reset();
                }
            }

            bool findTargetIndex(std::size_t cell, std::size_t & outIdx) const
            {
                if (targetIdxGenPtr == nullptr || cell >= targetIdxGenPtr->size() || (*targetIdxGenPtr)[cell] != targetIdxGen)
                    return false;
                outIdx = (*targetIdxPtr)[cell];
                return true;
            }

            static std::size_t cellOf(TilePoint tile, int width)
            {
                return static_cast<std::size_t>(tile.y) * static_cast<std::size_t>(width) +
                       static_cast<std::size_t>(tile.x);
            }

            static void setBit(std::vector<std::uint64_t> & bits, std::size_t cell)
            {
                const std::size_t word = cell >> BIT_WORD_SHIFT;
                if (word < bits.size())
                    bits[word] |= (std::uint64_t{1} << (cell & BIT_WORD_MASK));
            }

            static void clearBit(std::vector<std::uint64_t> & bits, std::size_t cell)
            {
                const std::size_t word = cell >> BIT_WORD_SHIFT;
                if (word < bits.size())
                    bits[word] &= ~(std::uint64_t{1} << (cell & BIT_WORD_MASK));
            }

            void prepareOccupancy(int width, int height)
            {
                if (occupancyPrepared)
                    return;
                const std::size_t cellCount = static_cast<std::size_t>(std::max(0, width)) *
                    static_cast<std::size_t>(std::max(0, height));
                const std::size_t words = (cellCount + BIT_WORD_BITS - 1) / BIT_WORD_BITS;
                alliedBits.assign(words, 0);
                opposingBits.assign(words, 0);
                for (const auto & unit : alliedUnits)
                    setBit(alliedBits, cellOf(unit.pos, width));
                for (const auto & unit : opposingUnits)
                    setBit(opposingBits, cellOf(unit.pos, width));
                occupancyPrepared = true;
            }

            bool matchesMask(const StrategicTravelRecord & rec)
            {
                if (rec.activations.empty() || rec.hasOccupiedStops != !occupiedStops.empty() || !rec.targets)
                    return false;
                if (targetsPtr != rec.targets)
                {
                    if (*rec.targets != targets)
                        return false;
                    targetsPtr = rec.targets;
                }
                if (rec.oppCheckMask.size() != opposingBits.size())
                    return false;
                for (std::size_t w = 0; w < opposingBits.size(); ++w)
                {
                    if ((opposingBits[w] & rec.oppCheckMask[w]) != rec.oppMasked[w])
                        return false;
                }
                if (!rec.alliedCheckMask.empty())
                {
                    if (rec.alliedCheckMask.size() != alliedBits.size())
                        return false;
                    for (std::size_t w = 0; w < alliedBits.size(); ++w)
                    {
                        if ((alliedBits[w] & rec.alliedCheckMask[w]) != rec.alliedMasked[w])
                            return false;
                    }
                }
                return true;
            }

            const std::shared_ptr<const std::vector<TilePoint>> & saveTargets()
            {
                if (!targetsPtr)
                    targetsPtr = std::make_shared<const std::vector<TilePoint>>(targets);
                return targetsPtr;
            }

            std::vector<std::uint64_t> alliedBits;
            std::vector<std::uint64_t> opposingBits;
            std::shared_ptr<const std::vector<TilePoint>> targetsPtr;
            bool occupancyPrepared{false};

            // Fields are scoped to one side and one post-reply occupancy generation.
            using Profile = std::tuple<int, int, int, int, bool, int, int, int>;
            std::vector<std::pair<Profile, std::vector<int>>> turnsByProfile;

            std::vector<int> * findProfile(const Profile & p)
            {
                for (auto & [k, v] : turnsByProfile)
                {
                    if (k == p)
                        return &v;
                }
                return nullptr;
            }
        };

        using OverflowTravelRing = UnifiedTeamEvaluator::StockMemoState::OverflowTravelRing;

        static const StrategicTravelRecord * findOverflowTravelMatch(
            const OverflowTravelRing & ring,
            int grid, TilePoint from, TilePoint capperPos, int movement,
            int fieldWindow, bool ignoresCollision,
            StrategicTravelFields & fields)
        {
            const std::size_t count = ring.entries.size();
            if (count == 0)
                return nullptr;
            // Scan newest-first to exploit candidate-plan spatial locality.
            std::size_t idx = (ring.cursor == 0 ? count : ring.cursor) - 1;
            for (std::size_t step = 0; step < count; ++step)
            {
                const auto & rec = ring.entries[idx];
                if (rec.grid == grid && rec.origin == from && rec.capperOrigin == capperPos &&
                    rec.movement == movement && rec.window == fieldWindow &&
                    rec.ignoresCollision == ignoresCollision && fields.matchesMask(rec))
                {
                    return &rec;
                }
                idx = (idx == 0 ? count : idx) - 1;
            }
            return nullptr;
        }

        static void storeOverflowTravelRecord(
            OverflowTravelRing & ring, std::size_t maxCap, const StrategicTravelRecord & rec)
        {
            if (ring.entries.size() < maxCap)
            {
                ring.entries.push_back(rec);
                ring.cursor = ring.entries.size() % maxCap;
                return;
            }
            ring.entries[ring.cursor] = rec;
            ring.cursor = (ring.cursor + 1) % maxCap;
        }

        static int strategicTravelTurns(const UnifiedTeamEvaluator & self, StrategicTravelFields & fields,
                                        std::uint32_t occGen, const std::vector<std::uint32_t> & occGrid,
                                        const StratCapper & capper, TilePoint from, TilePoint target,
                                        int turnWindow, int fieldWindow)
        {
            if (turnWindow <= 0 || capper.grid < 0 ||
                static_cast<std::size_t>(capper.grid) >= self.m_local.grids.size())
                return UNIFIED_UNREACHABLE_COST;
            const auto & terrain = self.m_local.grids[static_cast<std::size_t>(capper.grid)];
            if (!terrain.onGrid(target.x, target.y))
                return UNIFIED_UNREACHABLE_COST;
            const std::size_t cell = StrategicTravelFields::cellOf(target, self.m_local.width);
            const auto unavailableStop = [&](std::size_t index, TilePoint tile) {
                return occGrid[index] == occGen ||
                    (index < fields.occupiedStops.size() && fields.occupiedStops[index] == fields.stopGeneration &&
                     tile != capper.pos);
            };
            // Turn-0 occupancy physically blocks E0/F1 immediate arrival (travel == 1) but not E1+ (travel >= 2).
            if (unavailableStop(cell, target))
            {
                if (turnWindow < 2)
                    return UNIFIED_UNREACHABLE_COST;
                const int rawTurns = self.gridTurnSteppedTurns(capper.grid, from, target, capper.move, false);
                if (rawTurns >= UNIFIED_UNREACHABLE_COST)
                    return UNIFIED_UNREACHABLE_COST;
                const int required = std::max(2, rawTurns);
                return required > turnWindow ? UNIFIED_UNREACHABLE_COST : required;
            }
            const int minimumStep = self.gridMinStepCost(capper.grid);
            const bool hasStepFloor = minimumStep > 0 && terrain.width() == self.m_local.width &&
                terrain.height() == self.m_local.height;
            const int maxStepsPerTurn = hasStepFloor ? capper.move / minimumStep : capper.move;
            const auto outsideTurnReach = [&](TilePoint tile, int turns) {
                return static_cast<std::int64_t>(manhattanDistance(from, tile)) >
                    static_cast<std::int64_t>(maxStepsPerTurn) * turns;
            };
            if (minimumStep > 0 && outsideTurnReach(target, turnWindow))
                return UNIFIED_UNREACHABLE_COST;
            std::size_t targetIdx = 0;
            const bool foundTarget = fields.findTargetIndex(cell, targetIdx);
            Q_ASSERT(foundTarget);
            if (!foundTarget)
                return UNIFIED_UNREACHABLE_COST;
            const bool ignoresCollision = self.m_local.units[static_cast<std::size_t>(capper.ki)].ignoresCollision;
            const StrategicTravelFields::Profile profile{
                capper.grid, from.x, from.y, capper.move, ignoresCollision, fieldWindow, capper.pos.x, capper.pos.y};
            std::vector<int> * turnsVec = fields.findProfile(profile);
            if (turnsVec == nullptr)
            {
                const std::size_t ctxIdx = static_cast<std::size_t>(fields.context);
                const std::size_t uIdx = static_cast<std::size_t>(capper.ki);
                const bool hasStockMemo = self.m_fast && self.m_fast->stockMemo;
                const auto * masterStock = (self.m_isWorkerClone && self.m_masterOwner != nullptr &&
                                            self.m_masterOwner->m_fast && self.m_masterOwner->m_fast->stockMemo)
                    ? self.m_masterOwner->m_fast->stockMemo.get()
                    : nullptr;
                const StrategicTravelRecord * hitRecord = nullptr;
                StrategicTravelSlot * priorSlot = nullptr;
                if (from == capper.pos && hasStockMemo)
                {
                    fields.prepareOccupancy(self.m_local.width, self.m_local.height);
                    const auto matchSlot = [&](const StrategicTravelSlot & slot) -> const StrategicTravelRecord * {
                        for (const auto & rec : slot.entries)
                        {
                            if (rec.grid == capper.grid && rec.origin == from &&
                                rec.movement == capper.move && rec.window == fieldWindow &&
                                rec.ignoresCollision == ignoresCollision && fields.matchesMask(rec))
                                return &rec;
                        }
                        return nullptr;
                    };
                    // Workers read the barrier-frozen master snapshot first so hit work matches 1T/4T/8T identically.
                    if (masterStock != nullptr)
                    {
                        const auto & masterRecs = masterStock->strategicTravel[ctxIdx];
                        if (uIdx < masterRecs.size())
                            hitRecord = matchSlot(masterRecs[uIdx]);
                    }
                    auto & records = self.m_fast->stockMemo->strategicTravel[ctxIdx];
                    if (records.size() < self.m_unitCount)
                        records.resize(self.m_unitCount);
                    if (uIdx < records.size())
                    {
                        priorSlot = &records[uIdx];
                        if (hitRecord == nullptr)
                            hitRecord = matchSlot(*priorSlot);
                    }
                }
                if (hitRecord != nullptr && self.m_work >= STRATEGIC_TRAVEL_HIT_WORK)
                {
                    if (self.m_fast)
                        ++self.m_fast->strategicTravelHits;
                    fields.turnsByProfile.emplace_back(profile, hitRecord->activations);
                    turnsVec = &fields.turnsByProfile.back().second;
                    self.m_work -= STRATEGIC_TRAVEL_HIT_WORK;
                }
                else
                {
                    if (self.m_fast && from == capper.pos)
                        ++self.m_fast->strategicTravelMisses;
                    const StrategicTravelRecord * overflowHit = nullptr;
                    if (hasStockMemo)
                    {
                        fields.prepareOccupancy(self.m_local.width, self.m_local.height);
                        if (from == capper.pos)
                        {
                            const auto & localRings = self.m_fast->stockMemo->overflowTravel[ctxIdx];
                            if (uIdx < localRings.size())
                            {
                                overflowHit = findOverflowTravelMatch(
                                    localRings[uIdx], capper.grid, from, capper.pos, capper.move,
                                    fieldWindow, ignoresCollision, fields);
                            }
                            if (overflowHit == nullptr && masterStock != nullptr)
                            {
                                const auto & masterRings = masterStock->overflowTravel[ctxIdx];
                                if (uIdx < masterRings.size())
                                {
                                    overflowHit = findOverflowTravelMatch(
                                        masterRings[uIdx], capper.grid, from, capper.pos, capper.move,
                                        fieldWindow, ignoresCollision, fields);
                                }
                            }
                        }
                        else
                        {
                            overflowHit = findOverflowTravelMatch(
                                self.m_fast->stockMemo->chainedOverflowTravel[ctxIdx], capper.grid, from, capper.pos,
                                capper.move, fieldWindow, ignoresCollision, fields);
                            if (overflowHit == nullptr && masterStock != nullptr)
                            {
                                overflowHit = findOverflowTravelMatch(
                                    masterStock->chainedOverflowTravel[ctxIdx], capper.grid, from, capper.pos,
                                    capper.move, fieldWindow, ignoresCollision, fields);
                            }
                        }
                    }
                    const bool recordPrimary = priorSlot != nullptr && !self.m_workerNeedsMainThread;
                    // Secondary overflow hit replays exact BFS work and primary-slot update for 100% 1T/4T/8T parity.
                    if (overflowHit != nullptr && self.m_work >= overflowHit->work)
                    {
                        self.m_work -= overflowHit->work;
                        if (recordPrimary)
                        {
                            if (priorSlot->entries[0].activations.empty())
                                priorSlot->entries[0] = *overflowHit;
                            else
                                priorSlot->entries[1] = *overflowHit;
                            if (self.m_isWorkerClone)
                                self.m_fast->stockMemo->workerTravelDeltaSlots.emplace_back(ctxIdx, uIdx);
                        }
                        fields.turnsByProfile.emplace_back(profile, overflowHit->activations);
                        turnsVec = &fields.turnsByProfile.back().second;
                    }
                    else
                    {
                        const bool recordOverflow = hasStockMemo && !self.m_workerNeedsMainThread;
                        const bool recordMask = recordPrimary || recordOverflow;
                        std::vector<std::uint64_t> targetReachMask;
                        if (recordMask)
                            targetReachMask.assign(fields.opposingBits.size(), 0);
                        std::vector<TilePoint> readTiles;
                        readTiles.reserve(fields.targets.size());
                        for (const TilePoint tile : fields.targets)
                        {
                            if (terrain.onGrid(tile.x, tile.y) &&
                                (!hasStepFloor || fieldWindow == UNBOUNDED_ACTIVATIONS || !outsideTurnReach(tile, fieldWindow)))
                            {
                                const std::size_t tCell = StrategicTravelFields::cellOf(tile, self.m_local.width);
                                if (recordMask)
                                    StrategicTravelFields::setBit(targetReachMask, tCell);
                                if (!unavailableStop(tCell, tile) &&
                                    (tile == from || UnifiedTeamEvaluator::tileEnterable(terrain, tile)))
                                    readTiles.push_back(tile);
                            }
                        }
                        const std::span<const std::uint32_t> opposing = occGrid;
                        const std::span<const std::uint32_t> freeStops;
                        // Single activation needs no intermediate stop, so only opposing transit affects the BFS.
                        const auto occupancy = ignoresCollision ? freeStops : opposing;
                        const auto alliedStops = fieldWindow == 1 ? freeStops : fields.occupiedStops;
                        const auto transitOnlyOpponents = ignoresCollision && fieldWindow > 1 ? opposing : freeStops;
                        std::vector<std::uint64_t> visitedMask;
                        const bool occFirstActOnly = (!ignoresCollision && fieldWindow > 1);
                        const ActivationField::Limits limits{occupancy, occGen, &self.m_work,
                            alliedStops, fields.stopGeneration, capper.pos, transitOnlyOpponents,
                            recordMask ? &visitedMask : nullptr, false, occFirstActOnly};
                        ActivationField localField;
                        auto & travel = self.m_fast ? self.m_fast->strategicTravel : localField;
                        const auto workBefore = self.m_work;
                        if (!travel.build(terrain, from, capper.move, fieldWindow, readTiles, limits))
                        {
                            self.m_strategicTravelBudgetExhausted = true;
                            return UNIFIED_UNREACHABLE_COST;
                        }
                        std::vector<int> turns;
                        turns.reserve(fields.targets.size());
                        for (const TilePoint tile : fields.targets)
                            turns.push_back(travel.activations(tile.x, tile.y));
                        if (recordMask)
                        {
                            const std::size_t words = fields.opposingBits.size();
                            std::vector<std::uint64_t> oppCheck = targetReachMask;
                            if (!ignoresCollision || fieldWindow > 1)
                            {
                                for (std::size_t w = 0; w < words && w < visitedMask.size(); ++w)
                                    oppCheck[w] |= visitedMask[w];
                            }
                            std::vector<std::uint64_t> oppMasked(words, 0);
                            for (std::size_t w = 0; w < words; ++w)
                                oppMasked[w] = fields.opposingBits[w] & oppCheck[w];
                            std::vector<std::uint64_t> alliedCheck;
                            std::vector<std::uint64_t> alliedMasked;
                            if (!fields.occupiedStops.empty())
                            {
                                alliedCheck = targetReachMask;
                                if (fieldWindow > 1)
                                {
                                    for (std::size_t w = 0; w < words && w < visitedMask.size(); ++w)
                                        alliedCheck[w] |= visitedMask[w];
                                }
                                StrategicTravelFields::clearBit(alliedCheck, StrategicTravelFields::cellOf(capper.pos, self.m_local.width));
                                alliedMasked.resize(words, 0);
                                for (std::size_t w = 0; w < words; ++w)
                                    alliedMasked[w] = fields.alliedBits[w] & alliedCheck[w];
                            }
                            StrategicTravelRecord rec{capper.grid, from, capper.pos, capper.move, fieldWindow,
                                ignoresCollision, !fields.occupiedStops.empty(), fields.saveTargets(),
                                std::move(oppCheck), std::move(oppMasked), std::move(alliedCheck),
                                std::move(alliedMasked), turns, workBefore - self.m_work};
                            if (recordOverflow)
                            {
                                if (from == capper.pos)
                                {
                                    auto & rings = self.m_fast->stockMemo->overflowTravel[ctxIdx];
                                    if (rings.size() < self.m_unitCount)
                                        rings.resize(self.m_unitCount);
                                    if (uIdx < rings.size())
                                    {
                                        storeOverflowTravelRecord(
                                            rings[uIdx], UnifiedTeamEvaluator::StockMemoState::OVERFLOW_TRAVEL_RING_CAP, rec);
                                    }
                                }
                                else
                                {
                                    storeOverflowTravelRecord(
                                        self.m_fast->stockMemo->chainedOverflowTravel[ctxIdx],
                                        UnifiedTeamEvaluator::StockMemoState::CHAINED_OVERFLOW_TRAVEL_CAP, rec);
                                }
                            }
                            if (recordPrimary)
                            {
                                // Preserve slot 0 baseline against failed-trial thrash; store subsequent misses in slot 1.
                                if (priorSlot->entries[0].activations.empty())
                                    priorSlot->entries[0] = std::move(rec);
                                else
                                    priorSlot->entries[1] = std::move(rec);
                                if (self.m_isWorkerClone)
                                    self.m_fast->stockMemo->workerTravelDeltaSlots.emplace_back(ctxIdx, uIdx);
                            }
                        }
                        fields.turnsByProfile.emplace_back(profile, std::move(turns));
                        turnsVec = &fields.turnsByProfile.back().second;
                    }
                }
            }
            const int activations = (*turnsVec)[targetIdx];
            const int required = std::max(1, activations);
            return activations == UNREACHABLE || required > turnWindow ? UNIFIED_UNREACHABLE_COST : required;
        }

        static MilliFunds strategicPropNetAtTurn(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::EvalStrategicProperty & ep,
            bool forEnemy, int arrivalTurn, int baseHorizon,
            std::span<const std::pair<TilePoint, int>> liveEnemySilos,
            MilliFunds liveSiloValue,
            const UnifiedTeamEvaluator::PostReplyBoardState * state = nullptr)
        {
            if (arrivalTurn >= baseHorizon || baseHorizon <= 0)
                return 0;
            MilliFunds val = 0;
            const int h = baseHorizon;
            if (!forEnemy)
            {
                if (ep.hqStrategicBonus > 0)
                {
                    const MilliFunds hqCap = (ep.isHq && state != nullptr)
                        ? self.survivingHqCascadeValue(ep.tile, arrivalTurn, h, *state)
                        : ep.hqStrategicBonus;
                    if (hqCap > 0)
                        checkedAdd(val, (hqCap * (h - arrivalTurn)) / h);
                }
                if (ep.isSilo && !ep.isFromProductionModel && liveSiloValue > 0)
                {
                    if (ep.owner == OwnerSign::Neutral)
                    {
                        int minEnemySiloTurn = baseHorizon;
                        for (const auto & [sTile, eTurn] : liveEnemySilos)
                        {
                            if (sTile == ep.tile && eTurn < minEnemySiloTurn)
                                minEnemySiloTurn = eTurn;
                        }
                        if (arrivalTurn < minEnemySiloTurn)
                            checkedAdd(val, (liveSiloValue * (h - arrivalTurn)) / h);
                    }
                    else
                    {
                        checkedAdd(val, (liveSiloValue * (h - arrivalTurn)) / h);
                    }
                }
                if (self.m_productionModel != nullptr && self.m_productionModel->valid() && ep.isFromProductionModel)
                {
                    const MilliFunds prod = self.m_productionModel->siteCaptureProductionSurplus(ep.tile, arrivalTurn, h, TeamSide::Own);
                    if (prod > 0)
                        checkedAdd(val, prod);
                    if (ep.owner == OwnerSign::Enemy)
                    {
                        const MilliFunds eLoss = self.m_productionModel->enemySiteProductionLoss(ep.tile, arrivalTurn, h);
                        if (eLoss > 0)
                            checkedAdd(val, eLoss);
                    }
                    const MilliFunds cb = self.m_productionModel->combatBonusCaptureValue(
                        ep.tile, arrivalTurn, h, false, !ep.isHq && !ep.isSilo);
                    if (cb > 0)
                        checkedAdd(val, cb);
                }
            }
            else
            {
                if (ep.enemyHqStrategicBonus > 0)
                {
                    const MilliFunds hqCap = (ep.isHq && state != nullptr)
                        ? self.survivingHqCascadeValue(ep.tile, arrivalTurn, h, *state)
                        : ep.enemyHqStrategicBonus;
                    if (hqCap > 0)
                        checkedAdd(val, (hqCap * (h - arrivalTurn)) / h);
                }
                if (ep.isSilo && !ep.isFromProductionModel)
                {
                    const MilliFunds siloVal = liveSiloValue > 0 ? liveSiloValue : ep.enemySiloBonus;
                    if (siloVal > 0)
                        checkedAdd(val, (siloVal * (h - arrivalTurn)) / h);
                }
                if (self.m_productionModel != nullptr && self.m_productionModel->valid() && ep.isFromProductionModel)
                {
                    if (ep.owner == OwnerSign::Ours)
                    {
                        const MilliFunds ownLoss = self.m_productionModel->ownStrategicCaptureLoss(
                            ep.tile, arrivalTurn, h, !ep.isHq || ep.enemyHqStrategicBonus <= 0);
                        if (ownLoss > 0)
                            checkedAdd(val, ownLoss);
                        const MilliFunds eGain = self.m_productionModel->siteCaptureProductionSurplus(
                            ep.tile, arrivalTurn, h, TeamSide::Enemy);
                        if (eGain > 0)
                            checkedAdd(val, eGain);
                    }
                    else
                    {
                        const MilliFunds eGain = self.m_productionModel->siteCaptureProductionSurplus(
                            ep.tile, arrivalTurn, h, TeamSide::Enemy);
                        if (eGain > 0)
                            checkedAdd(val, eGain);
                        const MilliFunds cb = self.m_productionModel->combatBonusCaptureValue(
                            ep.tile, arrivalTurn, h, true, !ep.isHq && !ep.isSilo);
                        if (cb > 0)
                            checkedAdd(val, cb);
                    }
                }
            }
            return val;
        }

        static bool claimLowestDirBit(std::uint8_t freeMask, std::uint8_t & usedMask)
        {
            if (freeMask == 0)
                return false;
            for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
            {
                const std::uint8_t bit = static_cast<std::uint8_t>(1u << dirIdx);
                if ((freeMask & bit) != 0)
                {
                    usedMask |= bit;
                    return true;
                }
            }
            return false;
        }

        static void resolveUncoveredMultiTurnNode(
            const UnifiedTeamEvaluator & self,
            std::size_t n, TilePoint tile, int capKi, int capPts, int capOrigRate, int capOrigHp,
            int capperArriveTurns, int firstEnemyTurn, int horizon, std::int32_t tileHazardDmg, double hazardMinHp,
            const TerrainDefenseRule & defRule, bool hasActiveCapper, bool isUnstartedNeutral,
            bool anyHitOnFirstTurn, double remHpAfterE1, int remStepsAfterE1, int carriedBeforeE1,
            bool hasLiveOvermatch, bool defenderIsEnemy,
            std::span<const UncoveredDefender> uncovered,
            std::vector<double> & defenderHp,
            std::vector<std::uint8_t> & defenderFired,
            std::vector<std::uint8_t> & unstartedPokeSpent,
            std::vector<std::uint8_t> & blocked,
            std::vector<std::uint8_t> * unstartedPokedStepsOut)
        {
            double simHp = remHpAfterE1;
            int simSteps = remStepsAfterE1;
            int simCarried = carriedBeforeE1;
            int simExtraTurns = 0;
            bool anyHit = anyHitOnFirstTurn;
            if (simSteps > 0)
            {
                ++simExtraTurns;
                simCarried += replyCaptureRate(capOrigRate, std::max(0, capOrigHp - simSteps), false, capOrigHp);
                while (simSteps > 0 && simCarried < capPts && simExtraTurns < horizon)
                {
                    // Mirror simulateCapperFinishTurn: include E1+ defenders once attackTurn <= eTurn.
                    const int eTurn = firstEnemyTurn + simExtraTurns;
                    std::uint8_t turnUsedAdjMask = 0;
                    for (std::size_t ui = 0; ui < uncovered.size(); ++ui)
                    {
                        const auto & item = uncovered[ui];
                        const auto & d = *item.d;
                        if (hasLiveOvermatch && defenderHp[ui] > 0.0)
                        {
                            // Cap surviving defender HP by forward overmatch on eTurn so killed units never fire as zombies.
                            defenderHp[ui] = std::min(
                                defenderHp[ui], postOvermatchSurvivalHp(self, d.ki, defenderIsEnemy, d.hp, d.cost, eTurn));
                        }
                        if (defenderHp[ui] <= 0.0 || item.attackTurn > eTurn)
                            continue;
                        if (d.maxRange == 1 &&
                            !claimLowestDirBit(static_cast<std::uint8_t>(item.adjMask & ~turnUsedAdjMask), turnUsedAdjMask))
                            continue;
                        anyHit = true;
                        defenderFired[ui] = 1;
                        const double hpBefore = simHp;
                        const double rawDmg = terrainReducedDamage(defRule, item.baseDmg, defenderHp[ui], simSteps);
                        simHp = engineHpAfterReply(simHp, engineShotDamage(rawDmg));
                        simSteps = ceilHpSteps(simHp);
                        if (d.maxRange == 1 && simHp > 0.0 && self.unitCanCounterAtDistance(capKi, 1))
                        {
                            const double retBase = self.maxWeaponBaseDamage(capKi, d.ki, 1);
                            if (retBase > 0.0)
                            {
                                const TerrainDefenseRule dDef = self.bestMeleeFiringDefense(
                                    d.ki, d.pos, tile, d.rawMove, std::max(1, d.moveBudget));
                                const double rawCtr = sameActionCounterDamage(
                                    dDef, retBase, hpBefore, rawDmg, ceilHpSteps(defenderHp[ui]));
                                defenderHp[ui] = engineHpAfterReply(defenderHp[ui], engineShotDamage(rawCtr));
                            }
                        }
                        if (simSteps <= 0)
                            break;
                    }
                    if (tileHazardDmg > 0 && simHp > hazardMinHp)
                    {
                        anyHit = true;
                        simHp = std::max(hazardMinHp, simHp - static_cast<double>(tileHazardDmg));
                        simSteps = ceilHpSteps(simHp);
                    }
                    if (simSteps <= 0)
                        break;
                    ++simExtraTurns;
                    simCarried += replyCaptureRate(capOrigRate, std::max(0, capOrigHp - simSteps), false, capOrigHp);
                }
            }
            if (!anyHit)
                return;
            const int baseTurnOffset = hasActiveCapper ? 1 : std::max(1, capperArriveTurns);
            const bool completedInHorizon = simSteps > 0 && simCarried >= capPts &&
                (baseTurnOffset + simExtraTurns) < horizon;
            if (!completedInHorizon)
            {
                blocked[n] |= (tileHazardDmg > 0 ? BLOCKED_NONCOMBAT_BIT : BLOCKED_COMBAT_BIT);
                for (std::size_t ui = 0; ui < uncovered.size(); ++ui)
                {
                    if (defenderFired[ui] == 0)
                        continue;
                    const int dKi = uncovered[ui].d->ki;
                    if (dKi >= 0 && static_cast<std::size_t>(dKi) < unstartedPokeSpent.size())
                        unstartedPokeSpent[static_cast<std::size_t>(dKi)] = 1;
                }
            }
            else if (simSteps < capOrigHp)
            {
                const int normalTurns = roundUpCapTurns(capPts, capOrigRate);
                const int pokedTurns = capperArriveTurns > 0 ? simExtraTurns + 1 : normalTurns;
                const int extraT = std::max(0, pokedTurns - normalTurns);
                for (std::size_t ui = 0; ui < uncovered.size(); ++ui)
                {
                    if (defenderFired[ui] == 0)
                        continue;
                    const int dKi = uncovered[ui].d->ki;
                    if (dKi >= 0 && static_cast<std::size_t>(dKi) < unstartedPokeSpent.size())
                        unstartedPokeSpent[static_cast<std::size_t>(dKi)] = 1;
                }
                if (isUnstartedNeutral)
                {
                    if (unstartedPokedStepsOut != nullptr && n < unstartedPokedStepsOut->size())
                        (*unstartedPokedStepsOut)[n] = static_cast<std::uint8_t>(std::max(0, capOrigHp - simSteps));
                    if (self.m_fast && n < self.m_fast->lastNodePokeExtraTurns.size())
                    {
                        self.m_fast->lastNodePokeExtraTurns[n] = extraT;
                        self.m_fast->lastNodePokeFinalSteps[n] = simSteps;
                    }
                }
            }
        }

        static void blockEnemyNeutralColumnsByDefenders(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            std::span<const StockCoverActor> friendlyDefs,
            std::span<const StockCoverActor> enemyCovers,
            std::uint32_t occEnemyGen,
            std::uint32_t occFriendlyGen,
            int horizon,
            int capPts,
            bool hasLiveOvermatch,
            std::vector<std::uint8_t> & enemyBlockedCols)
        {
            if (friendlyDefs.empty() || enemyBlockedCols.empty())
                return;
            struct EnemyStockCapper
            {
                int ki{NO_UNIT};
                TilePoint pos{INVALID_TILE};
                double hp{UNIFIED_HP_STEPS_DOUBLE};
                int steps{UNIT_HP_STEPS};
                int move{1};
                int carried{0};
                int origRate{UNIT_HP_STEPS};
                int origHp{UNIT_HP_STEPS};
                int e0Delay{0};
            };
            std::vector<EnemyStockCapper> enemyCappers;
            for (std::size_t ki = 0; ki < self.m_local.units.size(); ++ki)
            {
                const auto & u = self.m_local.units[ki];
                if (!u.present || !u.enemy || !u.capper || u.movement <= 0 || state.aliveAfterReply[ki] == 0)
                    continue;
                const TilePoint pos = state.posAfterReply[ki];
                const double hp = state.hpAfterReply[ki];
                if (pos == INVALID_TILE || hp <= 0.0)
                    continue;
                const auto & known = self.m_knowledge.units()[ki];
                const int origHp = known.hpRounded > 0 ? known.hpRounded : UNIT_HP_STEPS;
                const int origRate = known.captureRate > 0 ? known.captureRate : origHp;
                const bool fired = state.firedInE0[ki] != 0 && state.isDeterredShooter[ki] == 0;
                enemyCappers.push_back({
                    static_cast<int>(ki), pos, hp, std::max(1, ceilHpSteps(hp)),
                    u.movement, known.capturePoints, origRate, origHp, fired ? 1 : 0});
            }
            if (enemyCappers.empty())
                return;
            struct NeutralColCand
            {
                std::size_t col{0};
                TilePoint tile{INVALID_TILE};
                const EnemyStockCapper * activeCap{nullptr};
                MilliFunds incSwing{0};
            };
            std::vector<NeutralColCand> cols;
            const std::size_t nodeCount = self.m_stockContext.nodeCount();
            for (std::size_t n = 0; n < nodeCount; ++n)
            {
                if (self.m_stockContext.nodeOwner(n) != OwnerSign::Neutral)
                    continue;
                const TilePoint tile = self.m_stockContext.nodeTile(n);
                if (tile == INVALID_TILE)
                    continue;
                const std::int32_t col = self.m_stockField.columnSlotAt(tile);
                if (col < 0 || static_cast<std::size_t>(col) >= enemyBlockedCols.size() ||
                    enemyBlockedCols[static_cast<std::size_t>(col)] != 0)
                    continue;
                const EnemyStockCapper * activeCap = nullptr;
                for (const auto & ec : enemyCappers)
                {
                    if (ec.pos == tile && ec.carried > 0)
                    {
                        activeCap = &ec;
                        break;
                    }
                }
                cols.push_back({static_cast<std::size_t>(col), tile, activeCap, self.propertyIncomeOneTurnSwingAt(tile)});
            }
            std::stable_sort(cols.begin(), cols.end(), [](const NeutralColCand & a, const NeutralColCand & b) {
                const bool aAct = a.activeCap != nullptr;
                const bool bAct = b.activeCap != nullptr;
                if (aAct != bAct)
                    return aAct;
                if (a.incSwing != b.incSwing)
                    return a.incSwing > b.incSwing;
                return a.col < b.col;
            });
            std::vector<std::uint8_t> usedEnemyCover(enemyCovers.size(), 0);
            std::vector<std::uint8_t> friendlySpent(self.m_local.units.size(), 0);
            std::vector<std::uint8_t> friendlyActiveF1Spent(self.m_local.units.size(), 0);
            struct RawFriendlyThreat
            {
                const StockCoverActor * d{nullptr};
                double baseDmg{0.0};
                std::uint8_t adjMask{0};
                int attackTurn{1};
                int effMove{0};
            };
            std::vector<RawFriendlyThreat> rawThreats;
            std::vector<UncoveredDefender> uncovered;
            std::vector<double> defenderHp;
            std::vector<std::uint8_t> defenderFired;
            for (const auto & cand : cols)
            {
                const TilePoint tile = cand.tile;
                const EnemyStockCapper * chosenCap = cand.activeCap;
                int capperArriveTurns = 1;
                if (chosenCap == nullptr)
                {
                    int bestArr = UNIFIED_UNREACHABLE_COST;
                    for (const auto & ec : enemyCappers)
                    {
                        const int rawMt = self.unitTurnSteppedTurns(ec.ki, ec.pos, tile, ec.move, false);
                        if (rawMt >= UNIFIED_UNREACHABLE_COST)
                            continue;
                        const int arrT = std::max(1, rawMt) + ec.e0Delay;
                        if (arrT < bestArr)
                        {
                            bestArr = arrT;
                            chosenCap = &ec;
                        }
                    }
                    if (chosenCap == nullptr || bestArr >= horizon)
                        continue;
                    capperArriveTurns = bestArr;
                }
                const int capKi = chosenCap->ki;
                const int baseStepRate = replyCaptureRate(
                    chosenCap->origRate, std::max(0, chosenCap->origHp - chosenCap->steps), false, chosenCap->origHp);
                const int carriedBeforeF1 = (cand.activeCap != nullptr ? chosenCap->carried : 0) + baseStepRate;
                if (carriedBeforeF1 >= capPts)
                    continue;
                const int firstFriendlyTurn = cand.activeCap != nullptr ? 1 : capperArriveTurns;
                const int undisturbedRemSteps = roundUpCapTurns(std::max(0, capPts - carriedBeforeF1), std::max(1, baseStepRate));
                const int undisturbedLastFriendlyTurn = firstFriendlyTurn + std::max(1, undisturbedRemSteps) - 1;
                rawThreats.clear();
                bool anyThreatBeforeUndisturbed = false;
                const auto & spentMask = cand.activeCap != nullptr ? friendlyActiveF1Spent : friendlySpent;
                for (const auto & fc : friendlyDefs)
                {
                    if (fc.ki >= 0 && static_cast<std::size_t>(fc.ki) < spentMask.size() &&
                        spentMask[static_cast<std::size_t>(fc.ki)] != 0)
                        continue;
                    const double baseDmg = self.maxWeaponBaseDamage(fc.ki, capKi, fc.strikeRange);
                    if (baseDmg <= 0.0)
                        continue;
                    const int effMove = self.unitCanMoveAndFire(fc.ki) ? fc.rawMove : 0;
                    std::uint8_t adjMask = 0;
                    int attackTurn = 1;
                    if (fc.maxRange == 1)
                    {
                        for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                        {
                            const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                            const TilePoint adj{tile.x + step.dx, tile.y + step.dy};
                            if (self.canFriendlyReachFiringSquare(fc.ki, fc.pos, adj, effMove, occEnemyGen))
                                adjMask |= static_cast<std::uint8_t>(1u << dirIdx);
                        }
                        if (adjMask == 0)
                        {
                            const int rawAt = self.unitAttackRingTurnSteppedTurns(
                                fc.ki, fc.pos, tile, effMove, fc.strikeRange, fc.maxRange);
                            if (rawAt >= UNIFIED_UNREACHABLE_COST || rawAt >= horizon)
                                continue;
                            attackTurn = std::max(1, rawAt);
                            const int dGrid = UnifiedTeamEvaluator::pawnTravelGrid(
                                self.m_local.units[static_cast<std::size_t>(fc.ki)]);
                            if (dGrid < 0 || static_cast<std::size_t>(dGrid) >= self.m_local.grids.size())
                                continue;
                            const auto & grid = self.m_local.grids[static_cast<std::size_t>(dGrid)];
                            for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                            {
                                const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                                const TilePoint adj{tile.x + step.dx, tile.y + step.dy};
                                if (UnifiedTeamEvaluator::tileEnterable(grid, adj))
                                    adjMask |= static_cast<std::uint8_t>(1u << dirIdx);
                            }
                            if (adjMask == 0)
                                continue;
                        }
                    }
                    else if (!self.canFriendlyReachAttackOccupied(
                                 fc.ki, fc.pos, tile, effMove, fc.strikeRange, fc.maxRange, occEnemyGen))
                    {
                        const int rawAt = self.unitAttackRingTurnSteppedTurns(
                            fc.ki, fc.pos, tile, effMove, fc.strikeRange, fc.maxRange);
                        if (rawAt >= UNIFIED_UNREACHABLE_COST || rawAt >= horizon)
                            continue;
                        attackTurn = std::max(1, rawAt);
                    }
                    if (attackTurn <= undisturbedLastFriendlyTurn)
                        anyThreatBeforeUndisturbed = true;
                    rawThreats.push_back({&fc, baseDmg, adjMask, attackTurn, effMove});
                }
                if (!anyThreatBeforeUndisturbed)
                    continue;
                const TerrainDefenseRule defRule = self.m_local.defense ? self.m_local.defense(capKi, tile) : TerrainDefenseRule{};
                uncovered.clear();
                for (const auto & rt : rawThreats)
                {
                    const auto & fc = *rt.d;
                    const int checkTurn = std::max(firstFriendlyTurn, rt.attackTurn);
                    double effHp = hasLiveOvermatch
                        ? postOvermatchSurvivalHp(self, fc.ki, false, fc.hp, fc.cost, checkTurn)
                        : fc.hp;
                    if (effHp <= 0.0)
                        continue;
                    bool elim = false;
                    if (rt.attackTurn <= firstFriendlyTurn)
                    {
                        for (std::size_t ci = 0; ci < enemyCovers.size(); ++ci)
                        {
                            if (usedEnemyCover[ci] != 0)
                                continue;
                            const auto & ec = enemyCovers[ci];
                            if (ec.ki == capKi)
                                continue;
                            if (self.m_fast &&
                                static_cast<std::size_t>(ec.ki) < self.m_fast->overmatch.enemyUncommittedMask.size() &&
                                self.m_fast->overmatch.enemyUncommittedMask[static_cast<std::size_t>(ec.ki)] == 0)
                                continue;
                            const UnifiedTeamEvaluator::CaptureCoverActor ca{ec.ki, ec.pos, ec.hp, ec.moveBudget, ec.strikeRange, ec.maxRange, ec.cost};
                            const UnifiedTeamEvaluator::CaptureCoverActor cd{fc.ki, fc.pos, effHp, rt.effMove, fc.strikeRange, fc.maxRange, fc.cost};
                            const auto afterD = self.defenderHpAfterCover(ca, cd, tile, occEnemyGen, occFriendlyGen);
                            if (!afterD.has_value())
                                continue;
                            usedEnemyCover[ci] = 1;
                            if (*afterD <= 0.0)
                                elim = true;
                            else
                                effHp = *afterD;
                            break;
                        }
                    }
                    if (!elim)
                        uncovered.push_back({&fc, effHp, rt.baseDmg, rt.adjMask, rt.attackTurn});
                }
                if (uncovered.empty())
                    continue;
                std::stable_sort(uncovered.begin(), uncovered.end(), [](const UncoveredDefender & a, const UncoveredDefender & b) {
                    const double sa = a.baseDmg * a.effHp;
                    const double sb = b.baseDmg * b.effHp;
                    if (sa != sb)
                        return sa > sb;
                    if (std::popcount(a.adjMask) != std::popcount(b.adjMask))
                        return std::popcount(a.adjMask) < std::popcount(b.adjMask);
                    return a.d->ki < b.d->ki;
                });
                double remHp = chosenCap->hp;
                int remSteps = chosenCap->steps;
                bool anyHit = false;
                defenderHp.resize(uncovered.size());
                defenderFired.assign(uncovered.size(), 0);
                for (std::size_t ui = 0; ui < uncovered.size(); ++ui)
                    defenderHp[ui] = uncovered[ui].effHp;
                std::uint8_t usedAdjMask = 0;
                for (std::size_t ui = 0; ui < uncovered.size(); ++ui)
                {
                    const auto & item = uncovered[ui];
                    if (item.attackTurn > firstFriendlyTurn)
                        continue;
                    const auto & fc = *item.d;
                    if (fc.maxRange == 1 &&
                        !claimLowestDirBit(static_cast<std::uint8_t>(item.adjMask & ~usedAdjMask), usedAdjMask))
                        continue;
                    anyHit = true;
                    defenderFired[ui] = 1;
                    const double hpBefore = remHp;
                    const double rawF1 = terrainReducedDamage(defRule, item.baseDmg, defenderHp[ui], remSteps);
                    remHp = engineHpAfterReply(remHp, engineShotDamage(rawF1));
                    remSteps = ceilHpSteps(remHp);
                    if (fc.maxRange == 1 && remHp > 0.0 && self.unitCanCounterAtDistance(capKi, 1))
                    {
                        const double retBase = self.maxWeaponBaseDamage(capKi, fc.ki, 1);
                        if (retBase > 0.0)
                        {
                            const int effMb = self.unitCanMoveAndFire(fc.ki) ? fc.rawMove : 0;
                            const TerrainDefenseRule dDef = self.bestMeleeFiringDefense(
                                fc.ki, fc.pos, tile, fc.rawMove, std::max(1, effMb));
                            const double rawCtr = sameActionCounterDamage(
                                dDef, retBase, hpBefore, rawF1, ceilHpSteps(defenderHp[ui]));
                            defenderHp[ui] = engineHpAfterReply(defenderHp[ui], engineShotDamage(rawCtr));
                        }
                    }
                    if (remSteps <= 0)
                        break;
                }
                std::vector<std::uint8_t> tmpBlocked(1, 0);
                auto & spentOut = cand.activeCap != nullptr ? friendlyActiveF1Spent : friendlySpent;
                resolveUncoveredMultiTurnNode(
                    self, 0, tile, capKi, capPts, chosenCap->origRate, chosenCap->origHp, capperArriveTurns,
                    firstFriendlyTurn, horizon, 0, 1.0, defRule,
                    cand.activeCap != nullptr, false, anyHit,
                    remHp, remSteps, carriedBeforeF1, hasLiveOvermatch, false,
                    uncovered, defenderHp, defenderFired, spentOut, tmpBlocked, nullptr);
                if (tmpBlocked[0] != 0)
                    enemyBlockedCols[cand.col] = 1;
            }
        }

        struct ConservedSeqAgent
        {
            TilePoint pos{INVALID_TILE};
            int availTurn{0};
            int gridId{-1};
            int move{1};
            int capTurns{2};
            int extraCapTurns{0};
            int unitKi{NO_UNIT};
            bool isTr{false};
        };

        static int evalConservedSeqAgentFinish(
            const UnifiedTeamEvaluator & self,
            const ConservedSeqAgent & ag,
            const UnifiedTeamEvaluator::ContestedNeutralEntry & cn)
        {
            if (ag.availTurn != 0 || ag.unitKi == NO_UNIT)
            {
                const int mt = self.gridTurnSteppedTurns(ag.gridId, ag.pos, cn.tile, ag.move, false);
                return mt < UNIFIED_UNREACHABLE_COST ? (ag.availTurn + std::max(1, mt) + ag.capTurns - 1)
                                                     : UNIFIED_UNREACHABLE_COST;
            }
            const auto & list = ag.isTr ? cn.enemyTrCapFinish : cn.enemyCapFinish;
            for (const auto & [k, ft] : list)
            {
                if (k == ag.unitKi)
                    return ft + ag.extraCapTurns;
            }
            return UNIFIED_UNREACHABLE_COST;
        }

        static MilliFunds computeSequentialEnemyStockValue(
            const UnifiedTeamEvaluator & self,
            std::span<const std::int32_t> removedEnemyIndices,
            std::span<const std::uint8_t> enemyBlockedCols,
            bool excludeOurOwnedCols,
            int hDelay,
            std::vector<std::int32_t> * enemyFinishTurnByColOut = nullptr,
            std::vector<UnifiedTeamEvaluator::EnemyNeutralCommitment> * agentCommitmentsOut = nullptr)
        {
            if (enemyFinishTurnByColOut != nullptr)
                enemyFinishTurnByColOut->assign(self.m_stockField.columnCount(), std::numeric_limits<std::int32_t>::max());
            if (agentCommitmentsOut != nullptr)
                agentCommitmentsOut->clear();
            if (!self.m_stockContext.valid() || hDelay <= 1)
                return 0;
            const int capPts = self.m_stockField.capturePointsToCapture() > 0
                ? self.m_stockField.capturePointsToCapture() : DEFAULT_CAP_PTS;
            struct SeqEnemyNode
            {
                std::size_t col{0};
                TilePoint tile{INVALID_TILE};
                MilliFunds oneTurnSwing{0};
            };
            std::vector<SeqEnemyNode> nodes;
            const std::size_t nodeCount = self.m_stockContext.nodeCount();
            nodes.reserve(nodeCount);
            for (std::size_t n = 0; n < nodeCount; ++n)
            {
                const OwnerSign owner = self.m_stockContext.nodeOwner(n);
                if (owner == OwnerSign::Enemy || (excludeOurOwnedCols && owner == OwnerSign::Ours))
                    continue;
                const TilePoint tile = self.m_stockContext.nodeTile(n);
                if (tile == INVALID_TILE)
                    continue;
                const std::int32_t col = self.m_stockField.columnSlotAt(tile);
                if (col < 0 || (static_cast<std::size_t>(col) < enemyBlockedCols.size() &&
                                enemyBlockedCols[static_cast<std::size_t>(col)] != 0))
                    continue;
                const MilliFunds swing = self.propertyIncomeOneTurnSwingAt(tile);
                if (swing > 0)
                    nodes.push_back({static_cast<std::size_t>(col), tile, swing});
            }
            if (nodes.empty())
                return 0;
            struct SeqEnemyCapper
            {
                int ki{NO_UNIT};
                TilePoint pos{INVALID_TILE};
                TilePoint activeTile{INVALID_TILE};
                TilePoint firstTile{INVALID_TILE};
                MilliFunds firstOneTurnSwing{0};
                MilliFunds totalVal{0};
                int availTurn{0};
                int gridId{NO_UNIT};
                int move{1};
                int capTurns{2};
                int carried{0};
                int rate{UNIT_HP_STEPS};
            };
            std::vector<SeqEnemyCapper> agents;
            for (std::size_t e = 0; e < self.m_local.units.size(); ++e)
            {
                const auto & ep = self.m_local.units[e];
                if (!ep.present || !ep.enemy || !ep.capper || ep.movement <= 0 || ep.tile == INVALID_TILE)
                    continue;
                const auto eIdx = static_cast<std::int32_t>(e);
                if (self.m_stockField.enemyRowOf(eIdx) == NO_STOCK_ROW)
                    continue;
                if (std::ranges::find(removedEnemyIndices, eIdx) != removedEnemyIndices.end())
                    continue;
                const int gridId = UnifiedTeamEvaluator::pawnTravelGrid(ep);
                if (gridId < 0 || static_cast<std::size_t>(gridId) >= self.m_local.grids.size())
                    continue;
                const int origHp = (e < self.m_knowledge.units().size() && self.m_knowledge.units()[e].hpRounded > 0)
                    ? self.m_knowledge.units()[e].hpRounded : UNIT_HP_STEPS;
                const int origRate = (e < self.m_knowledge.units().size() && self.m_knowledge.units()[e].captureRate > 0)
                    ? self.m_knowledge.units()[e].captureRate : origHp;
                const double baseHp = ep.realHp >= 0.0 ? ep.realHp : static_cast<double>(origHp);
                const int steps = std::max(1, ceilHpSteps(baseHp));
                const int rate = std::max(1, replyCaptureRate(origRate, std::max(0, origHp - steps), false, origHp));
                const int carried = e < self.m_knowledge.units().size() ? self.m_knowledge.units()[e].capturePoints : 0;
                agents.push_back({
                    eIdx, ep.tile, carried > 0 ? ep.tile : INVALID_TILE, INVALID_TILE, 0, 0, 0, gridId,
                    std::max(1, ep.movement), roundUpCapTurns(capPts, rate), carried, rate});
            }
            if (agents.empty())
                return 0;
            std::vector<std::uint8_t> claimed(nodes.size(), 0);
            MilliFunds total = 0;
            for (;;)
            {
                int bestAg = NO_UNIT;
                std::size_t bestNi = 0;
                int bestFin = hDelay;
                MilliFunds bestVal = 0;
                for (std::size_t ni = 0; ni < nodes.size(); ++ni)
                {
                    if (claimed[ni] != 0)
                        continue;
                    const auto & nd = nodes[ni];
                    for (int ai = 0; ai < static_cast<int>(agents.size()); ++ai)
                    {
                        const auto & ag = agents[static_cast<std::size_t>(ai)];
                        if (ag.availTurn >= hDelay)
                            continue;
                        int finT = hDelay;
                        if (ag.activeTile == nd.tile && ag.carried > 0)
                        {
                            finT = ag.availTurn + roundUpCapTurns(std::max(0, capPts - ag.carried), ag.rate);
                        }
                        else
                        {
                            const int mt = self.gridTurnSteppedTurns(ag.gridId, ag.pos, nd.tile, ag.move, false);
                            if (mt >= UNIFIED_UNREACHABLE_COST)
                                continue;
                            finT = ag.availTurn + std::max(1, mt) + ag.capTurns - 1;
                        }
                        if (finT >= hDelay)
                            continue;
                        const MilliFunds val = nd.oneTurnSwing * static_cast<MilliFunds>(hDelay - finT);
                        if (val > bestVal || (val == bestVal && finT < bestFin))
                        {
                            bestVal = val;
                            bestFin = finT;
                            bestAg = ai;
                            bestNi = ni;
                        }
                    }
                }
                if (bestAg < 0 || bestVal <= 0)
                    break;
                claimed[bestNi] = 1;
                checkedAdd(total, bestVal);
                if (enemyFinishTurnByColOut != nullptr && nodes[bestNi].col < enemyFinishTurnByColOut->size())
                    (*enemyFinishTurnByColOut)[nodes[bestNi].col] = bestFin;
                auto & winAg = agents[static_cast<std::size_t>(bestAg)];
                if (winAg.firstTile == INVALID_TILE)
                {
                    winAg.firstTile = nodes[bestNi].tile;
                    winAg.firstOneTurnSwing = nodes[bestNi].oneTurnSwing;
                }
                checkedAdd(winAg.totalVal, bestVal);
                winAg.pos = nodes[bestNi].tile;
                winAg.activeTile = INVALID_TILE;
                winAg.carried = 0;
                winAg.availTurn = bestFin;
            }
            if (agentCommitmentsOut != nullptr)
            {
                for (const auto & ag : agents)
                {
                    if (ag.totalVal > 0)
                    {
                        agentCommitmentsOut->push_back({
                            ag.ki, 0, ag.firstTile, ag.firstOneTurnSwing, ag.pos, ag.availTurn});
                    }
                }
            }
            return total;
        }

        static std::vector<int> buildConservedEnemyEta(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            int hDelay, int capPtsCn, int stdCapTurns)
        {
            std::vector<ConservedSeqAgent> agents;
            for (std::size_t e = 0; e < self.m_local.units.size(); ++e)
            {
                const auto & ep = self.m_local.units[e];
                if (!ep.enemy || state.aliveAfterReply[e] == 0)
                    continue;
                const int eSteps = ceilHpSteps(state.hpAfterReply[e]);
                if (eSteps <= 0)
                    continue;
                if (ep.capper)
                {
                    const int origHp = (e < self.m_knowledge.units().size() && self.m_knowledge.units()[e].hpRounded > 0)
                        ? self.m_knowledge.units()[e].hpRounded : UNIT_HP_STEPS;
                    const int origRate = (e < self.m_knowledge.units().size() && self.m_knowledge.units()[e].captureRate > 0)
                        ? self.m_knowledge.units()[e].captureRate : origHp;
                    const int rate = replyCaptureRate(origRate, std::max(0, origHp - eSteps), false, origHp);
                    if (rate <= 0)
                        continue;
                    const int carried = e < self.m_knowledge.units().size() ? self.m_knowledge.units()[e].capturePoints : 0;
                    const int cTurns = roundUpCapTurns(capPtsCn, rate);
                    const int extra = std::max(0, cTurns - roundUpCapTurns(capPtsCn, origRate));
                    const int avail = carried > 0 ? roundUpCapTurns(capPtsCn - carried, rate) : 0;
                    agents.push_back({state.posAfterReply[e], avail, UnifiedTeamEvaluator::pawnTravelGrid(ep),
                                      std::max(1, ep.movement), cTurns, extra, static_cast<int>(e), false});
                    continue;
                }
                for (const int cKi : ep.loadedCargoKis)
                {
                    if (cKi >= 0 && static_cast<std::size_t>(cKi) < self.m_local.units.size() &&
                        self.m_local.units[static_cast<std::size_t>(cKi)].capper)
                    {
                        const auto & cp = self.m_local.units[static_cast<std::size_t>(cKi)];
                        agents.push_back({state.posAfterReply[e], 0, UnifiedTeamEvaluator::pawnTravelGrid(cp),
                                          std::max(1, cp.movement), stdCapTurns, 0, static_cast<int>(e), true});
                        break;
                    }
                }
            }
            std::vector<int> localEta(self.m_static->contestedNeutrals.size(), UNIFIED_UNREACHABLE_COST);
            if (agents.empty())
                return localEta;
            std::vector<std::uint8_t> claimed(self.m_static->contestedNeutrals.size(), 0);
            for (;;)
            {
                int bestAg = NO_UNIT;
                std::size_t bestCi = 0;
                int bestFin = hDelay;
                MilliFunds bestVal = 0;
                for (std::size_t ci = 0; ci < self.m_static->contestedNeutrals.size(); ++ci)
                {
                    if (claimed[ci] != 0)
                        continue;
                    const auto & cn = self.m_static->contestedNeutrals[ci];
                    for (int ai = 0; ai < static_cast<int>(agents.size()); ++ai)
                    {
                        const auto & ag = agents[static_cast<std::size_t>(ai)];
                        if (ag.availTurn >= hDelay || ag.gridId < 0)
                            continue;
                        const int candFin = evalConservedSeqAgentFinish(self, ag, cn);
                        if (candFin >= hDelay)
                            continue;
                        const MilliFunds candVal = cn.rawIncomePerTurn * static_cast<MilliFunds>(hDelay - candFin);
                        if (candFin < bestFin || (candFin == bestFin && candVal > bestVal))
                        {
                            bestFin = candFin;
                            bestVal = candVal;
                            bestAg = ai;
                            bestCi = ci;
                        }
                    }
                }
                if (bestAg < 0)
                    break;
                claimed[bestCi] = 1;
                localEta[bestCi] = bestFin;
                auto & winAg = agents[static_cast<std::size_t>(bestAg)];
                winAg.pos = self.m_static->contestedNeutrals[bestCi].tile;
                winAg.availTurn = bestFin;
                winAg.unitKi = NO_UNIT;
                winAg.isTr = false;
            }
            return localEta;
        }

        static MilliFunds computeConservedNeutralDenial(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            std::span<const std::int32_t> witTurns,
            std::span<const std::pair<TilePoint, int>> matchedStratTurns,
            std::span<const std::uint8_t> blocked,
            std::span<const std::uint8_t> enemyBlockedCols,
            std::int32_t hDelay)
        {
            MilliFunds denialVal = 0;
            const int capPtsCn = self.m_stockField.capturePointsToCapture() > 0
                ? self.m_stockField.capturePointsToCapture() : DEFAULT_CAP_PTS;
            const int stdCapTurns = roundUpCapTurns(capPtsCn, UNIT_HP_STEPS);
            ConservedEnemyEtaKey etaKey;
            etaKey.aliveWords.reserve(1 + self.m_local.units.size() * 2);
            etaKey.aliveWords.push_back(static_cast<std::uint64_t>(static_cast<std::uint32_t>(hDelay)));
            for (std::size_t e = 0; e < self.m_local.units.size(); ++e)
            {
                const auto & ep = self.m_local.units[e];
                if (!ep.enemy || state.aliveAfterReply[e] == 0)
                    continue;
                const int eSteps = ceilHpSteps(state.hpAfterReply[e]);
                if (eSteps <= 0 || (!ep.capper && ep.loadedCargoKis.empty()))
                    continue;
                const TilePoint ePos = state.posAfterReply[e];
                const bool fired = e < state.firedInE0.size() && state.firedInE0[e] != 0 &&
                    e < state.isDeterredShooter.size() && state.isDeterredShooter[e] == 0;
                const std::uint64_t idStepsWord =
                    (static_cast<std::uint64_t>(static_cast<std::uint32_t>(e)) << HALF_WORD_BITS) |
                    (static_cast<std::uint64_t>(static_cast<std::uint32_t>(eSteps)) << 1) |
                    static_cast<std::uint64_t>(fired ? 1U : 0U);
                const std::uint64_t posWord =
                    (static_cast<std::uint64_t>(static_cast<std::uint32_t>(ePos.x)) << HALF_WORD_BITS) |
                    static_cast<std::uint64_t>(static_cast<std::uint32_t>(ePos.y));
                etaKey.aliveWords.push_back(idStepsWord);
                etaKey.aliveWords.push_back(posWord);
            }
            std::vector<int> localEta;
            const std::vector<int> * etaPtr = nullptr;
            if (self.m_fast && self.m_fast->stockMemo)
            {
                if (const auto cIt = self.m_fast->stockMemo->conservedEnemyEtaCache.find(etaKey);
                    cIt != self.m_fast->stockMemo->conservedEnemyEtaCache.end())
                    etaPtr = &cIt->second;
            }
            if (etaPtr == nullptr)
            {
                localEta = buildConservedEnemyEta(self, state, hDelay, capPtsCn, stdCapTurns);
                if (self.m_fast && self.m_fast->stockMemo && !self.m_workerNeedsMainThread)
                {
                    auto [insIt, _] = self.m_fast->stockMemo->conservedEnemyEtaCache.emplace(
                        std::move(etaKey), std::move(localEta));
                    etaPtr = &insIt->second;
                }
                else
                {
                    etaPtr = &localEta;
                }
            }
            const std::vector<int> & conservedEnemyEta = *etaPtr;
            for (std::size_t ci = 0; ci < self.m_static->contestedNeutrals.size(); ++ci)
            {
                const auto & cn = self.m_static->contestedNeutrals[ci];
                if (cn.stockNodeIdx < 0 || static_cast<std::size_t>(cn.stockNodeIdx) >= witTurns.size())
                    continue;
                if (static_cast<std::size_t>(cn.stockNodeIdx) < blocked.size() &&
                    blocked[static_cast<std::size_t>(cn.stockNodeIdx)] != 0)
                    continue;
                const int eEta = conservedEnemyEta[ci];
                if (eEta >= hDelay)
                    continue;
                std::int32_t ourTurn = witTurns[static_cast<std::size_t>(cn.stockNodeIdx)];
                for (const auto & [mtTile, mtTurn] : matchedStratTurns)
                {
                    if (mtTile == cn.tile && mtTurn < ourTurn)
                        ourTurn = mtTurn;
                }
                if (ourTurn >= hDelay || ourTurn > eEta)
                    continue;
                const std::int32_t col = self.m_stockField.columnSlotAt(cn.tile);
                const bool blockedInEnemyVal = col >= 0 &&
                    static_cast<std::size_t>(col) < enemyBlockedCols.size() &&
                    enemyBlockedCols[static_cast<std::size_t>(col)] != 0;
                if (!blockedInEnemyVal)
                {
                    const MilliFunds deniedIncome = scalePaybackToRelevanceHorizon(
                        cn.rawIncomePerTurn * static_cast<MilliFunds>(hDelay - eEta), hDelay);
                    if (deniedIncome > 0)
                        checkedAdd(denialVal, deniedIncome);
                }
                // Skip strategic surplus/bonus denial here when computeEnemyStrategicPropertyRisk already prices it (avoids 2x jump).
                const bool pricedInEnemyStratRisk = std::ranges::any_of(
                    self.m_static->evalStrategicProps, [&](const UnifiedTeamEvaluator::EvalStrategicProperty & ep) {
                        return ep.owner == OwnerSign::Neutral && ep.tile == cn.tile;
                    });
                if (!pricedInEnemyStratRisk && self.m_productionModel != nullptr && self.m_productionModel->valid())
                {
                    const MilliFunds deniedProd =
                        self.m_productionModel->siteCaptureProductionSurplus(cn.tile, eEta, hDelay, TeamSide::Enemy);
                    if (deniedProd > 0)
                        checkedAdd(denialVal, deniedProd);
                    const MilliFunds deniedBonus =
                        self.m_productionModel->combatBonusCaptureValue(cn.tile, eEta, hDelay, true, false);
                    if (deniedBonus > 0)
                        checkedAdd(denialVal, deniedBonus);
                }
            }
            return denialVal;
        }

        struct FactoryOccView
        {
            std::uint32_t attGen{0};
            std::span<const std::uint32_t> attGrid{};
            std::span<const std::uint8_t> attMask{};
            std::uint32_t defGen{0};
            std::span<const std::uint32_t> defGrid{};
            std::span<const std::uint8_t> defMask{};
        };

        static int resolveProdTemplateIdxByUnitId(const ProductionModelInput & prodIn, const QString & unitId)
        {
            if (unitId.isEmpty())
                return NO_UNIT;
            for (std::size_t ti = 0; ti < prodIn.templates.size(); ++ti)
            {
                if (prodIn.templates[ti].unitId.compare(unitId, Qt::CaseInsensitive) == 0)
                    return static_cast<int>(ti);
            }
            return NO_UNIT;
        }

        static void appendFactorySpawnDefendersCore(
            const UnifiedTeamEvaluator & self,
            bool defenderIsEnemy,
            int capTmplIdx,
            qint32 excludedOwnerId,
            TilePoint tile,
            int firstStrikeTurn,
            int minFinish,
            const FactoryOccView & occ,
            bool capperCountersMelee,
            std::vector<CapThreatDef> & simDefs)
        {
            if (self.m_productionModel == nullptr || !self.m_productionModel->valid() || capTmplIdx == NO_UNIT)
                return;
            const auto & prodIn = self.m_productionModel->input();
            if (prodIn.sites.empty() || prodIn.templates.empty() ||
                capTmplIdx < 0 || static_cast<std::size_t>(capTmplIdx) >= prodIn.templates.size())
            {
                return;
            }
            const auto & capTmpl = prodIn.templates[static_cast<std::size_t>(capTmplIdx)];
            const OwnerSign defOwner = defenderIsEnemy ? OwnerSign::Enemy : OwnerSign::Ours;
            struct SiteSpawnOption
            {
                std::size_t siteIdx{0};
                std::int32_t ownerId{NO_UNIT};
                MilliFunds openFunds{0};
                MilliFunds perTurnInc{0};
                MilliFunds cost{0};
                int sTurn{0};
                int rankTurn{UNIFIED_UNREACHABLE_COST};
                int tmplIdx{0};
                CapThreatDef def{};
            };
            std::vector<SiteSpawnOption> options;
            for (std::size_t si = 0; si < prodIn.sites.size(); ++si)
            {
                const auto & site = prodIn.sites[si];
                if (site.tile == INVALID_TILE || site.owner == OwnerSign::Neutral)
                    continue;
                if (excludedOwnerId == NO_OWNER)
                {
                    if (site.owner != defOwner)
                        continue;
                }
                else if (defenderIsEnemy)
                {
                    if (site.owner != OwnerSign::Enemy)
                        continue;
                }
                else if (site.owner == OwnerSign::Enemy &&
                         (!site.ownerDawnFinance.has_value() || site.ownerDawnFinance->ownerId == excludedOwnerId))
                {
                    continue;
                }
                const bool siteIsEnemy = (site.owner == OwnerSign::Enemy);
                int minSpawnTurn = 0;
                if (site.tile.x >= 0 && site.tile.x < self.m_local.width &&
                    site.tile.y >= 0 && site.tile.y < self.m_local.height)
                {
                    const std::size_t sCell =
                        static_cast<std::size_t>(site.tile.y) * static_cast<std::size_t>(self.m_local.width) +
                        static_cast<std::size_t>(site.tile.x);
                    const bool attOcc = (sCell < occ.attMask.size() && occ.attMask[sCell] != 0) ||
                        (sCell < occ.attGrid.size() && occ.attGrid[sCell] == occ.attGen);
                    if (attOcc)
                        continue;
                    // Post-F0 own unit parked on our factory blocks F0 spawn; enemy units can still vacate on E0.
                    const bool defOcc = (sCell < occ.defMask.size() && occ.defMask[sCell] != 0) ||
                        (sCell < occ.defGrid.size() && occ.defGrid[sCell] == occ.defGen);
                    if (!siteIsEnemy && defOcc)
                        minSpawnTurn = 1;
                }
                MilliFunds openFunds = 0;
                MilliFunds perTurnInc = 0;
                std::int32_t ownerId = NO_UNIT;
                if (siteIsEnemy)
                {
                    if (site.ownerDawnFinance.has_value())
                    {
                        openFunds = std::max<MilliFunds>(0, site.ownerDawnFinance->openingFunds);
                        perTurnInc = std::max<MilliFunds>(0, site.ownerDawnFinance->income);
                        ownerId = site.ownerDawnFinance->ownerId;
                    }
                    else
                    {
                        openFunds = std::max<MilliFunds>({0, site.ownerAvailableFunds, site.ownerLiquidFunds});
                        perTurnInc = std::max<MilliFunds>(0, site.ownerIncome);
                    }
                }
                else
                {
                    openFunds = std::max<MilliFunds>({0, prodIn.currentFunds, site.ownerAvailableFunds, site.ownerLiquidFunds});
                    perTurnInc = std::max<MilliFunds>({0, prodIn.nextTurnIncome, site.ownerIncome});
                }
                if (openFunds <= 0 && perTurnInc <= 0)
                    continue;
                for (std::size_t bi = 0; bi < site.buildableTemplateIndices.size(); ++bi)
                {
                    const int ti = site.buildableTemplateIndices[bi];
                    if (ti < 0 || static_cast<std::size_t>(ti) >= prodIn.templates.size())
                        continue;
                    const auto & tmpl = prodIn.templates[static_cast<std::size_t>(ti)];
                    if (!tmpl.hasWeapons || static_cast<std::size_t>(capTmplIdx) >= tmpl.baseDamageVsTemplate.size())
                        continue;
                    const double bD = tmpl.baseDamageVsTemplate[static_cast<std::size_t>(capTmplIdx)];
                    if (bD <= 0.0)
                        continue;
                    const MilliFunds cost = (bi < site.buildableTemplateCosts.size() && site.buildableTemplateCosts[bi] > 0)
                        ? site.buildableTemplateCosts[bi] : tmpl.cost;
                    if (cost <= 0)
                        continue;
                    int sTurn = minSpawnTurn;
                    if (openFunds < cost)
                    {
                        if (perTurnInc <= 0)
                            continue;
                        const MilliFunds gap = cost - openFunds;
                        const MilliFunds turnsNeeded = (gap + perTurnInc - 1) / perTurnInc;
                        if (turnsNeeded >= minFinish)
                            continue;
                        sTurn = std::max(minSpawnTurn, static_cast<int>(turnsNeeded));
                    }
                    const int localGrid = self.mapProdGridToLocalGrid(tmpl.gridId);
                    if (localGrid < 0 || static_cast<std::size_t>(localGrid) >= self.m_local.grids.size())
                        continue;
                    const int minR = std::max(1, tmpl.minRange);
                    const int maxR = std::max(minR, tmpl.maxRange);
                    int rawMove = UNIFIED_UNREACHABLE_COST;
                    if (tmpl.canMoveAndFire)
                    {
                        rawMove = self.gridAttackRingTurnSteppedTurns(
                            localGrid, site.tile, tile, std::max(0, tmpl.movementPoints), minR, maxR);
                    }
                    else
                    {
                        const int md = manhattanDistance(site.tile, tile);
                        if (md >= minR && md <= maxR)
                        {
                            rawMove = 0;
                        }
                        else if (tmpl.movementPoints > 0)
                        {
                            const int moveTurns = self.gridAttackRingTurnSteppedTurns(
                                localGrid, site.tile, tile, tmpl.movementPoints, minR, maxR);
                            if (moveTurns < UNIFIED_UNREACHABLE_COST)
                                rawMove = std::max(1, moveTurns) + 1;
                        }
                    }
                    if (rawMove >= UNIFIED_UNREACHABLE_COST)
                        continue;
                    const int travelTurns = std::max(1, rawMove);
                    const int maxSpawnTurn = minFinish - 1 - travelTurns - 1;
                    if (sTurn > maxSpawnTurn)
                        continue;
                    double cBase = 0.0;
                    TerrainDefenseRule cDef{};
                    if (maxR == 1 && capperCountersMelee &&
                        static_cast<std::size_t>(ti) < capTmpl.baseDamageVsTemplate.size())
                    {
                        cBase = std::max(0.0, capTmpl.baseDamageVsTemplate[static_cast<std::size_t>(ti)]);
                        if (cBase > 0.0 && self.m_local.defense)
                        {
                            int sampleKi = NO_UNIT;
                            for (std::size_t u = 0; u < self.m_local.units.size() && u < self.m_knowledge.units().size(); ++u)
                            {
                                if (self.m_local.units[u].enemy == siteIsEnemy &&
                                    self.m_knowledge.units()[u].unitId.compare(tmpl.unitId, Qt::CaseInsensitive) == 0)
                                {
                                    sampleKi = static_cast<int>(u);
                                    break;
                                }
                            }
                            TilePoint meleeTile = site.tile;
                            const auto & gridObj = self.m_local.grids[static_cast<std::size_t>(localGrid)];
                            for (const EntryDirection dir : ENTRY_DIRECTIONS)
                            {
                                const StepVector sv = entryStep(dir);
                                const TilePoint adj{tile.x + sv.dx, tile.y + sv.dy};
                                if (gridObj.onGrid(adj.x, adj.y) && UnifiedTeamEvaluator::tileEnterable(gridObj, adj))
                                {
                                    meleeTile = adj;
                                    break;
                                }
                            }
                            if (sampleKi != NO_UNIT)
                                cDef = self.m_local.defense(sampleKi, meleeTile);
                        }
                    }
                    // Emit one option per legal spawn turn so an open factory can reinforce across multiple turns.
                    for (int curSTurn = sTurn; curSTurn <= maxSpawnTurn; ++curSTurn)
                    {
                        const int at = curSTurn + 1 + travelTurns;
                        if (at >= minFinish)
                            break;
                        options.push_back({si, ownerId, openFunds, perTurnInc, cost, curSTurn, std::max(at, firstStrikeTurn), ti,
                                           {NO_UNIT - static_cast<int>(si), maxR, UNIFIED_HP_STEPS_DOUBLE, bD, at, cDef, cBase}});
                    }
                }
            }
            if (options.empty())
                return;
            // Conserve one spawn per (site, turn) and enforce cumulative per-turn cashflow within each ownerId.
            std::stable_sort(options.begin(), options.end(), [](const SiteSpawnOption & a, const SiteSpawnOption & b) {
                if (a.rankTurn != b.rankTurn)
                    return a.rankTurn < b.rankTurn;
                if (a.def.baseDmg != b.def.baseDmg)
                    return a.def.baseDmg > b.def.baseDmg;
                return std::tuple{a.sTurn, a.cost, a.siteIdx, a.tmplIdx} < std::tuple{b.sTurn, b.cost, b.siteIdx, b.tmplIdx};
            });
            std::vector<std::pair<std::size_t, int>> usedSiteTurns;
            struct OwnerCashflow
            {
                std::int32_t ownerId{NO_UNIT};
                MilliFunds openFunds{0};
                MilliFunds perTurnInc{0};
                std::vector<MilliFunds> spentAtTurn;
            };
            std::vector<OwnerCashflow> cashflows;
            for (const auto & opt : options)
            {
                const std::pair<std::size_t, int> stPair{opt.siteIdx, opt.sTurn};
                if (std::ranges::find(usedSiteTurns, stPair) != usedSiteTurns.end())
                    continue;
                OwnerCashflow * cfPtr = nullptr;
                for (auto & cf : cashflows)
                {
                    if (cf.ownerId == opt.ownerId)
                    {
                        cfPtr = &cf;
                        break;
                    }
                }
                if (cfPtr == nullptr)
                {
                    cashflows.push_back({opt.ownerId, opt.openFunds, opt.perTurnInc, {}});
                    cfPtr = &cashflows.back();
                }
                const std::size_t tIdx = static_cast<std::size_t>(std::max(0, opt.sTurn));
                const std::size_t checkLen = std::max(cfPtr->spentAtTurn.size(), tIdx + 1);
                bool affordable = true;
                MilliFunds cumSpent = 0;
                for (std::size_t t = 0; t < checkLen; ++t)
                {
                    if (t < cfPtr->spentAtTurn.size())
                        cumSpent += cfPtr->spentAtTurn[t];
                    if (t == tIdx)
                        cumSpent += opt.cost;
                    const MilliFunds availAtT = cfPtr->openFunds + static_cast<MilliFunds>(t) * cfPtr->perTurnInc;
                    if (cumSpent > availAtT)
                    {
                        affordable = false;
                        break;
                    }
                }
                if (!affordable)
                    continue;
                usedSiteTurns.push_back(stPair);
                if (cfPtr->spentAtTurn.size() <= tIdx)
                    cfPtr->spentAtTurn.resize(tIdx + 1, 0);
                cfPtr->spentAtTurn[tIdx] += opt.cost;
                simDefs.push_back(opt.def);
            }
        }

        static TerrainDefenseRule fastStockDefenseAt(
            const UnifiedTeamEvaluator & self, int ki, TilePoint at)
        {
            if (self.m_static && self.m_static->flatDefenseValid &&
                ki >= 0 && static_cast<std::size_t>(ki) < self.m_static->unitCount &&
                at.x >= 0 && at.x < self.m_local.width && at.y >= 0 && at.y < self.m_local.height)
            {
                const std::size_t cell = static_cast<std::size_t>(at.y) * static_cast<std::size_t>(self.m_local.width) +
                    static_cast<std::size_t>(at.x);
                return self.m_static->flatDefenseTable.at(static_cast<std::size_t>(ki), cell);
            }
            return self.m_local.defense ? self.m_local.defense(ki, at) : TerrainDefenseRule{};
        }

        static int cachedProdTemplateIdxForUnit(const UnifiedTeamEvaluator & self, int capKi)
        {
            if (capKi < 0)
                return NO_UNIT;
            if (self.m_static && static_cast<std::size_t>(capKi) < self.m_static->unitProdTmplIdx.size())
                return self.m_static->unitProdTmplIdx[static_cast<std::size_t>(capKi)];
            if (self.m_productionModel != nullptr && self.m_productionModel->valid() &&
                static_cast<std::size_t>(capKi) < self.m_knowledge.units().size())
            {
                return resolveProdTemplateIdxByUnitId(
                    self.m_productionModel->input(), self.m_knowledge.units()[static_cast<std::size_t>(capKi)].unitId);
            }
            return NO_UNIT;
        }

        static void appendFactorySpawnDefenders(
            const UnifiedTeamEvaluator & self,
            bool defenderIsEnemy,
            int capKi,
            TilePoint tile,
            int firstStrikeTurn,
            int minFinish,
            std::uint32_t occAttGen,
            const std::vector<std::uint32_t> & occAttGrid,
            std::uint32_t occDefGen,
            const std::vector<std::uint32_t> & occDefGrid,
            bool capperCountersMelee,
            std::vector<CapThreatDef> & simDefs)
        {
            if (self.m_productionModel == nullptr || !self.m_productionModel->valid() ||
                capKi < 0 || static_cast<std::size_t>(capKi) >= self.m_knowledge.units().size())
            {
                return;
            }
            const int capTmplIdx = cachedProdTemplateIdxForUnit(self, capKi);
            const FactoryOccView occ{occAttGen, occAttGrid, {}, occDefGen, occDefGrid, {}};
            appendFactorySpawnDefendersCore(
                self, defenderIsEnemy, capTmplIdx, NO_OWNER, tile, firstStrikeTurn, minFinish,
                occ, capperCountersMelee, simDefs);
        }

        static int runCapperDefenseSimLoop(
            const UnifiedTeamEvaluator & self,
            std::vector<CapThreatDef> & simDefs,
            double simHp,
            int simCarried,
            int origHp,
            int origRate,
            int capPts,
            int firstStrikeTurn,
            int minFinish,
            const TerrainDefenseRule & capDef)
        {
            std::stable_sort(simDefs.begin(), simDefs.end(), [](const CapThreatDef & a, const CapThreatDef & b) {
                const double sa = a.baseDmg * a.hp;
                const double sb = b.baseDmg * b.hp;
                if (sa != sb)
                    return sa > sb;
                return a.sortKey < b.sortKey;
            });
            int simSteps = ceilHpSteps(simHp);
            for (int t = firstStrikeTurn; t < minFinish; ++t)
            {
                int meleeHits = 0;
                for (auto & sd : simDefs)
                {
                    if (sd.ovKi != NO_UNIT)
                        sd.hp = std::min(sd.hp, postOvermatchSurvivalHp(self, sd.ovKi, sd.ovIsEnemy, sd.ovOrigHp, sd.ovCost, t));
                    if (sd.hp <= 0.0 || sd.attackT > t)
                        continue;
                    if (sd.maxR == 1)
                    {
                        if (meleeHits >= ADJACENT_DIRECTION_COUNT)
                            continue;
                        ++meleeHits;
                    }
                    const double hpBefore = simHp;
                    const double rawDmg = terrainReducedDamage(capDef, sd.baseDmg, sd.hp, simSteps);
                    const double hit = engineShotDamage(rawDmg);
                    if (hit <= 0.0)
                        continue;
                    simHp = engineHpAfterReply(simHp, hit);
                    simSteps = ceilHpSteps(simHp);
                    if (sd.maxR == 1 && simHp > 0.0 && sd.counterBase > 0.0)
                    {
                        const double rawCtr = sameActionCounterDamage(
                            sd.counterDef, sd.counterBase, hpBefore, rawDmg, ceilHpSteps(sd.hp));
                        sd.hp = engineHpAfterReply(sd.hp, engineShotDamage(rawCtr));
                    }
                    if (simSteps <= 0)
                        return minFinish;
                }
                simCarried += replyCaptureRate(origRate, std::max(0, origHp - simSteps), false, origHp);
                if (simCarried >= capPts)
                    return t;
            }
            return minFinish;
        }

        static int simulateCapperFinishTurn(
            const UnifiedTeamEvaluator & self,
            std::span<const StockDefUnitPair> defenders,
            bool defenderIsEnemy,
            bool hasConcededMask,
            const StratCapper & cap,
            TilePoint tile,
            bool isActive,
            int arrT,
            int capPts,
            int minFinish,
            const TerrainDefenseRule & capDef,
            std::uint32_t occAttGen,
            const std::vector<std::uint32_t> & occAttGrid,
            std::uint32_t occDefGen,
            const std::vector<std::uint32_t> & occDefGrid,
            bool includeFactorySpawns = true)
        {
            const double simHp = cap.hp;
            const int simSteps = ceilHpSteps(simHp);
            int simCarried = isActive ? cap.carried : 0;
            if (simSteps <= 0)
                return minFinish;
            if (simCarried >= capPts)
                return isActive ? 0 : arrT;
            // Active friendly cappers drop on F1 (E0 already applied); active enemies drop on E0; arriving cappers drop on arrT.
            simCarried += replyCaptureRate(cap.origRate, std::max(0, cap.origHp - simSteps), false, cap.origHp);
            if (simCarried >= capPts)
                return isActive ? 1 : arrT;

            // Symmetrically align t=2 with F1-before-E1 and E1-before-F2 so live defenders and Turn-0 spawns share one clock.
            const int firstStrikeTurn = isActive ? 2 : (arrT + 1);
            std::vector<CapThreatDef> simDefs;
            const int capKi = (cap.fromLoadedTransport && cap.cargoKi != NO_UNIT) ? cap.cargoKi : cap.ki;
            const bool capCountersMelee = self.unitCanCounterAtDistance(capKi, 1);
            for (const auto & def : defenders)
            {
                if (def.ki == capKi)
                    continue;
                if (hasConcededMask &&
                    postOvermatchSurvivalHp(self, def.ki, defenderIsEnemy, def.hp, def.cost, firstStrikeTurn) <= 0.0)
                    continue;
                const double bD = self.maxWeaponBaseDamage(def.ki, capKi, def.minR);
                if (bD <= 0.0)
                    continue;
                const int rawAt = self.unitAttackRingTurnSteppedTurns(def.ki, def.pos, tile, def.moveBudget, def.minR, def.maxR);
                if (rawAt >= minFinish)
                    continue;
                const int at = std::max(1, rawAt) + ((!defenderIsEnemy || def.firedE0) ? 1 : 0);
                if (at >= minFinish)
                    continue;
                const int defFirstT = std::max(firstStrikeTurn, at);
                const double defHp = hasConcededMask
                    ? postOvermatchSurvivalHp(self, def.ki, defenderIsEnemy, def.hp, def.cost, defFirstT)
                    : def.hp;
                if (defHp <= 0.0)
                    continue;
                TerrainDefenseRule cDef{};
                double cBase = 0.0;
                if (def.maxR == 1 && capCountersMelee)
                {
                    cBase = self.maxWeaponBaseDamage(capKi, def.ki, 1);
                    if (cBase > 0.0)
                        cDef = self.bestMeleeFiringDefense(def.ki, def.pos, tile, def.moveBudget, std::max(1, def.moveBudget));
                }
                simDefs.push_back({def.ki, def.maxR, defHp, bD, at, cDef, cBase,
                    hasConcededMask ? def.ki : NO_UNIT, defenderIsEnemy, def.hp, def.cost});
            }
            if (includeFactorySpawns)
            {
                appendFactorySpawnDefenders(
                    self, defenderIsEnemy, capKi, tile, firstStrikeTurn, minFinish,
                    occAttGen, occAttGrid, occDefGen, occDefGrid, capCountersMelee, simDefs);
            }
            return runCapperDefenseSimLoop(
                self, simDefs, simHp, simCarried, cap.origHp, cap.origRate, capPts, firstStrikeTurn, minFinish, capDef);
        }

        using EnemyRiskTarget = Coordinator::EnemyRiskTarget;

        struct EnemyRiskQuote
        {
            int finishTurn{UNIFIED_UNREACHABLE_COST};
            MilliFunds value{0};
        };

        struct EnemyRiskRouteEnd
        {
            TilePoint tile{INVALID_TILE};
            int finishTurn{0};
        };

        struct EnemyRiskMatchArc
        {
            std::size_t capper{0};
            std::size_t target{0};
            EnemyRiskQuote quote;
        };

        static const std::vector<std::int32_t> * cachedRevTurnSteppedTurns(
            const UnifiedTeamEvaluator & self,
            int gridId, TilePoint targetTile, int move, int minR, int maxR,
            std::vector<std::int32_t> & fallbackStorage)
        {
            const UnifiedTeamEvaluator::StockMemoState::RevTurnSteppedKey key{
                gridId, targetTile.x, targetTile.y, move, minR, maxR};
            if (self.m_isWorkerClone && self.m_masterOwner != nullptr &&
                self.m_masterOwner->m_fast && self.m_masterOwner->m_fast->stockMemo)
            {
                const auto & mMap = self.m_masterOwner->m_fast->stockMemo->revTurnSteppedCache;
                if (const auto it = mMap.find(key); it != mMap.end())
                    return &it->second;
            }
            if (self.m_fast && self.m_fast->stockMemo)
            {
                auto & lMap = self.m_fast->stockMemo->revTurnSteppedCache;
                if (const auto it = lMap.find(key); it != lMap.end())
                    return &it->second;
                const std::array<TilePoint, 1> tArr{targetTile};
                auto [insIt, inserted] = lMap.emplace(
                    key, self.buildReverseTurnSteppedTurns(gridId, tArr, move, minR, maxR));
                (void)inserted;
                return &insIt->second;
            }
            const std::array<TilePoint, 1> tArr{targetTile};
            fallbackStorage = self.buildReverseTurnSteppedTurns(gridId, tArr, move, minR, maxR);
            return &fallbackStorage;
        }

        static void evalLoadedTransportDock(
            const UnifiedTeamEvaluator & self,
            const StratCapper & ec,
            const MobilityCostGrid & trCostGrid,
            const MobilityCostGrid & cargoCostGrid,
            const std::vector<std::uint8_t> * unloadMask,
            const std::vector<std::int32_t> * trField,
            int trMove, int trMinStep, int cargoMinStep, int refreshDelay,
            TilePoint targetTile, TilePoint dock,
            const std::vector<std::uint32_t> & occGrid, std::uint32_t occGen,
            bool occupiedTarget, int baseHorizon,
            const std::vector<std::int32_t> * & cargoRevTurnsPtr,
            std::vector<std::int32_t> & cargoRevTurnsFallback,
            int & bestArr)
        {
            if (!trCostGrid.onGrid(dock.x, dock.y) || !UnifiedTeamEvaluator::tileEnterable(trCostGrid, dock) ||
                !cargoCostGrid.onGrid(dock.x, dock.y) || !UnifiedTeamEvaluator::tileEnterable(cargoCostGrid, dock))
                return;
            const int width = self.m_local.width;
            const std::size_t dockCell = static_cast<std::size_t>(dock.y) * static_cast<std::size_t>(width) +
                static_cast<std::size_t>(dock.x);
            if (unloadMask != nullptr && dockCell < unloadMask->size() && (*unloadMask)[dockCell] == 0)
                return;
            if (trMinStep >= 1)
            {
                const int minTrT = (dock == ec.pos)
                    ? 1
                    : std::max(1, (manhattanDistance(ec.pos, dock) * trMinStep + trMove - 1) / trMove);
                if (minTrT + refreshDelay >= bestArr || minTrT >= baseHorizon)
                    return;
            }
            int rawTrT = UNIFIED_UNREACHABLE_COST;
            if (dock == ec.pos)
            {
                rawTrT = 0;
            }
            else if (trField != nullptr && dockCell < trField->size() &&
                     (*trField)[dockCell] < UNIFIED_UNREACHABLE_COST)
            {
                rawTrT = TeamValueDetail::turnSteppedTurns((*trField)[dockCell], trMove);
            }
            if (rawTrT >= UNIFIED_UNREACHABLE_COST)
                return;
            int unloadTurn = std::max(1, rawTrT);
            if (dock != ec.pos && dockCell < occGrid.size() && occGrid[dockCell] == occGen && unloadTurn <= 1)
                unloadTurn = 2;
            if (unloadTurn + refreshDelay >= bestArr || unloadTurn >= baseHorizon)
                return;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector sv = entryStep(dir);
                const TilePoint land{dock.x + sv.dx, dock.y + sv.dy};
                if (!cargoCostGrid.onGrid(land.x, land.y) || !UnifiedTeamEvaluator::tileEnterable(cargoCostGrid, land))
                    continue;
                const std::size_t landCell = static_cast<std::size_t>(land.y) * static_cast<std::size_t>(width) +
                    static_cast<std::size_t>(land.x);
                const int landTurn = (landCell < occGrid.size() && occGrid[landCell] == occGen && unloadTurn <= 1)
                    ? 2 : unloadTurn;
                if (land == targetTile)
                {
                    bestArr = std::min(bestArr, landTurn + refreshDelay);
                    continue;
                }
                const int readyWalkTurn = landTurn + refreshDelay;
                if (readyWalkTurn >= bestArr || readyWalkTurn >= baseHorizon)
                    continue;
                if (cargoMinStep >= 1)
                {
                    const int minWalkT = (manhattanDistance(land, targetTile) * cargoMinStep + ec.move - 1) / ec.move;
                    if (readyWalkTurn + std::max(0, minWalkT - 1) >= bestArr ||
                        readyWalkTurn + std::max(0, minWalkT - 1) >= baseHorizon)
                    {
                        continue;
                    }
                }
                if (cargoRevTurnsPtr == nullptr)
                {
                    cargoRevTurnsPtr = cachedRevTurnSteppedTurns(
                        self, ec.grid, targetTile, ec.move, 0, 0, cargoRevTurnsFallback);
                }
                if (cargoRevTurnsPtr == nullptr || landCell >= cargoRevTurnsPtr->size() ||
                    (*cargoRevTurnsPtr)[landCell] >= std::numeric_limits<std::int32_t>::max())
                    continue;
                const int walkT = (*cargoRevTurnsPtr)[landCell];
                int arrT = readyWalkTurn + std::max(0, walkT - 1);
                if (occupiedTarget && arrT <= 1)
                    arrT = 2;
                bestArr = std::min(bestArr, arrT);
            }
        }

        static int loadedTransportCaptureArrivalTurn(
            const UnifiedTeamEvaluator & self,
            const StratCapper & ec,
            TilePoint targetTile,
            const std::vector<std::uint32_t> & occGrid,
            std::uint32_t occGen,
            bool occupiedTarget,
            int baseHorizon)
        {
            if (ec.ki < 0 || static_cast<std::size_t>(ec.ki) >= self.m_local.units.size())
                return UNIFIED_UNREACHABLE_COST;
            const auto & trP = self.m_local.units[static_cast<std::size_t>(ec.ki)];
            const int trGrid = UnifiedTeamEvaluator::pawnTravelGrid(trP);
            const int trMove = std::max(1, trP.movement);
            if (trGrid < 0 || static_cast<std::size_t>(trGrid) >= self.m_local.grids.size() ||
                ec.grid < 0 || static_cast<std::size_t>(ec.grid) >= self.m_local.grids.size())
                return UNIFIED_UNREACHABLE_COST;
            const auto & trCostGrid = self.m_local.grids[static_cast<std::size_t>(trGrid)];
            const auto & cargoCostGrid = self.m_local.grids[static_cast<std::size_t>(ec.grid)];
            if (!cargoCostGrid.onGrid(targetTile.x, targetTile.y) || !UnifiedTeamEvaluator::tileEnterable(cargoCostGrid, targetTile))
                return UNIFIED_UNREACHABLE_COST;
            const std::vector<std::int32_t> * trField = self.forwardTurnSteppedField(trGrid, ec.pos, trMove);
            const int trMinStep = self.gridMinStepCost(trGrid);
            const int cargoMinStep = self.gridMinStepCost(ec.grid);
            const int width = self.m_local.width;
            const int height = self.m_local.height;
            const auto uIt = self.m_local.transportUnloadTerrainMask.find(ec.ki);
            const std::vector<std::uint8_t> * unloadMask =
                (uIt != self.m_local.transportUnloadTerrainMask.end()) ? &uIt->second : nullptr;
            const int refreshDelay = self.m_local.transporterRefresh ? 0 : 1;
            const std::vector<std::int32_t> * cargoRevTurnsPtr = nullptr;
            std::vector<std::int32_t> cargoRevTurnsFallback;
            int bestArr = UNIFIED_UNREACHABLE_COST;
            if (unloadMask != nullptr)
            {
                for (int y = 0; y < height; ++y)
                {
                    for (int x = 0; x < width; ++x)
                    {
                        const std::size_t c = static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                            static_cast<std::size_t>(x);
                        if (c < unloadMask->size() && (*unloadMask)[c] != 0)
                        {
                            evalLoadedTransportDock(
                                self, ec, trCostGrid, cargoCostGrid, unloadMask, trField, trMove, trMinStep,
                                cargoMinStep, refreshDelay, targetTile, {x, y}, occGrid, occGen, occupiedTarget,
                                baseHorizon, cargoRevTurnsPtr, cargoRevTurnsFallback, bestArr);
                        }
                    }
                }
            }
            else
            {
                bool anyDirectDock = false;
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector sv = entryStep(dir);
                    const TilePoint dock{targetTile.x + sv.dx, targetTile.y + sv.dy};
                    if (trCostGrid.onGrid(dock.x, dock.y) && UnifiedTeamEvaluator::tileEnterable(trCostGrid, dock))
                    {
                        anyDirectDock = true;
                        evalLoadedTransportDock(
                            self, ec, trCostGrid, cargoCostGrid, nullptr, trField, trMove, trMinStep,
                            cargoMinStep, refreshDelay, targetTile, dock, occGrid, occGen, occupiedTarget,
                            baseHorizon, cargoRevTurnsPtr, cargoRevTurnsFallback, bestArr);
                    }
                }
                if (!anyDirectDock)
                {
                    const int maxCargoCost = ec.move * std::max(1, baseHorizon - 1);
                    for (int y = 0; y < height; ++y)
                    {
                        for (int x = 0; x < width; ++x)
                        {
                            if (cargoMinStep < 1 || manhattanDistance({x, y}, targetTile) * cargoMinStep <= maxCargoCost)
                            {
                                evalLoadedTransportDock(
                                    self, ec, trCostGrid, cargoCostGrid, nullptr, trField, trMove, trMinStep,
                                    cargoMinStep, refreshDelay, targetTile, {x, y}, occGrid, occGen, occupiedTarget,
                                    baseHorizon, cargoRevTurnsPtr, cargoRevTurnsFallback, bestArr);
                            }
                        }
                    }
                }
            }
            return bestArr;
        }

        struct CachedLiveDefReach
        {
            std::size_t defIdx{0};
            int at{UNIFIED_UNREACHABLE_COST};
            bool hasMeleeDef{false};
            TerrainDefenseRule meleeDef{};
        };

        struct CachedSpawnDefList
        {
            int capTmplIdx{NO_UNIT};
            bool capCountersMelee{false};
            int firstStrikeTurn{0};
            std::vector<CapThreatDef> defs;
        };

        struct TargetRiskDefCache
        {
            bool liveReady{false};
            std::vector<CachedLiveDefReach> liveReach;
            std::vector<CachedSpawnDefList> spawnLists;
        };

        struct EnemyRiskFactoryMask
        {
            bool valid{false};
            std::uint64_t attSiteMask{0};
            std::uint64_t defSiteMask{0};
        };

        static EnemyRiskFactoryMask buildEnemyRiskFactoryMask(
            const UnifiedTeamEvaluator & self,
            std::uint32_t occEnemyGen,
            const std::vector<std::uint32_t> & occEnemyGrid,
            std::uint32_t occFriendlyGen,
            const std::vector<std::uint32_t> & occFriendlyGrid)
        {
            if (self.m_productionModel == nullptr || !self.m_productionModel->valid())
                return {};
            const auto & prodIn = self.m_productionModel->input();
            if (prodIn.sites.empty() ||
                prodIn.sites.size() > UnifiedTeamEvaluator::StockMemoState::FACTORY_SITE_MASK_MAX_SITES)
            {
                return {};
            }
            EnemyRiskFactoryMask out{true, 0, 0};
            for (std::size_t si = 0; si < prodIn.sites.size(); ++si)
            {
                const auto & site = prodIn.sites[si];
                if (site.owner != OwnerSign::Ours || site.tile == INVALID_TILE)
                    continue;
                if (site.tile.x < 0 || site.tile.x >= self.m_local.width ||
                    site.tile.y < 0 || site.tile.y >= self.m_local.height)
                {
                    continue;
                }
                const std::size_t sCell =
                    static_cast<std::size_t>(site.tile.y) * static_cast<std::size_t>(self.m_local.width) +
                    static_cast<std::size_t>(site.tile.x);
                const std::uint64_t bit = std::uint64_t{1} << si;
                if (sCell < occEnemyGrid.size() && occEnemyGrid[sCell] == occEnemyGen)
                    out.attSiteMask |= bit;
                if (sCell < occFriendlyGrid.size() && occFriendlyGrid[sCell] == occFriendlyGen)
                    out.defSiteMask |= bit;
            }
            return out;
        }

        static int simulateEnemyRiskCapperFinishTurn(
            const UnifiedTeamEvaluator & self,
            std::span<const StockDefUnitPair> friendlyDefs,
            TargetRiskDefCache & targetCache,
            const EnemyRiskFactoryMask & factoryMask,
            std::vector<CapThreatDef> & simDefs,
            bool hasConcededMask,
            const StratCapper & cap,
            TilePoint tile,
            bool isActive,
            int arrT,
            int capPts,
            int baseHorizon,
            const TerrainDefenseRule & capDef,
            std::uint32_t occEnemyGen,
            const std::vector<std::uint32_t> & occEnemyGrid,
            std::uint32_t occFriendlyGen,
            const std::vector<std::uint32_t> & occFriendlyGrid)
        {
            const double simHp = cap.hp;
            const int simSteps = ceilHpSteps(simHp);
            int simCarried = isActive ? cap.carried : 0;
            if (simSteps <= 0)
                return baseHorizon;
            if (simCarried >= capPts)
                return isActive ? 0 : arrT;
            simCarried += replyCaptureRate(cap.origRate, std::max(0, cap.origHp - simSteps), false, cap.origHp);
            if (simCarried >= capPts)
                return isActive ? 1 : arrT;

            if (!targetCache.liveReady)
            {
                targetCache.liveReach.reserve(friendlyDefs.size());
                for (std::size_t di = 0; di < friendlyDefs.size(); ++di)
                {
                    const auto & def = friendlyDefs[di];
                    const int rawAt = self.unitAttackRingTurnSteppedTurns(
                        def.ki, def.pos, tile, def.moveBudget, def.minR, def.maxR);
                    if (rawAt >= baseHorizon)
                        continue;
                    const int at = std::max(1, rawAt) + 1;
                    if (at >= baseHorizon)
                        continue;
                    targetCache.liveReach.push_back({di, at, false, {}});
                }
                targetCache.liveReady = true;
            }

            const int firstStrikeTurn = isActive ? 2 : (arrT + 1);
            simDefs.clear();
            const int capKi = (cap.fromLoadedTransport && cap.cargoKi != NO_UNIT) ? cap.cargoKi : cap.ki;
            const bool capCountersMelee = self.unitCanCounterAtDistance(capKi, 1);
            for (auto & entry : targetCache.liveReach)
            {
                const auto & def = friendlyDefs[entry.defIdx];
                if (def.ki == capKi)
                    continue;
                const int defFirstT = std::max(firstStrikeTurn, entry.at);
                const double defHp = hasConcededMask
                    ? postOvermatchSurvivalHp(self, def.ki, false, def.hp, def.cost, defFirstT)
                    : def.hp;
                if (defHp <= 0.0)
                    continue;
                const double bD = self.maxWeaponBaseDamage(def.ki, capKi, def.minR);
                if (bD <= 0.0)
                    continue;
                TerrainDefenseRule cDef{};
                double cBase = 0.0;
                if (def.maxR == 1 && capCountersMelee)
                {
                    cBase = self.maxWeaponBaseDamage(capKi, def.ki, 1);
                    if (cBase > 0.0)
                    {
                        if (!entry.hasMeleeDef)
                        {
                            entry.meleeDef = self.bestMeleeFiringDefense(
                                def.ki, def.pos, tile, def.moveBudget, std::max(1, def.moveBudget));
                            entry.hasMeleeDef = true;
                        }
                        cDef = entry.meleeDef;
                    }
                }
                simDefs.push_back({def.ki, def.maxR, defHp, bD, entry.at, cDef, cBase,
                    hasConcededMask ? def.ki : NO_UNIT, false, def.hp, def.cost});
            }

            if (self.m_productionModel != nullptr && self.m_productionModel->valid())
            {
                const int capTmplIdx = cachedProdTemplateIdxForUnit(self, capKi);
                if (capTmplIdx != NO_UNIT)
                {
                    const std::vector<CapThreatDef> * spawnVec = nullptr;
                    auto * localMemo = (self.m_fast && self.m_fast->stockMemo) ? self.m_fast->stockMemo.get() : nullptr;
                    const auto * masterMemo = (self.m_isWorkerClone && self.m_masterOwner != nullptr &&
                                               self.m_masterOwner->m_fast && self.m_masterOwner->m_fast->stockMemo)
                        ? self.m_masterOwner->m_fast->stockMemo.get()
                        : nullptr;
                    if (factoryMask.valid && localMemo != nullptr)
                    {
                        const FactorySpawnCacheKey key{
                            tile, capTmplIdx, firstStrikeTurn, baseHorizon, NO_OWNER,
                            false, capCountersMelee, factoryMask.attSiteMask, factoryMask.defSiteMask};
                        if (const auto it = localMemo->factorySpawnCache.find(key);
                            it != localMemo->factorySpawnCache.end())
                        {
                            spawnVec = &it->second;
                        }
                        else if (masterMemo != nullptr)
                        {
                            if (const auto mit = masterMemo->factorySpawnCache.find(key);
                                mit != masterMemo->factorySpawnCache.end())
                            {
                                spawnVec = &mit->second;
                            }
                        }
                        if (spawnVec == nullptr)
                        {
                            std::vector<CapThreatDef> computed;
                            const FactoryOccView occ{occEnemyGen, occEnemyGrid, {}, occFriendlyGen, occFriendlyGrid, {}};
                            appendFactorySpawnDefendersCore(
                                self, false, capTmplIdx, NO_OWNER, tile, firstStrikeTurn, baseHorizon,
                                occ, capCountersMelee, computed);
                            if (localMemo->factorySpawnCache.size() <
                                UnifiedTeamEvaluator::StockMemoState::MAX_FACTORY_SPAWN_CACHE_ENTRIES)
                            {
                                auto [insIt, _] = localMemo->factorySpawnCache.emplace(key, std::move(computed));
                                spawnVec = &insIt->second;
                            }
                            else
                            {
                                simDefs.insert(simDefs.end(), computed.begin(), computed.end());
                                return runCapperDefenseSimLoop(
                                    self, simDefs, simHp, simCarried, cap.origHp, cap.origRate, capPts,
                                    firstStrikeTurn, baseHorizon, capDef);
                            }
                        }
                    }
                    else
                    {
                        for (const auto & sl : targetCache.spawnLists)
                        {
                            if (sl.capTmplIdx == capTmplIdx && sl.capCountersMelee == capCountersMelee &&
                                sl.firstStrikeTurn == firstStrikeTurn)
                            {
                                spawnVec = &sl.defs;
                                break;
                            }
                        }
                        if (spawnVec == nullptr)
                        {
                            CachedSpawnDefList fresh{capTmplIdx, capCountersMelee, firstStrikeTurn, {}};
                            const FactoryOccView occ{occEnemyGen, occEnemyGrid, {}, occFriendlyGen, occFriendlyGrid, {}};
                            appendFactorySpawnDefendersCore(
                                self, false, capTmplIdx, NO_OWNER, tile, firstStrikeTurn, baseHorizon,
                                occ, capCountersMelee, fresh.defs);
                            targetCache.spawnLists.push_back(std::move(fresh));
                            spawnVec = &targetCache.spawnLists.back().defs;
                        }
                    }
                    if (spawnVec != nullptr && !spawnVec->empty())
                        simDefs.insert(simDefs.end(), spawnVec->begin(), spawnVec->end());
                }
            }
            return runCapperDefenseSimLoop(
                self, simDefs, simHp, simCarried, cap.origHp, cap.origRate, capPts, firstStrikeTurn, baseHorizon, capDef);
        }

        static EnemyRiskQuote quoteEnemyRiskCapture(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            std::span<const StockDefUnitPair> friendlyDefs,
            TargetRiskDefCache & targetCache,
            const EnemyRiskFactoryMask & factoryMask,
            std::vector<CapThreatDef> & simDefs,
            StrategicTravelFields & travelFields,
            std::uint32_t occFriendlyGen,
            std::uint32_t occEnemyGen,
            bool hasConcededMask,
            int capPts,
            int baseHorizon,
            bool includesSilo,
            const StratCapper & ec,
            const EnemyRiskTarget & target,
            const EnemyRiskRouteEnd & routeEnd)
        {
            const std::size_t cell = static_cast<std::size_t>(target.tile.y) * static_cast<std::size_t>(self.m_local.width) +
                static_cast<std::size_t>(target.tile.x);
            const bool occupiedTarget = self.m_occFriendlyGen[cell] == occFriendlyGen;
            const bool chained = routeEnd.tile != INVALID_TILE;
            const int captureTurns = target.isSilo ? 1 : ec.capTurns;
            const bool isActive = !chained && !target.isSilo && !ec.fromLoadedTransport && ec.activeCapTile == target.tile;
            int arrT = 0;
            int finT = UNIFIED_UNREACHABLE_COST;
            if (isActive)
            {
                const int remPts = std::max(0, capPts - ec.carried);
                const int effRate = std::max(1, replyCaptureRate(ec.origRate, std::max(0, ec.origHp - ec.steps), false, ec.origHp));
                finT = (!target.isHq && ec.firedInE0 ? 1 : 0) + roundUpCapTurns(remPts, effRate);
            }
            else if (ec.fromLoadedTransport)
            {
                if (!chained)
                {
                    const int trArr = loadedTransportCaptureArrivalTurn(
                        self, ec, target.tile, self.m_occFriendlyGen, occFriendlyGen, occupiedTarget, baseHorizon);
                    if (trArr < UNIFIED_UNREACHABLE_COST)
                    {
                        arrT = trArr + ec.baseDelay;
                        finT = arrT + captureTurns - 1;
                    }
                }
                else
                {
                    const int mt = self.gridTurnSteppedTurns(ec.grid, routeEnd.tile, target.tile, ec.move, false);
                    if (mt < UNIFIED_UNREACHABLE_COST)
                    {
                        arrT = routeEnd.finishTurn + std::max(1, mt);
                        finT = arrT + captureTurns - 1;
                    }
                }
            }
            else
            {
                const TilePoint from = chained ? routeEnd.tile : ec.pos;
                const int e0FireDelay = (!target.isHq && ec.firedInE0) ? 1 : 0;
                const int readyTurn = chained ? routeEnd.finishTurn : (ec.baseDelay + e0FireDelay);
                const int travelWindow = baseHorizon - readyTurn - captureTurns;
                const int fieldWindow = baseHorizon - readyTurn - (includesSilo ? 1 : ec.capTurns);
                const int travel = strategicTravelTurns(
                    self, travelFields, occFriendlyGen, self.m_occFriendlyGen,
                    ec, from, target.tile, travelWindow, fieldWindow);
                if (self.m_strategicTravelBudgetExhausted)
                    return {};
                if (travel < UNIFIED_UNREACHABLE_COST)
                {
                    arrT = readyTurn + travel;
                    finT = arrT + captureTurns - 1;
                }
            }
            if (finT >= baseHorizon)
                return {};
            // Defenders can only delay simFin >= finT (except active+firedInE0 or carried>=capPts), so prune beaten neutrals early.
            if (target.owner == OwnerSign::Neutral && (!isActive || (!ec.firedInE0 && ec.carried < capPts)) &&
                target.neutralOurBestTurn <= finT)
            {
                return {};
            }
            int simFin = finT;
            if (!target.isSilo)
            {
                const int capKi = (ec.fromLoadedTransport && ec.cargoKi != NO_UNIT) ? ec.cargoKi : ec.ki;
                const TerrainDefenseRule ecDef = fastStockDefenseAt(self, capKi, target.tile);
                simFin = simulateEnemyRiskCapperFinishTurn(
                    self, friendlyDefs, targetCache, factoryMask, simDefs, hasConcededMask, ec, target.tile, isActive, arrT,
                    capPts, baseHorizon, ecDef, occEnemyGen, self.m_occEnemyGen,
                    occFriendlyGen, self.m_occFriendlyGen);
            }
            if (simFin >= baseHorizon)
                return {};
            if (target.owner == OwnerSign::Neutral && target.neutralOurBestTurn <= simFin)
                return {};
            MilliFunds value = 0;
            if (target.epIndex != NO_UNIT)
            {
                const std::vector<std::pair<TilePoint, int>> emptySilos;
                checkedAdd(value, strategicPropNetAtTurn(
                    self, self.m_static->evalStrategicProps[static_cast<std::size_t>(target.epIndex)],
                    true, simFin, baseHorizon, emptySilos, self.m_static->siloLaunchValueEnemy, &state));
            }
            if (target.plainOneTurn > 0)
            {
                checkedAdd(value, scalePaybackToRelevanceHorizon(
                    target.plainOneTurn * static_cast<MilliFunds>(baseHorizon - simFin), baseHorizon));
            }
            return value > 0 ? EnemyRiskQuote{simFin, value} : EnemyRiskQuote{};
        }

        static EnemyRiskQuote conserveEnemyNeutralOverlap(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            std::span<const StockDefUnitPair> friendlyDefs,
            TargetRiskDefCache & targetCache,
            const EnemyRiskFactoryMask & factoryMask,
            std::vector<CapThreatDef> & simDefs,
            StrategicTravelFields & travelFields,
            std::uint32_t occFriendlyGen,
            std::uint32_t occEnemyGen,
            bool hasConcededMask,
            int capPts,
            int baseHorizon,
            bool includesSilo,
            const StratCapper & ec,
            const UnifiedTeamEvaluator::EnemyNeutralCommitment & cn,
            const EnemyRiskTarget & tgt,
            const EnemyRiskQuote & directQuote)
        {
            if (tgt.isHq || tgt.owner != OwnerSign::Ours || tgt.epIndex != NO_UNIT ||
                cn.forgoneValue <= 0 || ec.fromLoadedTransport)
            {
                return directQuote;
            }
            // Conserve one enemy capper across neutral PropertyStockField and owned-city risk (direct-or-chained marginal).
            MilliFunds salvageVal = 0;
            if (cn.firstTile != INVALID_TILE && cn.firstOneTurnSwing > 0 && ec.grid >= 0)
            {
                const int mtBack = self.gridTurnSteppedTurns(ec.grid, tgt.tile, cn.firstTile, ec.move, false);
                if (mtBack < UNIFIED_UNREACHABLE_COST)
                {
                    const int salvageFin = directQuote.finishTurn + std::max(1, mtBack) + ec.capTurns - 1;
                    if (salvageFin < baseHorizon)
                    {
                        const MilliFunds rawSalvage = scalePaybackToRelevanceHorizon(
                            cn.firstOneTurnSwing * static_cast<MilliFunds>(baseHorizon - salvageFin), baseHorizon);
                        salvageVal = std::min(cn.forgoneValue, rawSalvage);
                    }
                }
            }
            const MilliFunds marginalA = std::max<MilliFunds>(0, directQuote.value + salvageVal - cn.forgoneValue);
            EnemyRiskQuote afterNeutral{};
            if (cn.endTile != INVALID_TILE && cn.finishTurn > 0 && cn.finishTurn < baseHorizon)
            {
                afterNeutral = quoteEnemyRiskCapture(
                    self, state, friendlyDefs, targetCache, factoryMask, simDefs,
                    travelFields, occFriendlyGen, occEnemyGen, hasConcededMask,
                    capPts, baseHorizon, includesSilo, ec, tgt, EnemyRiskRouteEnd{cn.endTile, cn.finishTurn});
                if (self.m_strategicTravelBudgetExhausted)
                    return {};
            }
            if (afterNeutral.value > marginalA ||
                (afterNeutral.value == marginalA && afterNeutral.value > 0 && afterNeutral.finishTurn < directQuote.finishTurn))
            {
                return afterNeutral;
            }
            return marginalA > 0 ? EnemyRiskQuote{directQuote.finishTurn, marginalA} : EnemyRiskQuote{};
        }

        static MilliFunds solveConservedEnemyStrategicRisk(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            std::span<const StockDefUnitPair> friendlyDefs,
            std::span<const StratCapper> enemyCappers,
            std::span<const UnifiedTeamEvaluator::EnemyNeutralCommitment> capperNeutral,
            StrategicTravelFields & travelFields,
            std::uint32_t occFriendlyGen,
            std::uint32_t occEnemyGen,
            bool hasConcededMask,
            int capPts,
            int baseHorizon,
            std::span<const EnemyRiskTarget> targets)
        {
            const bool includesSilo = std::ranges::any_of(targets, [](const EnemyRiskTarget & t) { return t.isSilo; });
            const EnemyRiskFactoryMask factoryMask = buildEnemyRiskFactoryMask(
                self, occEnemyGen, self.m_occEnemyGen, occFriendlyGen, self.m_occFriendlyGen);
            std::vector<TargetRiskDefCache> targetCaches(targets.size());
            std::vector<CapThreatDef> simDefsScratch;
            simDefsScratch.reserve(friendlyDefs.size() + ADJACENT_DIRECTION_COUNT);
            MilliFunds maxHqRisk = 0;
            std::vector<EnemyRiskMatchArc> arcs;
            for (std::size_t ti = 0; ti < targets.size(); ++ti)
            {
                const auto & tgt = targets[ti];
                for (std::size_t ei = 0; ei < enemyCappers.size(); ++ei)
                {
                    EnemyRiskQuote quote = quoteEnemyRiskCapture(
                        self, state, friendlyDefs, targetCaches[ti], factoryMask, simDefsScratch,
                        travelFields, occFriendlyGen, occEnemyGen, hasConcededMask,
                        capPts, baseHorizon, includesSilo, enemyCappers[ei], tgt, {});
                    if (self.m_strategicTravelBudgetExhausted)
                        return 0;
                    if (quote.value <= 0)
                        continue;
                    if (!tgt.isHq && ei < capperNeutral.size() && capperNeutral[ei].forgoneValue > 0)
                    {
                        quote = conserveEnemyNeutralOverlap(
                            self, state, friendlyDefs, targetCaches[ti], factoryMask, simDefsScratch,
                            travelFields, occFriendlyGen, occEnemyGen, hasConcededMask,
                            capPts, baseHorizon, includesSilo, enemyCappers[ei], capperNeutral[ei], tgt, quote);
                        if (self.m_strategicTravelBudgetExhausted)
                            return 0;
                        if (quote.value <= 0)
                            continue;
                    }
                    if (tgt.isHq)
                        maxHqRisk = std::max(maxHqRisk, quote.value);
                    else
                        arcs.push_back({ei, ti, quote});
                }
            }
            if (arcs.empty())
                return maxHqRisk;
            std::stable_sort(arcs.begin(), arcs.end(), [](const EnemyRiskMatchArc & a, const EnemyRiskMatchArc & b) {
                if (a.quote.value != b.quote.value)
                    return a.quote.value > b.quote.value;
                if (a.quote.finishTurn != b.quote.finishTurn)
                    return a.quote.finishTurn < b.quote.finishTurn;
                return std::tuple{a.target, a.capper} < std::tuple{b.target, b.capper};
            });
            // Conserve each enemy capper along one sequential route (1:1 mirror of computeStrategicCaptureBonus).
            std::vector<EnemyRiskRouteEnd> routeEnds(enemyCappers.size());
            std::vector<std::uint8_t> propMatched(targets.size(), 0);
            MilliFunds nonHqRisk = 0;
            for (const auto & arc : arcs)
            {
                if (propMatched[arc.target] != 0)
                    continue;
                const auto & tgt = targets[arc.target];
                auto & routeEnd = routeEnds[arc.capper];
                const EnemyRiskQuote quote = routeEnd.tile == INVALID_TILE
                    ? arc.quote
                    : quoteEnemyRiskCapture(
                          self, state, friendlyDefs, targetCaches[arc.target], factoryMask, simDefsScratch,
                          travelFields, occFriendlyGen, occEnemyGen, hasConcededMask,
                          capPts, baseHorizon, includesSilo, enemyCappers[arc.capper], tgt, routeEnd);
                if (self.m_strategicTravelBudgetExhausted)
                    return 0;
                if (quote.value <= 0)
                    continue;
                propMatched[arc.target] = 1;
                routeEnd = {tgt.tile, quote.finishTurn};
                checkedAdd(nonHqRisk, quote.value);
            }
            return std::max(maxHqRisk, nonHqRisk);
        }

        static bool unitCanDamageCapperAtRange(
            const UnifiedTeamEvaluator & self, int defKi, int capKi, int minR, int maxR)
        {
            for (int r = minR; r <= maxR; ++r)
            {
                if (self.maxWeaponBaseDamage(defKi, capKi, r) > 0.0)
                    return true;
            }
            return false;
        }

        static int unitTurnsToStrikeTile(
            const UnifiedTeamEvaluator & self, int defKi, TilePoint from, TilePoint target,
            int movement, int minR, int maxR)
        {
            if (self.unitCanMoveAndFire(defKi))
                return self.unitAttackRingTurnSteppedTurns(defKi, from, target, std::max(0, movement), minR, maxR);
            const int dist = std::abs(from.x - target.x) + std::abs(from.y - target.y);
            if (dist >= minR && dist <= maxR)
                return 1;
            if (movement <= 0)
                return UNIFIED_UNREACHABLE_COST;
            const int moveToRing = self.unitAttackRingTurnSteppedTurns(defKi, from, target, movement, minR, maxR);
            if (moveToRing >= UNIFIED_UNREACHABLE_COST)
                return UNIFIED_UNREACHABLE_COST;
            return moveToRing == 0 ? 1 : (moveToRing + 1);
        }

        static bool hasFactoryHqDefense(
            const UnifiedTeamEvaluator & self, bool defenderIsEnemy, int capKi, TilePoint hqTile,
            bool isActive, int responseTurns, int blockTurns,
            std::uint32_t occAttGen, const std::vector<std::uint32_t> & occAttGrid,
            std::uint32_t occDefGen, const std::vector<std::uint32_t> & occDefGrid)
        {
            if (responseTurns <= 0)
                return false;
            if (self.m_productionModel == nullptr || !self.m_productionModel->valid())
            {
                for (const auto & prop : self.m_properties)
                {
                    if (!prop.canProduce)
                        continue;
                    const Relation rel = self.m_knowledge.relation(prop.ownerId);
                    const bool isDefSite = defenderIsEnemy
                        ? (rel == Relation::Enemy)
                        : (rel == Relation::Own || rel == Relation::Allied);
                    if (isDefSite)
                        return true;
                }
                return false;
            }
            const auto & prodIn = self.m_productionModel->input();
            if (prodIn.sites.empty() || prodIn.templates.empty())
                return false;
            int capTmplIdx = NO_UNIT;
            if (capKi >= 0 && static_cast<std::size_t>(capKi) < self.m_knowledge.units().size())
            {
                const QString & capUnitId = self.m_knowledge.units()[static_cast<std::size_t>(capKi)].unitId;
                if (!capUnitId.isEmpty())
                {
                    for (std::size_t ti = 0; ti < prodIn.templates.size(); ++ti)
                    {
                        if (prodIn.templates[ti].unitId.compare(capUnitId, Qt::CaseInsensitive) == 0)
                        {
                            capTmplIdx = static_cast<int>(ti);
                            break;
                        }
                    }
                }
            }
            const OwnerSign defOwner = defenderIsEnemy ? OwnerSign::Enemy : OwnerSign::Ours;
            const int turnShift = defenderIsEnemy ? 1 : 0;
            for (const auto & site : prodIn.sites)
            {
                if (site.owner != defOwner || site.tile == INVALID_TILE)
                    continue;
                int minSpawnTurn = 0;
                if (site.tile.x >= 0 && site.tile.x < self.m_local.width &&
                    site.tile.y >= 0 && site.tile.y < self.m_local.height)
                {
                    const std::size_t sCell =
                        static_cast<std::size_t>(site.tile.y) * static_cast<std::size_t>(self.m_local.width) +
                        static_cast<std::size_t>(site.tile.x);
                    // Only treat an attacker parked on a defender factory as blocking when responseTurns < 2.
                    if (responseTurns < 2 && sCell < occAttGrid.size() && occAttGrid[sCell] == occAttGen)
                        continue;
                    if (!defenderIsEnemy && sCell < occDefGrid.size() && occDefGrid[sCell] == occDefGen)
                        minSpawnTurn = 1;
                }
                MilliFunds openFunds = 0;
                MilliFunds perTurnInc = 0;
                if (defenderIsEnemy)
                {
                    if (site.ownerDawnFinance.has_value())
                    {
                        openFunds = std::max<MilliFunds>(0, site.ownerDawnFinance->openingFunds);
                        perTurnInc = std::max<MilliFunds>(0, site.ownerDawnFinance->income);
                    }
                    else
                    {
                        openFunds = std::max<MilliFunds>({0, site.ownerAvailableFunds, site.ownerLiquidFunds});
                        perTurnInc = std::max<MilliFunds>(0, site.ownerIncome);
                    }
                }
                else
                {
                    openFunds = std::max<MilliFunds>({0, prodIn.currentFunds, site.ownerAvailableFunds, site.ownerLiquidFunds});
                    perTurnInc = std::max<MilliFunds>({0, prodIn.nextTurnIncome, site.ownerIncome});
                }
                if (openFunds <= 0 && perTurnInc <= 0)
                    continue;
                for (std::size_t bi = 0; bi < site.buildableTemplateIndices.size(); ++bi)
                {
                    const int ti = site.buildableTemplateIndices[bi];
                    if (ti < 0 || static_cast<std::size_t>(ti) >= prodIn.templates.size())
                        continue;
                    const auto & tmpl = prodIn.templates[static_cast<std::size_t>(ti)];
                    const MilliFunds cost = (bi < site.buildableTemplateCosts.size() && site.buildableTemplateCosts[bi] > 0)
                        ? site.buildableTemplateCosts[bi] : tmpl.cost;
                    if (cost <= 0)
                        continue;
                    int sTurn = minSpawnTurn;
                    if (openFunds < cost)
                    {
                        if (perTurnInc <= 0)
                            continue;
                        const MilliFunds turnsNeeded = (cost - openFunds + perTurnInc - 1) / perTurnInc;
                        if (turnsNeeded > responseTurns)
                            continue;
                        sTurn = std::max(minSpawnTurn, static_cast<int>(turnsNeeded));
                    }
                    if (sTurn + turnShift >= responseTurns)
                        continue;
                    if (capTmplIdx == NO_UNIT && tmpl.hasWeapons)
                        return true;
                    const int localGrid = self.mapProdGridToLocalGrid(tmpl.gridId);
                    if (localGrid < 0 || static_cast<std::size_t>(localGrid) >= self.m_local.grids.size())
                        continue;
                    if (!isActive && blockTurns > 0)
                    {
                        const int walkT = self.gridTurnSteppedTurns(
                            localGrid, site.tile, hqTile, std::max(1, tmpl.movementPoints), false);
                        if (walkT < UNIFIED_UNREACHABLE_COST && sTurn + turnShift + walkT <= blockTurns)
                            return true;
                    }
                    if (tmpl.hasWeapons && capTmplIdx != NO_UNIT &&
                        static_cast<std::size_t>(capTmplIdx) < tmpl.baseDamageVsTemplate.size() &&
                        tmpl.baseDamageVsTemplate[static_cast<std::size_t>(capTmplIdx)] > 0.0)
                    {
                        const int minR = std::max(1, tmpl.minRange);
                        const int maxR = std::max(minR, tmpl.maxRange);
                        int strikeDelay = UNIFIED_UNREACHABLE_COST;
                        if (tmpl.canMoveAndFire)
                        {
                            const int rawMove = self.gridAttackRingTurnSteppedTurns(
                                localGrid, site.tile, hqTile, std::max(0, tmpl.movementPoints), minR, maxR);
                            if (rawMove < UNIFIED_UNREACHABLE_COST)
                                strikeDelay = std::max(1, rawMove);
                        }
                        else
                        {
                            const int manDist = std::abs(site.tile.x - hqTile.x) + std::abs(site.tile.y - hqTile.y);
                            if (manDist >= minR && manDist <= maxR)
                            {
                                strikeDelay = 1;
                            }
                            else if (tmpl.movementPoints > 0)
                            {
                                const int moveToRing = self.gridAttackRingTurnSteppedTurns(
                                    localGrid, site.tile, hqTile, tmpl.movementPoints, minR, maxR);
                                if (moveToRing < UNIFIED_UNREACHABLE_COST)
                                    strikeDelay = moveToRing == 0 ? 1 : (moveToRing + 1);
                            }
                        }
                        if (strikeDelay < UNIFIED_UNREACHABLE_COST && sTurn + turnShift + strikeDelay <= responseTurns)
                            return true;
                    }
                }
            }
            return false;
        }

        static void markManhattanRing(
            std::vector<std::uint8_t> & mask, int w, int h, TilePoint center, int minR, int maxR)
        {
            const int yMin = std::max(0, center.y - maxR);
            const int yMax = std::min(h - 1, center.y + maxR);
            for (int y = yMin; y <= yMax; ++y)
            {
                const int dy = std::abs(y - center.y);
                const int remX = maxR - dy;
                const int xMin = std::max(0, center.x - remX);
                const int xMax = std::min(w - 1, center.x + remX);
                const std::size_t row = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
                for (int x = xMin; x <= xMax; ++x)
                {
                    const int d = dy + std::abs(x - center.x);
                    if (d >= minR && d <= maxR)
                        mask[row + static_cast<std::size_t>(x)] = 1;
                }
            }
        }

        static bool hasSafeMateCorridor(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            const StratCapper & cap,
            TilePoint hqTile,
            int travel,
            int arrT,
            int blockTurns,
            std::span<const TilePoint> defTiles,
            std::span<const std::size_t> liveDefUnits)
        {
            if (cap.grid < 0 || static_cast<std::size_t>(cap.grid) >= self.m_local.grids.size())
                return false;
            const int w = self.m_local.width;
            const int h = self.m_local.height;
            const std::int64_t fieldCost = static_cast<std::int64_t>(w) * static_cast<std::int64_t>(h);
            const bool ignoresCol = self.m_local.units[static_cast<std::size_t>(cap.ki)].ignoresCollision;
            if (travel <= 1)
            {
                if (ignoresCol || defTiles.empty())
                    return true;
                if (self.m_work < fieldCost)
                {
                    self.m_strategicTravelBudgetExhausted = true;
                    return false;
                }
                self.m_work -= fieldCost;
                ActivationField oneTurnReach;
                const std::vector<TilePoint> goals{hqTile};
                oneTurnReach.build(
                    self.m_local.grids[static_cast<std::size_t>(cap.grid)].withBlockedTiles(
                        std::vector<TilePoint>(defTiles.begin(), defTiles.end())),
                    cap.pos, cap.move, 1, goals);
                const int act = oneTurnReach.activations(hqTile.x, hqTile.y);
                return act > 0 && act <= travel;
            }
            if (liveDefUnits.empty())
                return true;
            std::vector<TilePoint> allTiles;
            allTiles.reserve(static_cast<std::size_t>(w) * static_cast<std::size_t>(h));
            for (int y = 0; y < h; ++y)
            {
                for (int x = 0; x < w; ++x)
                    allTiles.push_back({x, y});
            }
            std::vector<std::uint8_t> dangerMask(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
            if (!ignoresCol)
            {
                for (const TilePoint dt : defTiles)
                {
                    if (dt.x >= 0 && dt.x < w && dt.y >= 0 && dt.y < h)
                        dangerMask[static_cast<std::size_t>(dt.y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(dt.x)] = 1;
                }
            }
            ActivationField defReach;
            for (const std::size_t u : liveDefUnits)
            {
                const auto & up = self.m_local.units[u];
                const TilePoint uPos = state.posAfterReply[u];
                const bool canStrike = arrT > 0 && self.unitHasNativeWeapon(static_cast<int>(u));
                int minR = 1;
                int maxR = 1;
                bool damagesCap = false;
                if (canStrike)
                {
                    const auto rng = self.unitAttackRange(static_cast<int>(u));
                    minR = rng.first;
                    maxR = rng.second;
                    // Corridor protects the moving carrier hull when loaded, or the capper itself on foot.
                    damagesCap = unitCanDamageCapperAtRange(self, static_cast<int>(u), cap.ki, minR, maxR);
                }
                int strikeMoveTurns = -1;
                if (damagesCap)
                    strikeMoveTurns = self.unitCanMoveAndFire(static_cast<int>(u)) ? arrT : std::max(0, arrT - 1);
                const int needBlockTurns = (!ignoresCol && blockTurns > 0) ? blockTurns : 0;
                const int maxFieldTurns = std::max(needBlockTurns, strikeMoveTurns);
                if (maxFieldTurns > 0 && up.movement > 0 &&
                    up.grid >= 0 && static_cast<std::size_t>(up.grid) < self.m_local.grids.size())
                {
                    if (self.m_work < fieldCost)
                    {
                        self.m_strategicTravelBudgetExhausted = true;
                        return false;
                    }
                    self.m_work -= fieldCost;
                    defReach.build(self.m_local.grids[static_cast<std::size_t>(up.grid)], uPos, up.movement, maxFieldTurns, allTiles);
                    for (int y = 0; y < h; ++y)
                    {
                        const std::size_t row = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
                        for (int x = 0; x < w; ++x)
                        {
                            const int a = defReach.activations(x, y);
                            if (a < 0)
                                continue;
                            if (needBlockTurns > 0 && a <= needBlockTurns)
                                dangerMask[row + static_cast<std::size_t>(x)] = 1;
                            if (damagesCap && a <= strikeMoveTurns)
                                markManhattanRing(dangerMask, w, h, {x, y}, minR, maxR);
                        }
                    }
                }
                else if (damagesCap && strikeMoveTurns == 0)
                {
                    markManhattanRing(dangerMask, w, h, uPos, minR, maxR);
                }
            }
            if (cap.pos.x >= 0 && cap.pos.x < w && cap.pos.y >= 0 && cap.pos.y < h)
                dangerMask[static_cast<std::size_t>(cap.pos.y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(cap.pos.x)] = 0;
            if (hqTile.x >= 0 && hqTile.x < w && hqTile.y >= 0 && hqTile.y < h)
                dangerMask[static_cast<std::size_t>(hqTile.y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(hqTile.x)] = 0;
            std::vector<TilePoint> dangerTiles;
            for (int y = 0; y < h; ++y)
            {
                const std::size_t row = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
                for (int x = 0; x < w; ++x)
                {
                    if (dangerMask[row + static_cast<std::size_t>(x)] != 0)
                        dangerTiles.push_back({x, y});
                }
            }
            if (dangerTiles.empty())
                return true;
            if (self.m_work < fieldCost)
            {
                self.m_strategicTravelBudgetExhausted = true;
                return false;
            }
            self.m_work -= fieldCost;
            ActivationField corridorReach;
            if (cap.fromLoadedTransport)
            {
                const auto & trP = self.m_local.units[static_cast<std::size_t>(cap.ki)];
                const int trGrid = UnifiedTeamEvaluator::pawnTravelGrid(trP);
                const int trMove = std::max(1, trP.movement);
                if (trGrid < 0 || static_cast<std::size_t>(trGrid) >= self.m_local.grids.size())
                    return false;
                const auto & trCostGrid = self.m_local.grids[static_cast<std::size_t>(trGrid)];
                const MobilityCostGrid * cargoCostGrid = (cap.grid >= 0 && static_cast<std::size_t>(cap.grid) < self.m_local.grids.size())
                    ? &self.m_local.grids[static_cast<std::size_t>(cap.grid)] : nullptr;
                const auto uIt = self.m_local.transportUnloadTerrainMask.find(cap.ki);
                const std::vector<std::uint8_t> * unloadMask =
                    (uIt != self.m_local.transportUnloadTerrainMask.end()) ? &uIt->second : nullptr;
                const int refreshDelay = self.m_local.transporterRefresh ? 0 : 1;
                const int maxSailActs = std::max(1, travel);
                std::vector<TilePoint> safeDocks;
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector sv = entryStep(dir);
                    const TilePoint dock{hqTile.x + sv.dx, hqTile.y + sv.dy};
                    if (!trCostGrid.onGrid(dock.x, dock.y) || !UnifiedTeamEvaluator::tileEnterable(trCostGrid, dock))
                        continue;
                    if (cargoCostGrid != nullptr &&
                        (!cargoCostGrid->onGrid(dock.x, dock.y) || !UnifiedTeamEvaluator::tileEnterable(*cargoCostGrid, dock)))
                        continue;
                    const std::size_t dCell = static_cast<std::size_t>(dock.y) * static_cast<std::size_t>(w) +
                        static_cast<std::size_t>(dock.x);
                    if (unloadMask != nullptr && (dCell >= unloadMask->size() || (*unloadMask)[dCell] == 0))
                        continue;
                    if (dangerMask[dCell] == 0)
                        safeDocks.push_back(dock);
                }
                if (safeDocks.empty())
                    return false;
                corridorReach.build(trCostGrid.withBlockedTiles(dangerTiles), cap.pos, trMove, maxSailActs, safeDocks);
                for (const TilePoint dock : safeDocks)
                {
                    const int act = corridorReach.activations(dock.x, dock.y);
                    if (act >= 0 && std::max(1, act) + refreshDelay <= maxSailActs)
                        return true;
                }
                return false;
            }
            const std::vector<TilePoint> goals{hqTile};
            corridorReach.build(
                self.m_local.grids[static_cast<std::size_t>(cap.grid)].withBlockedTiles(dangerTiles),
                cap.pos, cap.move, travel, goals);
            const int act = corridorReach.activations(hqTile.x, hqTile.y);
            return act > 0 && act <= travel;
        }

        static bool defenderTransportCanInterceptHq(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            std::size_t trKi,
            TilePoint trPos,
            TilePoint hqTile,
            int threatCapperKi,
            int responseTurns,
            int blockTurns,
            bool isActive,
            bool defenderIsEnemy)
        {
            const auto & up = self.m_local.units[trKi];
            const int trGrid = UnifiedTeamEvaluator::pawnTravelGrid(up);
            const int trMove = std::max(1, up.movement);
            if (trGrid < 0 || static_cast<std::size_t>(trGrid) >= self.m_local.grids.size() || responseTurns <= 0)
                return false;
            const auto & trCostGrid = self.m_local.grids[static_cast<std::size_t>(trGrid)];
            const auto uIt = self.m_local.transportUnloadTerrainMask.find(static_cast<int>(trKi));
            const std::vector<std::uint8_t> * unloadMask =
                (uIt != self.m_local.transportUnloadTerrainMask.end()) ? &uIt->second : nullptr;
            const auto lIt = self.m_local.transportLoadTerrainMask.find(static_cast<int>(trKi));
            const std::vector<std::uint8_t> * loadMask =
                (lIt != self.m_local.transportLoadTerrainMask.end()) ? &lIt->second : nullptr;
            const int unloadDelay = self.m_local.transporterRefresh ? 0 : 1;
            const std::vector<std::int32_t> * trFieldFromPos = self.forwardTurnSteppedField(trGrid, trPos, trMove);
            const int trMinStep = self.gridMinStepCost(trGrid);

            struct CargoCand
            {
                int cKi{NO_UNIT};
                bool loaded{false};
                TilePoint pPos{INVALID_TILE};
            };
            std::vector<CargoCand> candidateCargos;
            for (const int cKi : up.loadedCargoKis)
            {
                if (cKi >= 0 && static_cast<std::size_t>(cKi) < self.m_local.units.size())
                    candidateCargos.push_back({cKi, true, trPos});
            }
            if (candidateCargos.empty() && responseTurns >= 2)
            {
                for (const int pKi : up.compatiblePassengerKis)
                {
                    if (pKi < 0 || static_cast<std::size_t>(pKi) >= self.m_local.units.size())
                        continue;
                    const auto & pp = self.m_local.units[static_cast<std::size_t>(pKi)];
                    if (!pp.present || pp.enemy != defenderIsEnemy || state.aliveAfterReply[static_cast<std::size_t>(pKi)] == 0)
                        continue;
                    if (!pp.enemy && state.isLoadBundled[static_cast<std::size_t>(pKi)] != 0)
                        continue;
                    const TilePoint pPos = state.posAfterReply[static_cast<std::size_t>(pKi)];
                    if (pPos == INVALID_TILE)
                        continue;
                    candidateCargos.push_back({pKi, false, pPos});
                }
            }
            if (candidateCargos.empty())
                return false;

            const int width = self.m_local.width;
            const int height = self.m_local.height;
            std::vector<std::int32_t> revBlockFallback;
            std::vector<std::int32_t> revStrikeFallback;
            std::vector<std::int32_t> revTrFallback;
            for (const CargoCand & cand : candidateCargos)
            {
                const auto & cp = self.m_local.units[static_cast<std::size_t>(cand.cKi)];
                const int cGrid = UnifiedTeamEvaluator::pawnTravelGrid(cp);
                if (cGrid < 0 || static_cast<std::size_t>(cGrid) >= self.m_local.grids.size())
                    continue;
                const auto & cg = self.m_local.grids[static_cast<std::size_t>(cGrid)];
                const int cMove = std::max(0, cp.movement);
                const bool canBlock = !isActive && blockTurns > 0;
                bool canDamage = false;
                int minR = 1;
                int maxR = 1;
                bool moveFire = true;
                if (self.unitHasNativeWeapon(cand.cKi))
                {
                    const auto rng = self.unitAttackRange(cand.cKi);
                    minR = std::max(1, rng.first);
                    maxR = std::max(minR, rng.second);
                    canDamage = unitCanDamageCapperAtRange(self, cand.cKi, threatCapperKi, minR, maxR);
                    moveFire = self.unitCanMoveAndFire(cand.cKi);
                }
                if (!canBlock && !canDamage)
                    continue;
                const int cMinStep = self.gridMinStepCost(cGrid);
                if (trMinStep >= 1 && cMinStep >= 1)
                {
                    const int maxRangeReach = canDamage ? maxR : 0;
                    const int maxCargoSpan = (cMove * std::max(0, responseTurns - unloadDelay)) / cMinStep + maxRangeReach;
                    const int maxTrSpan = (trMove * responseTurns) / trMinStep;
                    if (cand.loaded && manhattanDistance(trPos, hqTile) > maxTrSpan + maxCargoSpan + 1)
                        continue;
                }
                const std::vector<std::int32_t> * revBlockTurns = (canBlock && cMove > 0)
                    ? cachedRevTurnSteppedTurns(self, cGrid, hqTile, cMove, 0, 0, revBlockFallback)
                    : nullptr;
                const std::vector<std::int32_t> * revStrikeTurns = canDamage
                    ? cachedRevTurnSteppedTurns(self, cGrid, hqTile, std::max(1, cMove), minR, maxR, revStrikeFallback)
                    : nullptr;

                std::vector<std::pair<TilePoint, int>> emptyGoodDocks;
                int maxNeededUnloadT = 0;
                for (int y = 0; y < height; ++y)
                {
                    for (int x = 0; x < width; ++x)
                    {
                        const TilePoint dTile{x, y};
                        if (!trCostGrid.onGrid(x, y) || !UnifiedTeamEvaluator::tileEnterable(trCostGrid, dTile) ||
                            !cg.onGrid(x, y) || !UnifiedTeamEvaluator::tileEnterable(cg, dTile))
                            continue;
                        const std::size_t dCell = static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                            static_cast<std::size_t>(x);
                        if (unloadMask != nullptr && (dCell >= unloadMask->size() || (*unloadMask)[dCell] == 0))
                            continue;
                        int sailTLoaded = UNIFIED_UNREACHABLE_COST;
                        if (cand.loaded)
                        {
                            if (dTile == trPos)
                                sailTLoaded = 1;
                            else if (trFieldFromPos != nullptr && dCell < trFieldFromPos->size() &&
                                     (*trFieldFromPos)[dCell] < UNIFIED_UNREACHABLE_COST)
                                sailTLoaded = std::max(1, TeamValueDetail::turnSteppedTurns((*trFieldFromPos)[dCell], trMove));
                            if (sailTLoaded > responseTurns)
                                continue;
                        }
                        int dockMaxUnloadT = 0;
                        for (const EntryDirection dir : ENTRY_DIRECTIONS)
                        {
                            const StepVector sv = entryStep(dir);
                            const TilePoint uTile{x + sv.dx, y + sv.dy};
                            if (!cg.onGrid(uTile.x, uTile.y) || !UnifiedTeamEvaluator::tileEnterable(cg, uTile))
                                continue;
                            const std::size_t uCell = static_cast<std::size_t>(uTile.y) * static_cast<std::size_t>(width) +
                                static_cast<std::size_t>(uTile.x);
                            if (canBlock)
                            {
                                if (uTile == hqTile)
                                {
                                    // Direct unload onto HQ blocks on the unload turn itself.
                                    dockMaxUnloadT = std::max(dockMaxUnloadT, blockTurns);
                                }
                                else if (revBlockTurns != nullptr && uCell < revBlockTurns->size() &&
                                         (*revBlockTurns)[uCell] < std::numeric_limits<std::int32_t>::max())
                                {
                                    const int need = blockTurns - unloadDelay - std::max(0, (*revBlockTurns)[uCell] - 1);
                                    dockMaxUnloadT = std::max(dockMaxUnloadT, need);
                                }
                            }
                            if (canDamage && revStrikeTurns != nullptr && uCell < revStrikeTurns->size() &&
                                (*revStrikeTurns)[uCell] < std::numeric_limits<std::int32_t>::max())
                            {
                                const int rt = (*revStrikeTurns)[uCell];
                                const int extra = moveFire ? std::max(0, rt - 1) : rt;
                                dockMaxUnloadT = std::max(dockMaxUnloadT, responseTurns - unloadDelay - extra);
                            }
                        }
                        if (dockMaxUnloadT < 1)
                            continue;
                        if (cand.loaded)
                        {
                            if (sailTLoaded <= dockMaxUnloadT)
                                return true;
                        }
                        else
                        {
                            emptyGoodDocks.emplace_back(dTile, dockMaxUnloadT);
                            maxNeededUnloadT = std::max(maxNeededUnloadT, dockMaxUnloadT);
                        }
                    }
                }
                if (cand.loaded || emptyGoodDocks.empty() || maxNeededUnloadT < 1)
                    continue;
                const std::vector<std::int32_t> * pField = self.forwardTurnSteppedField(cGrid, cand.pPos, std::max(1, cMove));
                std::vector<std::pair<TilePoint, int>> validEmbarks;
                for (int ey = 0; ey < height; ++ey)
                {
                    for (int ex = 0; ex < width; ++ex)
                    {
                        const TilePoint eTile{ex, ey};
                        if (!trCostGrid.onGrid(ex, ey) || !UnifiedTeamEvaluator::tileEnterable(trCostGrid, eTile))
                            continue;
                        const std::size_t eCell = static_cast<std::size_t>(ey) * static_cast<std::size_t>(width) +
                            static_cast<std::size_t>(ex);
                        if (loadMask != nullptr && (eCell >= loadMask->size() || (*loadMask)[eCell] == 0))
                            continue;
                        int trToEmbT = UNIFIED_UNREACHABLE_COST;
                        if (eTile == trPos)
                            trToEmbT = 0;
                        else if (trFieldFromPos != nullptr && eCell < trFieldFromPos->size() &&
                                 (*trFieldFromPos)[eCell] < UNIFIED_UNREACHABLE_COST)
                            trToEmbT = TeamValueDetail::turnSteppedTurns((*trFieldFromPos)[eCell], trMove);
                        if (trToEmbT >= UNIFIED_UNREACHABLE_COST)
                            continue;
                        int pToEmbT = UNIFIED_UNREACHABLE_COST;
                        if (eTile == cand.pPos)
                            pToEmbT = 0;
                        else if (cMove > 0 && pField != nullptr && eCell < pField->size() &&
                                 (*pField)[eCell] < UNIFIED_UNREACHABLE_COST)
                            pToEmbT = TeamValueDetail::turnSteppedTurns((*pField)[eCell], cMove);
                        if (pToEmbT >= UNIFIED_UNREACHABLE_COST)
                            continue;
                        const int tLoad = (eTile == trPos && trPos == cand.pPos)
                            ? 1
                            : std::max(1, TeamValueDetail::transportSailStartTurn(trToEmbT, std::max(1, pToEmbT)));
                        if (tLoad <= maxNeededUnloadT)
                            validEmbarks.emplace_back(eTile, tLoad);
                    }
                }
                if (validEmbarks.empty())
                    continue;
                for (const auto & [dTile, dockMaxUnloadT] : emptyGoodDocks)
                {
                    bool anyInBound = false;
                    for (const auto & [eTile, tLoad] : validEmbarks)
                    {
                        if (tLoad > dockMaxUnloadT)
                            continue;
                        if (eTile == dTile)
                            return true;
                        if (trMinStep < 1)
                        {
                            anyInBound = true;
                            break;
                        }
                        const int minSailT = (manhattanDistance(eTile, dTile) * trMinStep + trMove - 1) / trMove;
                        if (tLoad + std::max(0, minSailT - 1) <= dockMaxUnloadT)
                        {
                            anyInBound = true;
                            break;
                        }
                    }
                    if (!anyInBound)
                        continue;
                    const std::vector<std::int32_t> * revTrTurns =
                        cachedRevTurnSteppedTurns(self, trGrid, dTile, trMove, 0, 0, revTrFallback);
                    if (revTrTurns == nullptr)
                        continue;
                    for (const auto & [eTile, tLoad] : validEmbarks)
                    {
                        if (tLoad > dockMaxUnloadT)
                            continue;
                        const std::size_t eCell = static_cast<std::size_t>(eTile.y) * static_cast<std::size_t>(width) +
                            static_cast<std::size_t>(eTile.x);
                        if (eCell < revTrTurns->size() && (*revTrTurns)[eCell] < std::numeric_limits<std::int32_t>::max())
                        {
                            if (tLoad + std::max(0, (*revTrTurns)[eCell] - 1) <= dockMaxUnloadT)
                                return true;
                        }
                    }
                }
            }
            return false;
        }

        static bool sameTeamAsTransportOwner(
            qint32 transportOwnerId,
            bool forEnemy,
            qint32 unitOwnerId,
            bool unitEnemy)
        {
            if (!forEnemy)
                return !unitEnemy;
            if (transportOwnerId != NO_OWNER && unitOwnerId != NO_OWNER)
                return unitOwnerId == transportOwnerId;
            return unitEnemy;
        }

        static MilliFunds computeNoContextPlainPropertyValue(
            const UnifiedTeamEvaluator & self,
            const ReplyPassEvaluation & eval,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            int baseHorizon,
            std::span<const std::pair<int, std::pair<TilePoint, int>>> stratCapperEnds,
            std::span<const TilePoint> finishedNowTiles,
            std::vector<std::pair<TilePoint, std::int32_t>> & matchedTurnsOut)
        {
            if (!self.m_static || self.m_properties.empty() || baseHorizon <= 1 ||
                self.m_local.width <= 0 || self.m_local.height <= 0)
            {
                return 0;
            }
            struct PlainProp
            {
                TilePoint tile{INVALID_TILE};
                OwnerSign owner{OwnerSign::Neutral};
                MilliFunds ourOneTurn{0};
                MilliFunds enemyNeutralOneTurn{0};
            };
            std::vector<PlainProp> plainProps;
            for (const auto & prop : self.m_properties)
            {
                if (!prop.capturable || !prop.visible)
                    continue;
                const TilePoint tile{prop.x, prop.y};
                if (tile.x < 0 || tile.x >= self.m_local.width || tile.y < 0 || tile.y >= self.m_local.height)
                    continue;
                const OwnerSign owner = prop.ownerId < 0
                    ? OwnerSign::Neutral
                    : (prop.ownerId == self.m_knowledge.observerId() ? OwnerSign::Ours : OwnerSign::Enemy);
                if (owner == OwnerSign::Ours)
                    continue;
                if (std::ranges::find(finishedNowTiles, tile) != finishedNowTiles.end())
                    continue;
                const bool inStrat = std::ranges::any_of(
                    self.m_static->evalStrategicProps, [tile](const UnifiedTeamEvaluator::EvalStrategicProperty & ep) {
                        return ep.tile == tile;
                    });
                if (inStrat)
                    continue;
                const MilliFunds ourSwing = self.propertyIncomeOneTurnSwingAt(tile);
                const MilliFunds eNeutralSwing = owner == OwnerSign::Neutral
                    ? std::max<MilliFunds>(0, -incomeSwing(captureIncome(prop), 1, OwnerSign::Neutral, OwnerSign::Enemy))
                    : 0;
                if (ourSwing <= 0 && eNeutralSwing <= 0)
                    continue;
                plainProps.push_back({tile, owner, ourSwing, eNeutralSwing});
            }
            if (plainProps.empty())
                return 0;

            const int capPts = self.m_stockField.capturePointsToCapture() > 0
                ? self.m_stockField.capturePointsToCapture() : DEFAULT_CAP_PTS;
            const auto enemyDefs = buildSideDefenders(self, state, true);
            const auto friendlyDefs = buildSideDefenders(self, state, false);
            const std::uint32_t occEnemyGen = storeStrategicOccupancy(self, enemyDefs, true);
            const std::uint32_t occFriendlyGen = storeStrategicOccupancy(self, friendlyDefs, false);
            const bool hasEnemyConcededMask = self.m_fast &&
                self.m_fast->overmatch.enemyConcededMask.size() == self.m_unitCount;
            const bool hasFriendlyConcededMask = self.m_fast &&
                self.m_fast->overmatch.friendlyConcededMask.size() == self.m_unitCount;

            struct ChainCapper
            {
                StratCapper sc;
                TilePoint curTile{INVALID_TILE};
                int readyTurn{0};
                bool usedStrat{false};
            };
            std::vector<ChainCapper> ourCappers;
            std::vector<ChainCapper> enemyCappers;
            for (std::size_t ki = 0; ki < self.m_local.units.size(); ++ki)
            {
                const auto & up = self.m_local.units[ki];
                if (!up.present || !up.capper || state.aliveAfterReply[ki] == 0 ||
                    state.isLoadBundled[ki] != 0 || state.posAfterReply[ki] == INVALID_TILE || up.movement <= 0)
                    continue;
                const auto & known = self.m_knowledge.units()[ki];
                const int steps = std::max(1, ceilHpSteps(state.hpAfterReply[ki]));
                const int origHp = known.hpRounded > 0 ? known.hpRounded : UNIT_HP_STEPS;
                const int origRate = known.captureRate > 0 ? known.captureRate : origHp;
                const int effRate = std::max(1, replyCaptureRate(origRate, std::max(0, origHp - steps), false, origHp));
                int baseDelay = 0;
                TilePoint activeTile = INVALID_TILE;
                int carried = known.capturePoints;
                if (!up.enemy)
                {
                    const int slot = state.actorSlotForKi[ki];
                    if (slot != NO_UNIT)
                    {
                        const auto & actor = eval.actors[static_cast<std::size_t>(slot)];
                        const auto & member = self.m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                        const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                        if (cand.capture.has_value())
                        {
                            if (cand.capture->turnsUntilOwned <= 0)
                            {
                                carried = 0;
                            }
                            else
                            {
                                baseDelay = 1;
                                activeTile = cand.destination;
                                carried = (cand.origin == cand.destination ? known.capturePoints : 0) + known.captureRate;
                            }
                        }
                    }
                    else if (known.capturePoints > 0)
                    {
                        activeTile = state.posAfterReply[ki];
                    }
                    if (activeTile == INVALID_TILE && ki < state.usedInF1.size() && state.usedInF1[ki] != 0)
                        baseDelay = std::max(baseDelay, 1);
                    ChainCapper cc;
                    cc.sc = {
                        static_cast<int>(ki), NO_STOCK_ROW, state.posAfterReply[ki], activeTile, up.movement,
                        UnifiedTeamEvaluator::pawnTravelGrid(up), state.hpAfterReply[ki], steps, origRate, origHp,
                        carried, roundUpCapTurns(capPts, effRate), baseDelay, UNIFIED_UNREACHABLE_COST, false};
                    cc.curTile = state.posAfterReply[ki];
                    cc.readyTurn = baseDelay;
                    for (const auto & [sKi, endPair] : stratCapperEnds)
                    {
                        if (sKi == static_cast<int>(ki))
                        {
                            cc.curTile = endPair.first;
                            cc.readyTurn = endPair.second;
                            cc.usedStrat = true;
                            break;
                        }
                    }
                    ourCappers.push_back(cc);
                }
                else
                {
                    const bool firedInE0 = state.firedInE0[ki] != 0 && state.isDeterredShooter[ki] == 0;
                    if (known.capturePoints > 0)
                        activeTile = state.posAfterReply[ki];
                    if (firedInE0)
                        baseDelay = 1;
                    ChainCapper cc;
                    cc.sc = {
                        static_cast<int>(ki), NO_STOCK_ROW, state.posAfterReply[ki], activeTile, up.movement,
                        UnifiedTeamEvaluator::pawnTravelGrid(up), state.hpAfterReply[ki], steps, origRate, origHp,
                        carried, roundUpCapTurns(capPts, effRate), baseDelay, UNIFIED_UNREACHABLE_COST, false, firedInE0};
                    cc.curTile = state.posAfterReply[ki];
                    cc.readyTurn = baseDelay;
                    enemyCappers.push_back(cc);
                }
            }
            if (ourCappers.empty() && enemyCappers.empty())
                return 0;

            const auto quoteStep = [&](const ChainCapper & cc, const PlainProp & pp, bool forEnemy) -> int {
                const bool isActive = !cc.usedStrat && cc.curTile == pp.tile && cc.sc.activeCapTile == pp.tile;
                int arrT = 0;
                int finT = UNIFIED_UNREACHABLE_COST;
                if (isActive)
                {
                    const int remPts = std::max(0, capPts - cc.sc.carried);
                    const int rate = std::max(
                        1, replyCaptureRate(cc.sc.origRate, std::max(0, cc.sc.origHp - cc.sc.steps), false, cc.sc.origHp));
                    finT = (forEnemy && cc.sc.firedInE0 ? 1 : 0) + roundUpCapTurns(remPts, rate);
                }
                else
                {
                    const int walk = self.gridTurnSteppedTurns(cc.sc.grid, cc.curTile, pp.tile, cc.sc.move, false);
                    if (walk >= UNIFIED_UNREACHABLE_COST)
                        return UNIFIED_UNREACHABLE_COST;
                    arrT = cc.readyTurn + std::max(1, walk);
                    finT = arrT + cc.sc.capTurns - 1;
                }
                if (finT >= baseHorizon)
                    return UNIFIED_UNREACHABLE_COST;
                const TerrainDefenseRule def = self.m_local.defense ? self.m_local.defense(cc.sc.ki, pp.tile) : TerrainDefenseRule{};
                const int simFin = simulateCapperFinishTurn(
                    self, forEnemy ? friendlyDefs : enemyDefs, !forEnemy,
                    forEnemy ? hasFriendlyConcededMask : hasEnemyConcededMask,
                    cc.sc, pp.tile, isActive, arrT, capPts, baseHorizon, def,
                    forEnemy ? occEnemyGen : occFriendlyGen,
                    forEnemy ? self.m_occEnemyGen : self.m_occFriendlyGen,
                    forEnemy ? occFriendlyGen : occEnemyGen,
                    forEnemy ? self.m_occFriendlyGen : self.m_occEnemyGen);
                return simFin < baseHorizon ? simFin : UNIFIED_UNREACHABLE_COST;
            };

            std::vector<int> enemyNeutralFinish(plainProps.size(), baseHorizon);
            if (!enemyCappers.empty())
            {
                std::vector<std::uint8_t> claimedE(plainProps.size(), 0);
                while (true)
                {
                    std::size_t bestC = enemyCappers.size();
                    std::size_t bestP = plainProps.size();
                    int bestFin = baseHorizon;
                    MilliFunds bestVal = 0;
                    for (std::size_t pi = 0; pi < plainProps.size(); ++pi)
                    {
                        if (claimedE[pi] != 0 || plainProps[pi].owner != OwnerSign::Neutral ||
                            plainProps[pi].enemyNeutralOneTurn <= 0)
                            continue;
                        for (std::size_t ci = 0; ci < enemyCappers.size(); ++ci)
                        {
                            const int fin = quoteStep(enemyCappers[ci], plainProps[pi], true);
                            if (fin >= baseHorizon)
                                continue;
                            const MilliFunds val = scalePaybackToRelevanceHorizon(
                                plainProps[pi].enemyNeutralOneTurn * static_cast<MilliFunds>(baseHorizon - fin), baseHorizon);
                            if (val > bestVal || (val == bestVal && (fin < bestFin || (fin == bestFin && std::tuple{pi, ci} < std::tuple{bestP, bestC}))))
                            {
                                bestVal = val;
                                bestFin = fin;
                                bestP = pi;
                                bestC = ci;
                            }
                        }
                    }
                    if (bestP >= plainProps.size())
                        break;
                    claimedE[bestP] = 1;
                    enemyNeutralFinish[bestP] = bestFin;
                    enemyCappers[bestC].curTile = plainProps[bestP].tile;
                    enemyCappers[bestC].readyTurn = bestFin;
                    enemyCappers[bestC].usedStrat = true;
                }
            }

            MilliFunds totalNet = 0;
            std::vector<int> ourFinish(plainProps.size(), baseHorizon);
            if (!ourCappers.empty())
            {
                std::vector<std::uint8_t> claimedO(plainProps.size(), 0);
                while (true)
                {
                    std::size_t bestC = ourCappers.size();
                    std::size_t bestP = plainProps.size();
                    int bestFin = baseHorizon;
                    MilliFunds bestVal = 0;
                    for (std::size_t pi = 0; pi < plainProps.size(); ++pi)
                    {
                        if (claimedO[pi] != 0 || plainProps[pi].ourOneTurn <= 0)
                            continue;
                        for (std::size_t ci = 0; ci < ourCappers.size(); ++ci)
                        {
                            const int fin = quoteStep(ourCappers[ci], plainProps[pi], false);
                            if (fin >= baseHorizon)
                                continue;
                            if (plainProps[pi].owner == OwnerSign::Neutral && enemyNeutralFinish[pi] <= fin)
                                continue;
                            const MilliFunds val = scalePaybackToRelevanceHorizon(
                                plainProps[pi].ourOneTurn * static_cast<MilliFunds>(baseHorizon - fin), baseHorizon);
                            if (val > bestVal || (val == bestVal && (fin < bestFin || (fin == bestFin && std::tuple{pi, ci} < std::tuple{bestP, bestC}))))
                            {
                                bestVal = val;
                                bestFin = fin;
                                bestP = pi;
                                bestC = ci;
                            }
                        }
                    }
                    if (bestP >= plainProps.size())
                        break;
                    claimedO[bestP] = 1;
                    ourFinish[bestP] = bestFin;
                    checkedAdd(totalNet, bestVal);
                    matchedTurnsOut.emplace_back(plainProps[bestP].tile, static_cast<std::int32_t>(bestFin));
                    ourCappers[bestC].curTile = plainProps[bestP].tile;
                    ourCappers[bestC].readyTurn = bestFin;
                    ourCappers[bestC].usedStrat = true;
                }
            }
            for (std::size_t pi = 0; pi < plainProps.size(); ++pi)
            {
                if (plainProps[pi].owner == OwnerSign::Neutral &&
                    enemyNeutralFinish[pi] < baseHorizon && enemyNeutralFinish[pi] < ourFinish[pi])
                {
                    const MilliFunds eVal = scalePaybackToRelevanceHorizon(
                        plainProps[pi].enemyNeutralOneTurn * static_cast<MilliFunds>(baseHorizon - enemyNeutralFinish[pi]),
                        baseHorizon);
                    checkedAdd(totalNet, -eVal);
                }
            }
            return totalNet;
        }

        static void appendFriendlyLoadedTransportNeutralTurns(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            int baseHorizon,
            std::vector<std::pair<TilePoint, std::int32_t>> & matchedStratTurns)
        {
            if (!self.m_static || self.m_static->evalStrategicProps.empty())
                return;
            bool anyLoadedFriendlyTr = false;
            for (std::size_t ki = 0; ki < self.m_local.units.size(); ++ki)
            {
                const auto & tp = self.m_local.units[ki];
                if (tp.present && !tp.enemy && tp.transportCapacity && !tp.loadedCargoKis.empty() &&
                    state.aliveAfterReply[ki] != 0 && state.isLoadBundled[ki] == 0 &&
                    state.posAfterReply[ki] != INVALID_TILE)
                {
                    anyLoadedFriendlyTr = true;
                    break;
                }
            }
            if (!anyLoadedFriendlyTr)
                return;
            const int capPts = self.m_stockField.capturePointsToCapture() > 0
                ? self.m_stockField.capturePointsToCapture() : DEFAULT_CAP_PTS;
            const std::uint32_t occEnemyGen = self.nextOccEnemyGen();
            for (std::size_t u = 0; u < self.m_local.units.size(); ++u)
            {
                const auto & up = self.m_local.units[u];
                if (!up.present || !up.enemy || state.aliveAfterReply[u] == 0)
                    continue;
                const TilePoint p = state.posAfterReply[u];
                if (p.x >= 0 && p.x < self.m_local.width && p.y >= 0 && p.y < self.m_local.height)
                    self.m_occEnemyGen[static_cast<std::size_t>(p.y) * static_cast<std::size_t>(self.m_local.width) +
                                       static_cast<std::size_t>(p.x)] = occEnemyGen;
            }
            for (std::size_t ki = 0; ki < self.m_local.units.size(); ++ki)
            {
                const auto & tp = self.m_local.units[ki];
                if (!tp.present || tp.enemy || !tp.transportCapacity || tp.loadedCargoKis.empty() ||
                    state.aliveAfterReply[ki] == 0 || state.isLoadBundled[ki] != 0 ||
                    state.posAfterReply[ki] == INVALID_TILE)
                    continue;
                for (const int cKi : tp.loadedCargoKis)
                {
                    if (cKi < 0 || static_cast<std::size_t>(cKi) >= self.m_local.units.size() ||
                        static_cast<std::size_t>(cKi) >= self.m_knowledge.units().size())
                        continue;
                    const auto & cp = self.m_local.units[static_cast<std::size_t>(cKi)];
                    if (!cp.capper)
                        continue;
                    const auto & knownC = self.m_knowledge.units()[static_cast<std::size_t>(cKi)];
                    const double cHp = cp.realHp >= 0.0 ? cp.realHp : UNIFIED_HP_STEPS_DOUBLE;
                    const int cSteps = std::max(1, ceilHpSteps(cHp));
                    const int origHp = knownC.hpRounded > 0 ? knownC.hpRounded : UNIT_HP_STEPS;
                    const int origRate = knownC.captureRate > 0 ? knownC.captureRate : origHp;
                    const int cRate = std::max(1, replyCaptureRate(origRate, std::max(0, origHp - cSteps), false, origHp));
                    const int capTurns = roundUpCapTurns(capPts, cRate);
                    StratCapper sc{
                        static_cast<int>(ki), NO_STOCK_ROW, state.posAfterReply[ki], INVALID_TILE,
                        std::max(1, cp.movement), UnifiedTeamEvaluator::pawnTravelGrid(cp), cHp,
                        cSteps, origRate, origHp, 0, capTurns, 0, UNIFIED_UNREACHABLE_COST, true, false, cKi};
                    for (const auto & ep : self.m_static->evalStrategicProps)
                    {
                        if (ep.owner != OwnerSign::Neutral)
                            continue;
                        const std::size_t cell = static_cast<std::size_t>(ep.tile.y) * static_cast<std::size_t>(self.m_local.width) +
                            static_cast<std::size_t>(ep.tile.x);
                        const bool occupied = cell < self.m_occEnemyGen.size() && self.m_occEnemyGen[cell] == occEnemyGen;
                        const int trArr = loadedTransportCaptureArrivalTurn(
                            self, sc, ep.tile, self.m_occEnemyGen, occEnemyGen, occupied, baseHorizon);
                        if (trArr >= UNIFIED_UNREACHABLE_COST)
                            continue;
                        const int finT = trArr + (ep.isSilo ? 0 : (capTurns - 1));
                        if (finT >= baseHorizon)
                            continue;
                        bool updated = false;
                        for (auto & [mtTile, mtTurn] : matchedStratTurns)
                        {
                            if (mtTile == ep.tile)
                            {
                                mtTurn = std::min<std::int32_t>(mtTurn, static_cast<std::int32_t>(finT));
                                updated = true;
                                break;
                            }
                        }
                        if (!updated)
                            matchedStratTurns.emplace_back(ep.tile, static_cast<std::int32_t>(finT));
                    }
                }
            }
        }

        static int proveSideUnstoppableHqMateTurn(
            const UnifiedTeamEvaluator & self,
            const ReplyPassEvaluation & eval,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            std::span<const TilePoint> targetHqs,
            bool attackerIsEnemy,
            int capPts,
            int baseHorizon)
        {
            if (targetHqs.empty())
                return baseHorizon;
            const bool fogBlocksMultiTurn = !attackerIsEnemy &&
                (self.m_local.fogOfWarActive || !self.m_local.rememberedStealthEnemies.empty());
            const bool defenderIsEnemy = !attackerIsEnemy;
            const std::vector<StockDefUnitPair> defenders = buildSideDefenders(self, state, defenderIsEnemy);
            const std::uint32_t occDefGen = defenderIsEnemy ? self.nextOccEnemyGen() : self.nextOccFriendlyGen();
            const std::uint32_t occAttGen = defenderIsEnemy ? self.nextOccFriendlyGen() : self.nextOccEnemyGen();
            auto & defGenGrid = defenderIsEnemy ? self.m_occEnemyGen : self.m_occFriendlyGen;
            auto & attGenGrid = defenderIsEnemy ? self.m_occFriendlyGen : self.m_occEnemyGen;
            std::vector<TilePoint> defTiles;
            std::vector<std::size_t> liveDefUnits;
            for (std::size_t u = 0; u < self.m_local.units.size(); ++u)
            {
                const auto & up = self.m_local.units[u];
                if (!up.present || state.aliveAfterReply[u] == 0)
                    continue;
                if (!up.enemy && state.isLoadBundled[u] != 0)
                    continue;
                const TilePoint p = state.posAfterReply[u];
                if (state.hpAfterReply[u] <= 0.0 || p == INVALID_TILE ||
                    p.x < 0 || p.x >= self.m_local.width || p.y < 0 || p.y >= self.m_local.height)
                {
                    continue;
                }
                const std::size_t cell = static_cast<std::size_t>(p.y) * static_cast<std::size_t>(self.m_local.width) +
                    static_cast<std::size_t>(p.x);
                if (up.enemy == defenderIsEnemy)
                {
                    defGenGrid[cell] = occDefGen;
                    defTiles.push_back(p);
                    liveDefUnits.push_back(u);
                }
                else
                {
                    attGenGrid[cell] = occAttGen;
                }
            }

            std::vector<StratCapper> cappers;
            for (std::size_t ki = 0; ki < self.m_local.units.size(); ++ki)
            {
                const auto & cp = self.m_local.units[ki];
                if (!cp.present || cp.enemy != attackerIsEnemy || state.aliveAfterReply[ki] == 0)
                    continue;
                if (!cp.enemy && state.isLoadBundled[ki] != 0)
                    continue;
                const TilePoint pos = state.posAfterReply[ki];
                const double hp = state.hpAfterReply[ki];
                if (hp <= 0.0 || pos == INVALID_TILE)
                    continue;
                if (!cp.capper)
                {
                    if (cp.transportCapacity && !cp.loadedCargoKis.empty())
                    {
                        for (const int cKi : cp.loadedCargoKis)
                        {
                            if (cKi < 0 || static_cast<std::size_t>(cKi) >= self.m_local.units.size() ||
                                static_cast<std::size_t>(cKi) >= self.m_knowledge.units().size())
                                continue;
                            const auto & cargoP = self.m_local.units[static_cast<std::size_t>(cKi)];
                            if (!cargoP.capper)
                                continue;
                            const auto & knownC = self.m_knowledge.units()[static_cast<std::size_t>(cKi)];
                            const double cHp = cargoP.realHp >= 0.0 ? cargoP.realHp : UNIFIED_HP_STEPS_DOUBLE;
                            const int cSteps = std::max(1, ceilHpSteps(cHp));
                            const int origHp = knownC.hpRounded > 0 ? knownC.hpRounded : UNIT_HP_STEPS;
                            const int origRate = knownC.captureRate > 0 ? knownC.captureRate : origHp;
                            const int effRate = std::max(1, replyCaptureRate(origRate, std::max(0, origHp - cSteps), false, origHp));
                            const bool trFiredE0 = attackerIsEnemy && state.firedInE0[ki] != 0 &&
                                state.isDeterredShooter[ki] == 0;
                            cappers.push_back({
                                static_cast<int>(ki), NO_STOCK_ROW, pos, INVALID_TILE, std::max(1, cargoP.movement),
                                UnifiedTeamEvaluator::pawnTravelGrid(cargoP), cHp, cSteps, origRate, origHp, 0,
                                roundUpCapTurns(capPts, effRate), 0, UNIFIED_UNREACHABLE_COST, true, trFiredE0, cKi});
                        }
                    }
                    continue;
                }
                if (cp.movement <= 0)
                    continue;
                const auto & known = self.m_knowledge.units()[ki];
                const int steps = std::max(1, ceilHpSteps(hp));
                const int origHp = known.hpRounded > 0 ? known.hpRounded : UNIT_HP_STEPS;
                const int origRate = known.captureRate > 0 ? known.captureRate : origHp;
                const int effRate = std::max(1, replyCaptureRate(origRate, std::max(0, origHp - steps), false, origHp));
                TilePoint activeTile = INVALID_TILE;
                int carried = known.capturePoints;
                bool firedE0 = false;
                if (!attackerIsEnemy)
                {
                    const int slot = state.actorSlotForKi[ki];
                    if (slot != NO_UNIT)
                    {
                        const auto & actor = eval.actors[static_cast<std::size_t>(slot)];
                        const auto & member = self.m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                        const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                        if (cand.capture.has_value())
                        {
                            if (cand.capture->turnsUntilOwned <= 0)
                            {
                                if (std::ranges::find(targetHqs, cand.destination) != targetHqs.end())
                                    return 0;
                                carried = 0;
                            }
                            else
                            {
                                activeTile = cand.destination;
                                carried = (cand.origin == cand.destination ? known.capturePoints : 0) + known.captureRate;
                            }
                        }
                    }
                    else if (known.capturePoints > 0 && pos == cp.tile)
                    {
                        activeTile = pos;
                    }
                    else
                    {
                        carried = 0;
                    }
                }
                else
                {
                    firedE0 = state.firedInE0[ki] != 0 && state.isDeterredShooter[ki] == 0;
                    if (known.capturePoints > 0 && pos == cp.tile)
                        activeTile = pos;
                    else
                        carried = 0;
                }
                cappers.push_back({
                    static_cast<int>(ki), NO_STOCK_ROW, pos, activeTile, cp.movement,
                    UnifiedTeamEvaluator::pawnTravelGrid(cp), hp, steps, origRate, origHp, carried,
                    roundUpCapTurns(capPts, effRate), 0, UNIFIED_UNREACHABLE_COST, false, firedE0, NO_UNIT});
            }
            if (cappers.empty() || fogBlocksMultiTurn)
                return baseHorizon;

            int bestMate = baseHorizon;
            for (const TilePoint hqTile : targetHqs)
            {
                if (hqTile.x < 0 || hqTile.x >= self.m_local.width || hqTile.y < 0 || hqTile.y >= self.m_local.height)
                    continue;
                const std::size_t hqCell =
                    static_cast<std::size_t>(hqTile.y) * static_cast<std::size_t>(self.m_local.width) +
                    static_cast<std::size_t>(hqTile.x);
                if (defGenGrid[hqCell] == occDefGen)
                    continue;
                for (const auto & cap : cappers)
                {
                    const bool isActive = (cap.activeCapTile == hqTile);
                    int arrT = 0;
                    int travel = 0;
                    int rawFinish = baseHorizon;
                    int responseTurns = baseHorizon;
                    int blockTurns = 0;
                    if (isActive)
                    {
                        const int effRate = std::max(1, replyCaptureRate(
                            cap.origRate, std::max(0, cap.origHp - cap.steps), false, cap.origHp));
                        if (!attackerIsEnemy)
                        {
                            rawFinish = roundUpCapTurns(std::max(0, capPts - cap.carried), effRate);
                            responseTurns = rawFinish;
                        }
                        else if (cap.firedInE0)
                        {
                            rawFinish = roundUpCapTurns(std::max(0, capPts - cap.carried), effRate);
                            responseTurns = rawFinish;
                        }
                        else if (cap.carried + effRate >= capPts)
                        {
                            rawFinish = 0;
                            responseTurns = 0;
                        }
                        else
                        {
                            rawFinish = roundUpCapTurns(capPts - (cap.carried + effRate), effRate);
                            responseTurns = rawFinish;
                        }
                    }
                    else if (cap.fromLoadedTransport)
                    {
                        const int trArr = loadedTransportCaptureArrivalTurn(
                            self, cap, hqTile, defGenGrid, occDefGen, false, baseHorizon);
                        if (trArr >= UNIFIED_UNREACHABLE_COST)
                            continue;
                        if (!attackerIsEnemy)
                        {
                            arrT = trArr;
                        }
                        else
                        {
                            const int e0Delay = cap.firedInE0 ? 1 : 0;
                            arrT = std::max(0, trArr - 1 + e0Delay);
                        }
                        travel = trArr;
                        rawFinish = arrT + cap.capTurns - 1;
                        responseTurns = rawFinish;
                        blockTurns = arrT;
                    }
                    else
                    {
                        travel = self.unitTurnSteppedTurns(cap.ki, cap.pos, hqTile, cap.move, false);
                        if (travel >= UNIFIED_UNREACHABLE_COST)
                            continue;
                        if (!attackerIsEnemy)
                        {
                            arrT = std::max(1, travel);
                            rawFinish = arrT + cap.capTurns - 1;
                            responseTurns = rawFinish;
                            blockTurns = arrT;
                        }
                        else
                        {
                            const int e0Delay = cap.firedInE0 ? 1 : 0;
                            const int eArr = std::max(1, travel) - 1 + e0Delay;
                            arrT = eArr;
                            rawFinish = eArr + cap.capTurns - 1;
                            responseTurns = rawFinish;
                            blockTurns = eArr;
                        }
                    }
                    if (rawFinish >= bestMate)
                        continue;

                    const int capActorKi = (cap.fromLoadedTransport && cap.cargoKi != NO_UNIT) ? cap.cargoKi : cap.ki;
                    bool intercepted = false;
                    for (const std::size_t u : liveDefUnits)
                    {
                        const auto & up = self.m_local.units[u];
                        const TilePoint uPos = state.posAfterReply[u];
                        if (!isActive && blockTurns > 0 && up.movement > 0)
                        {
                            const int walkBlk = self.unitTurnSteppedTurns(
                                static_cast<int>(u), uPos, hqTile, up.movement, false);
                            if (walkBlk <= blockTurns)
                            {
                                intercepted = true;
                                break;
                            }
                        }
                        if (up.transportCapacity && responseTurns > 0 &&
                            defenderTransportCanInterceptHq(
                                self, state, u, uPos, hqTile, capActorKi, responseTurns, blockTurns, isActive, defenderIsEnemy))
                        {
                            intercepted = true;
                            break;
                        }
                        if (self.unitHasNativeWeapon(static_cast<int>(u)))
                        {
                            const auto [minR, maxR] = self.unitAttackRange(static_cast<int>(u));
                            if (unitCanDamageCapperAtRange(self, static_cast<int>(u), capActorKi, minR, maxR))
                            {
                                const int strikeHq = unitTurnsToStrikeTile(
                                    self, static_cast<int>(u), uPos, hqTile, up.movement, minR, maxR);
                                if (strikeHq <= responseTurns)
                                {
                                    intercepted = true;
                                    break;
                                }
                                if (!isActive && responseTurns >= 1 && !cap.fromLoadedTransport)
                                {
                                    const int strikeNow = unitTurnsToStrikeTile(
                                        self, static_cast<int>(u), uPos, cap.pos, up.movement, minR, maxR);
                                    if (strikeNow <= 1)
                                    {
                                        intercepted = true;
                                        break;
                                    }
                                }
                            }
                            if (!isActive && responseTurns >= 1 && cap.fromLoadedTransport &&
                                unitCanDamageCapperAtRange(self, static_cast<int>(u), cap.ki, minR, maxR))
                            {
                                const int strikeHullNow = unitTurnsToStrikeTile(
                                    self, static_cast<int>(u), uPos, cap.pos, up.movement, minR, maxR);
                                if (strikeHullNow <= 1)
                                {
                                    intercepted = true;
                                    break;
                                }
                            }
                        }
                    }
                    if (intercepted)
                        continue;

                    if (responseTurns > 0 &&
                        hasFactoryHqDefense(self, defenderIsEnemy, capActorKi, hqTile, isActive, responseTurns, blockTurns,
                                            occAttGen, attGenGrid, occDefGen, defGenGrid))
                    {
                        continue;
                    }

                    if (!isActive && arrT > 0 && !hasSafeMateCorridor(
                            self, state, cap, hqTile, travel, arrT, blockTurns, defTiles, liveDefUnits))
                    {
                        if (self.m_strategicTravelBudgetExhausted)
                            return baseHorizon;
                        continue;
                    }

                    const TerrainDefenseRule capDef = self.m_local.defense ? self.m_local.defense(capActorKi, hqTile) : TerrainDefenseRule{};
                    const int simFin = simulateCapperFinishTurn(
                        self, defenders, defenderIsEnemy, false, cap, hqTile, isActive, std::max(1, arrT),
                        capPts, baseHorizon, capDef, occAttGen, attGenGrid, occDefGen, defGenGrid, false);
                    if (simFin >= baseHorizon)
                        continue;
                    bestMate = std::min(bestMate, rawFinish);
                }
            }
            return bestMate;
        }
    };

    std::shared_ptr<UnifiedTeamEvaluator::StockMemoState> UnifiedTeamEvaluator::createStockMemoState()
    {
        auto st = std::make_shared<StockMemoState>();
        st->init();
        return st;
    }

    void UnifiedTeamEvaluator::clearStockMemoState(StockMemoState * state)
    {
        if (state != nullptr)
            state->clear();
    }

    void UnifiedTeamEvaluator::beginWorkerStockEval(StockMemoState * state)
    {
        if (state == nullptr)
            return;
        for (const auto & [ctxIdx, uIdx] : state->workerTravelDeltaSlots)
        {
            if (ctxIdx < state->strategicTravel.size() && uIdx < state->strategicTravel[ctxIdx].size())
                state->strategicTravel[ctxIdx][uIdx] = StockMemoState::StrategicTravelSlot{};
        }
        state->workerTravelDeltaSlots.clear();
        state->enemyRepairCache.clear();
        state->deltaEnemyStratRisk.clear();
    }

    std::shared_ptr<UnifiedTeamEvaluator::StockMemoState> UnifiedTeamEvaluator::extractWorkerStockDelta(
        StockMemoState * state)
    {
        if (state == nullptr ||
            (state->workerTravelDeltaSlots.empty() && state->enemyRepairCache.empty() && state->deltaEnemyStratRisk.empty()))
            return nullptr;
        auto delta = std::make_shared<StockMemoState>();
        delta->workerTravelDeltaSlots = state->workerTravelDeltaSlots;
        for (const auto & [ctxIdx, uIdx] : state->workerTravelDeltaSlots)
        {
            if (ctxIdx >= state->strategicTravel.size() || uIdx >= state->strategicTravel[ctxIdx].size())
                continue;
            auto & dstRecs = delta->strategicTravel[ctxIdx];
            if (dstRecs.size() <= uIdx)
                dstRecs.resize(uIdx + 1);
            dstRecs[uIdx] = state->strategicTravel[ctxIdx][uIdx];
        }
        delta->enemyRepairCache = std::move(state->enemyRepairCache);
        delta->deltaEnemyStratRisk = std::move(state->deltaEnemyStratRisk);
        return delta;
    }

    void UnifiedTeamEvaluator::mergeStockMemoDelta(StockMemoState * dst, const StockMemoState * delta)
    {
        if (dst == nullptr || delta == nullptr)
            return;
        for (const auto & [ctxIdx, uIdx] : delta->workerTravelDeltaSlots)
        {
            if (ctxIdx >= delta->strategicTravel.size() || uIdx >= delta->strategicTravel[ctxIdx].size())
                continue;
            auto & dstRecs = dst->strategicTravel[ctxIdx];
            if (dstRecs.size() <= uIdx)
                dstRecs.resize(uIdx + 1);
            auto & dstSlot = dstRecs[uIdx];
            const auto & srcSlot = delta->strategicTravel[ctxIdx][uIdx];
            // Preserve master slot 0 incumbent while absorbing the latest worker miss into slot 1.
            if (dstSlot.entries[0].activations.empty())
                dstSlot = srcSlot;
            else if (!srcSlot.entries[1].activations.empty())
                dstSlot.entries[1] = srcSlot.entries[1];
            else if (!srcSlot.entries[0].activations.empty())
                dstSlot.entries[1] = srcSlot.entries[0];
        }
        for (const auto & [k, v] : delta->enemyRepairCache)
            dst->enemyRepairCache.try_emplace(k, v);
        for (const auto & [k, v] : delta->deltaEnemyStratRisk)
            dst->enemyStratRiskCache.try_emplace(k, v);
    }

    std::optional<double> UnifiedTeamEvaluator::isOnlyHitByDeterred(
        const ReplyPassEvaluation & eval, int targetKi,
        std::span<const int> deterredShooters) const
    {
        if (deterredShooters.empty() || targetKi < 0 || static_cast<std::size_t>(targetKi) >= m_local.units.size())
            return std::nullopt;
        bool anyDeterredHit = false;
        double simHp = m_local.units[static_cast<std::size_t>(targetKi)].realHp >= 0.0
            ? m_local.units[static_cast<std::size_t>(targetKi)].realHp
            : (static_cast<std::size_t>(targetKi) < m_knowledge.units().size()
                   ? static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(targetKi)].hpRounded)
                   : UNIFIED_HP_STEPS_DOUBLE);
        int targetActorSlot = NO_UNIT;
        for (const auto & actor : eval.actors)
        {
            if (actor.actorSlot >= 0 && static_cast<std::size_t>(actor.actorSlot) < m_problem.actors().size() &&
                m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)].knowledgeUnitIndex == targetKi)
            {
                targetActorSlot = static_cast<int>(&actor - eval.actors.data());
                if (actor.ownShot.target >= 0 && actor.ownShot.report.counter > 0.0)
                    simHp = engineHpAfterReply(simHp, engineShotDamage(actor.ownShot.report.counter));
                break;
            }
        }
        for (const ReplyPassShot & s : eval.shots)
        {
            const bool hitsThis = (targetActorSlot != NO_UNIT && static_cast<int>(s.target) == targetActorSlot) ||
                (s.targetKnowledge == targetKi);
            if (!hitsThis)
                continue;
            if (std::ranges::find(deterredShooters, s.shooterIndex) != deterredShooters.end())
            {
                anyDeterredHit = true;
                continue;
            }
            const double shotDmg = s.realBefore > s.realAfter
                ? (s.realBefore - s.realAfter)
                : static_cast<double>(std::max(0, s.hpStepsBefore - s.hpStepsAfter));
            if (shotDmg > 0.0)
                simHp = std::max(0.0, simHp - shotDmg);
        }
        if (!anyDeterredHit || simHp <= 0.0)
            return std::nullopt;
        return simHp;
    }

    bool UnifiedTeamEvaluator::isUnitConceded(int ki) const
    {
        if (ki < 0)
            return false;
        const std::size_t u = static_cast<std::size_t>(ki);
        if (m_activeGeoConcededOverride != nullptr && u < m_activeGeoConcededOverride->size())
            return (*m_activeGeoConcededOverride)[u] != 0;
        if (m_hasCommittedConcededMask && u < m_committedConcededMask.size())
            return m_committedConcededMask[u] != 0;
        if (m_fast && u < m_fast->overmatch.friendlyConcededMask.size())
            return m_fast->overmatch.friendlyConcededMask[u] != 0;
        return false;
    }

    bool UnifiedTeamEvaluator::resolveSurvivingEnemyState(
        const ReplyPassEvaluation & eval, int eKi, bool hasSnap, std::uint32_t snapGen,
        double & hpOut, bool & firedE0Out, TilePoint & posOut) const
    {
        (void)hasSnap;
        (void)snapGen;
        if (eKi < 0 || static_cast<std::size_t>(eKi) >= m_local.units.size())
            return false;
        const auto & ep = m_local.units[static_cast<std::size_t>(eKi)];
        if (!ep.present || !ep.enemy)
            return false;
        double hp = ep.realHp >= 0.0
            ? ep.realHp
            : (static_cast<std::size_t>(eKi) < m_knowledge.units().size()
                   ? static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(eKi)].hpRounded)
                   : UNIFIED_HP_STEPS_DOUBLE);
        for (const auto & act : eval.actors)
        {
            if (act.ownShot.target == eKi)
                hp = std::min(hp, std::max(0.0, act.ownShot.targetAfter));
        }
        if (const auto itO = eval.enemyAfterOwn.find(eKi); itO != eval.enemyAfterOwn.end())
            hp = std::min(hp, static_cast<double>(itO->second));
        if (const auto itR = eval.enemyReplyHp.find(eKi); itR != eval.enemyReplyHp.end())
            hp = itR->second <= 0 ? 0.0 : std::min(hp, static_cast<double>(itR->second));
        if (hp <= 0.0)
            return false;
        firedE0Out = enemyShotHitInE0(eval, eKi);
        posOut = ep.tile;
        if (firedE0Out && static_cast<std::size_t>(eKi) < eval.combatLocations.size() &&
            eval.combatLocations[static_cast<std::size_t>(eKi)] != INVALID_TILE)
        {
            posOut = eval.combatLocations[static_cast<std::size_t>(eKi)];
        }
        hpOut = hp;
        return posOut != INVALID_TILE;
    }

    std::vector<std::uint8_t> UnifiedTeamEvaluator::computeBlockedStockNodes(
        const ReplyPassEvaluation & eval,
        std::span<const int> vacateKills,
        std::span<const int> deterredShooters,
        std::vector<std::uint8_t> * unstartedPokedStepsOut,
        const PostReplyBoardState * stateOverride,
        std::vector<std::uint8_t> * enemyBlockedColsOut,
        std::vector<std::uint8_t> * finishingNowOut) const
    {
        std::vector<std::uint8_t> blocked;
        computeBlockedStockNodesInto(
            eval, vacateKills, deterredShooters, blocked, unstartedPokedStepsOut,
            stateOverride, enemyBlockedColsOut, finishingNowOut);
        for (auto & b : blocked)
            b = static_cast<std::uint8_t>(b != 0 ? 1 : 0);
        return blocked;
    }

    void UnifiedTeamEvaluator::computeBlockedStockNodesInto(
        const ReplyPassEvaluation & eval,
        std::span<const int> vacateKills,
        std::span<const int> deterredShooters,
        std::vector<std::uint8_t> & blocked,
        std::vector<std::uint8_t> * unstartedPokedStepsOut,
        const PostReplyBoardState * stateOverride,
        std::vector<std::uint8_t> * enemyBlockedColsOut,
        std::vector<std::uint8_t> * finishingNowOut) const
    {
        if (!m_stockContext.valid() || m_stockContext.nodeCount() == 0)
        {
            blocked.clear();
            return;
        }
        const std::size_t nodeCount = m_stockContext.nodeCount();
        blocked.assign(nodeCount, 0);
        if (unstartedPokedStepsOut != nullptr)
            unstartedPokedStepsOut->assign(nodeCount, 0);
        if (m_local.width <= 0 || m_local.height <= 0 || !m_static)
            return;

        const PostReplyBoardState * cachedState = stateOverride;
        if (cachedState == nullptr && m_fast && m_fast->postReplyState.sourceEval == &eval &&
            vacateKills.empty() && deterredShooters.empty())
        {
            cachedState = &m_fast->postReplyState;
        }
        PostReplyBoardState localState;
        const PostReplyBoardState & state = cachedState != nullptr
            ? *cachedState
            : (localState = buildPostReplyBoardState(eval, vacateKills, deterredShooters));

        const int capPts = m_stockField.capturePointsToCapture() > 0
            ? m_stockField.capturePointsToCapture() : DEFAULT_CAP_PTS;
        const std::int32_t horizon = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;

        std::vector<std::uint8_t> finishingNow(nodeCount, 0);
        std::vector<std::optional<ActiveNodeCapInfo>> activeCapper(nodeCount);
        std::vector<StockCoverActor> coverUnits;
        std::vector<StockCapperState> survivingCappers;
        std::vector<StockCoverActor> defenders;
        std::vector<std::int32_t> killedInF0;
        std::vector<int> aliveFriendlyKiPos;

        const auto findNodeAt = [&](TilePoint t) -> std::int32_t {
            if (t.x < 0 || t.x >= m_local.width || t.y < 0 || t.y >= m_local.height)
                return -1;
            const std::size_t c = static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(t.x);
            return c < m_static->nodeIndexByCell.size() ? m_static->nodeIndexByCell[c] : -1;
        };

        for (std::size_t ki = 0; ki < m_local.units.size(); ++ki)
        {
            const auto & u = m_local.units[ki];
            if (!u.present)
                continue;
            if (u.enemy)
            {
                if (state.aliveAfterReply[ki] == 0 || state.hpAfterReply[ki] <= 0.0 || state.posAfterReply[ki] == INVALID_TILE)
                {
                    killedInF0.push_back(static_cast<std::int32_t>(ki));
                    continue;
                }
                const auto [minR, maxR] = unitAttackRange(static_cast<int>(ki));
                const int moveB = unitCanMoveAndFire(static_cast<int>(ki)) ? std::max(0, u.movement) : 0;
                if (unitHasNativeWeapon(static_cast<int>(ki)))
                {
                    defenders.push_back({static_cast<int>(ki), state.posAfterReply[ki], state.hpAfterReply[ki],
                                         moveB, minR, maxR, u.replacementCost, std::max(0, u.movement), 0});
                }
                continue;
            }
            if (state.aliveAfterReply[ki] == 0 || state.isLoadBundled[ki] != 0)
                continue;
            const TilePoint pos = state.posAfterReply[ki];
            const double hp = state.hpAfterReply[ki];
            if (pos == INVALID_TILE || hp <= 0.0)
                continue;
            aliveFriendlyKiPos.push_back(static_cast<int>(ki));

            const int slot = state.actorSlotForKi[ki];
            if (slot != NO_UNIT)
            {
                const auto & actor = eval.actors[static_cast<std::size_t>(slot)];
                const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                if (cand.capture.has_value())
                {
                    if (cand.capture->turnsUntilOwned <= 0)
                    {
                        const std::int32_t node = findNodeAt(cand.destination);
                        if (node >= 0 && static_cast<std::size_t>(node) < nodeCount)
                            finishingNow[static_cast<std::size_t>(node)] = 1;
                    }
                    else
                    {
                        const std::int32_t node = findNodeAt(cand.destination);
                        if (node >= 0 && static_cast<std::size_t>(node) < nodeCount)
                        {
                            const auto & known = m_knowledge.units()[ki];
                            const int origHp = known.hpRounded > 0 ? known.hpRounded : UNIT_HP_STEPS;
                            const int origRate = known.captureRate > 0 ? known.captureRate : origHp;
                            const int carried = (cand.origin == cand.destination ? known.capturePoints : 0) +
                                known.captureRate;
                            activeCapper[static_cast<std::size_t>(node)] = ActiveNodeCapInfo{
                                static_cast<int>(ki), carried, hp, ceilHpSteps(hp), origRate, origHp};
                        }
                    }
                }
                // Include units finishing capture within 1 turn so they still cover other unstarted nodes afterwards.
                const bool usedF1 = ki < state.usedInF1.size() && state.usedInF1[ki] != 0;
                if (!usedF1 && (!cand.capture.has_value() || cand.capture->turnsUntilOwned <= 1) &&
                    unitHasNativeWeapon(static_cast<int>(ki)) && u.replacementCost > 0)
                {
                    const auto [minR, maxR] = unitAttackRange(static_cast<int>(ki));
                    const bool fired = actorFiredWeapon(eval, m_problem, static_cast<int>(&actor - eval.actors.data()));
                    int mb = 0;
                    if (!fired && unitCanMoveAndFire(static_cast<int>(ki)))
                        mb = std::max(0, u.movement);
                    coverUnits.push_back({static_cast<int>(ki), pos, hp, mb, minR, maxR,
                                          u.replacementCost, std::max(0, u.movement), 0});
                }
            }
            else
            {
                const auto & known = m_knowledge.units()[ki];
                const int origHp = known.hpRounded > 0 ? known.hpRounded : UNIT_HP_STEPS;
                const int origRate = known.captureRate > 0 ? known.captureRate : origHp;
                const bool onActiveProp = known.capturePoints > 0 && findNodeAt(pos) >= 0;
                const bool usedF1 = ki < state.usedInF1.size() && state.usedInF1[ki] != 0;
                if (onActiveProp)
                {
                    const std::int32_t node = findNodeAt(pos);
                    if (node >= 0 && static_cast<std::size_t>(node) < nodeCount)
                    {
                        activeCapper[static_cast<std::size_t>(node)] = ActiveNodeCapInfo{
                            static_cast<int>(ki), known.capturePoints, hp, ceilHpSteps(hp), origRate, origHp};
                    }
                }
                else if (!usedF1 && unitHasNativeWeapon(static_cast<int>(ki)) && u.replacementCost > 0)
                {
                    const auto [minR, maxR] = unitAttackRange(static_cast<int>(ki));
                    coverUnits.push_back({static_cast<int>(ki), pos, hp, 0, minR, maxR,
                                          u.replacementCost, std::max(0, u.movement), 0});
                }
            }
            if (u.capper && u.movement > 0)
            {
                const auto & known = m_knowledge.units()[ki];
                const int origHp = known.hpRounded > 0 ? known.hpRounded : UNIT_HP_STEPS;
                const int origRate = known.captureRate > 0 ? known.captureRate : origHp;
                const int f1Busy = (ki < state.usedInF1.size() && state.usedInF1[ki] != 0) ? 1 : 0;
                survivingCappers.push_back({
                    static_cast<int>(ki), static_cast<int>(ki), pos, hp, ceilHpSteps(hp),
                    u.movement, pawnTravelGrid(u), 0, origRate, origHp, f1Busy, false, false});
            }
        }

        // Stamp ALL surviving friendly and enemy units symmetrically (P0-6: no exposedIndirectBlocker bypass).
        const std::uint32_t occFriendlyGen = nextOccFriendlyGen();
        const std::uint32_t occEnemyGen = nextOccEnemyGen();
        for (const int fKi : aliveFriendlyKiPos)
        {
            const TilePoint p = state.posAfterReply[static_cast<std::size_t>(fKi)];
            if (p.x >= 0 && p.x < m_local.width && p.y >= 0 && p.y < m_local.height)
            {
                const std::size_t c = static_cast<std::size_t>(p.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(p.x);
                m_occFriendlyGen[c] = occFriendlyGen;
                m_occFriendlyKi[c] = fKi;
            }
        }
        for (std::size_t ki = 0; ki < m_local.units.size(); ++ki)
        {
            if (!m_local.units[ki].enemy || state.aliveAfterReply[ki] == 0)
                continue;
            const TilePoint p = state.posAfterReply[ki];
            if (p.x >= 0 && p.x < m_local.width && p.y >= 0 && p.y < m_local.height)
            {
                const std::size_t c = static_cast<std::size_t>(p.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(p.x);
                m_occEnemyGen[c] = occEnemyGen;
                m_occEnemyKi[c] = static_cast<int>(ki);
            }
        }

        std::stable_sort(coverUnits.begin(), coverUnits.end(), [](const StockCoverActor & a, const StockCoverActor & b) {
            if (a.cost != b.cost)
                return a.cost > b.cost;
            return a.ki < b.ki;
        });

        const bool checkHazards = m_static->hasActiveBreakableHazard;
        const double hazardMinHp = m_local.specialDestruction ? 0.0 : 1.0;
        std::vector<const BreakableTerrainTile *> activeAoeHazards;
        std::vector<const BreakableTerrainTile *> activeSingleHazards;
        if (checkHazards)
        {
            FlatIntMap<double> terrainHpAfter;
            for (const auto & actor : eval.actors)
            {
                if (isTerrainTargetId(actor.ownShot.target))
                    terrainHpAfter[actor.ownShot.target] = actor.ownShot.targetAfter;
            }
            for (const auto & bt : m_local.breakableTerrains)
            {
                if (!bt.hazardActiveE0 || bt.hazardDamageSteps <= 0 || bt.hazardTiles.empty())
                    continue;
                const int tid = encodeTerrainTargetId(bt.tile);
                const auto shot = terrainHpAfter.find(tid);
                if (bt.hpSteps > 0 && shot != terrainHpAfter.end() && shot->second <= 0.0)
                    continue;
                if (bt.hazardSingleTarget)
                    activeSingleHazards.push_back(&bt);
                else
                    activeAoeHazards.push_back(&bt);
            }
        }

        if (m_fast)
        {
            m_fast->lastNodePokeExtraTurns.assign(nodeCount, 0);
            m_fast->lastNodePokeFinalSteps.assign(nodeCount, 0);
        }
        std::vector<SingleTargetHazardCand> singleTargetCands;
        std::vector<SurplusCandidateNode> surplusCandidates;
        std::vector<std::uint8_t> usedCover(coverUnits.size(), 0);
        std::vector<std::uint8_t> unstartedPokeSpent(m_local.units.size(), 0);
        std::vector<std::uint8_t> activeE1Spent(m_local.units.size(), 0);
        std::vector<UncoveredDefender> uncovered;
        struct RawDefThreat
        {
            const StockCoverActor * d{nullptr};
            double baseDmg{0.0};
            std::uint8_t adjMask{0};
            int attackTurn{1};
        };
        std::vector<RawDefThreat> rawThreats;
        std::vector<double> defenderHp;
        std::vector<std::uint8_t> defenderFired;
        const bool hasLiveOvermatch = m_fast && m_fast->overmatch.friendlyConcededMask.size() == m_unitCount;

        // Evaluate active captures first, then unstarted targets by income swing so conserved defender allocation is deterministic.
        std::vector<std::size_t> nodeOrder(nodeCount);
        std::iota(nodeOrder.begin(), nodeOrder.end(), 0);
        std::stable_sort(nodeOrder.begin(), nodeOrder.end(), [&](std::size_t a, std::size_t b) {
            const bool aAct = activeCapper[a].has_value();
            const bool bAct = activeCapper[b].has_value();
            if (aAct != bAct)
                return aAct;
            const MilliFunds aInc = propertyIncomeOneTurnSwingAt(m_stockContext.nodeTile(a));
            const MilliFunds bInc = propertyIncomeOneTurnSwingAt(m_stockContext.nodeTile(b));
            if (aInc != bInc)
                return aInc > bInc;
            return a < b;
        });

        // Precompute sequential enemy neutral finish turns, excluding neutral cities we finish capturing on Turn 0.
        std::vector<std::uint8_t> finishingNeutralCols(m_stockField.columnCount(), 0);
        for (std::size_t n = 0; n < nodeCount; ++n)
        {
            if (finishingNow[n] == 0)
                continue;
            const TilePoint t = m_stockContext.nodeTile(n);
            const std::int32_t c = (t != INVALID_TILE) ? m_stockField.columnSlotAt(t) : NO_STOCK_ROW;
            if (c >= 0 && static_cast<std::size_t>(c) < finishingNeutralCols.size())
                finishingNeutralCols[static_cast<std::size_t>(c)] = 1;
        }
        std::vector<std::int32_t> seqEnemyNeutralTurns;
        StockHelper::computeSequentialEnemyStockValue(*this, killedInF0, finishingNeutralCols, true, horizon, &seqEnemyNeutralTurns);

        for (const std::size_t n : nodeOrder)
        {
            if (finishingNow[n] != 0)
                continue;
            const TilePoint tile = m_stockContext.nodeTile(n);
            if (tile == INVALID_TILE)
                continue;
            const std::int32_t tileHazardDmg = StockHelper::activeAoeHazardDmgAt(*this, activeAoeHazards, tile);
            const OwnerSign owner = m_stockContext.nodeOwner(n);
            const std::int32_t colForNode = m_stockField.columnSlotAt(tile);
            const std::int32_t seqEnTurn = (colForNode >= 0 && static_cast<std::size_t>(colForNode) < seqEnemyNeutralTurns.size())
                ? seqEnemyNeutralTurns[static_cast<std::size_t>(colForNode)]
                : std::numeric_limits<std::int32_t>::max();
            const std::int32_t enemyNeutralTurn = (owner == OwnerSign::Neutral)
                ? std::min(m_stockContext.enemyClaimedNeutralTurn(n, killedInF0), seqEnTurn)
                : std::numeric_limits<std::int32_t>::max();
            const bool nearUnblockedEnemyFac = std::ranges::any_of(m_static->enemyCapperFactories, [&](TilePoint f) {
                if (f.x >= 0 && f.x < m_local.width && f.y >= 0 && f.y < m_local.height)
                {
                    const std::size_t fIdx = static_cast<std::size_t>(f.y) * static_cast<std::size_t>(m_local.width) +
                        static_cast<std::size_t>(f.x);
                    if (m_occFriendlyGen[fIdx] == occFriendlyGen)
                        return false;
                }
                return enemyFactoryThreatensTile(f, tile);
            });

            int capKi = NO_UNIT;
            int baseCarried = 0;
            double baseHp = UNIFIED_HP_STEPS_DOUBLE;
            int baseSteps = UNIT_HP_STEPS;
            int capOrigRate = UNIT_HP_STEPS;
            int capOrigHp = UNIT_HP_STEPS;
            int capperArriveTurns = 1;

            if (activeCapper[n].has_value())
            {
                capKi = activeCapper[n]->capperKi;
                baseCarried = activeCapper[n]->carried;
                baseHp = activeCapper[n]->realHp;
                baseSteps = activeCapper[n]->steps;
                capOrigRate = activeCapper[n]->capRate;
                capOrigHp = activeCapper[n]->origHp;
            }
            else
            {
                if (owner != OwnerSign::Neutral && owner != OwnerSign::Enemy)
                    continue;
                int minArrive = UNIFIED_UNREACHABLE_COST;
                int bestCapKi = NO_UNIT;
                for (const auto & sc : survivingCappers)
                {
                    const int rawMt = unitTurnSteppedTurns(sc.ki, sc.pos, tile, sc.move, false);
                    const int arrT = rawMt < UNIFIED_UNREACHABLE_COST ? (rawMt + sc.busyTurns) : UNIFIED_UNREACHABLE_COST;
                    if (arrT < minArrive)
                    {
                        minArrive = arrT;
                        bestCapKi = sc.ki;
                        baseHp = sc.realHp;
                        baseSteps = sc.steps;
                        capOrigRate = sc.capRate;
                        capOrigHp = sc.origHp;
                    }
                }
                if (minArrive >= UNIFIED_UNREACHABLE_COST)
                {
                    blocked[n] |= BLOCKED_COMBAT_BIT;
                    continue;
                }
                capKi = bestCapKi;
                capperArriveTurns = std::max(1, minArrive);
                const std::int32_t ourLiveOwnTurn = capperArriveTurns + roundUpCapTurns(capPts, std::max(1, capOrigRate)) - 1;
                if (owner == OwnerSign::Neutral &&
                    (nearUnblockedEnemyFac ||
                     (enemyNeutralTurn < std::numeric_limits<std::int32_t>::max() && enemyNeutralTurn < ourLiveOwnTurn)))
                {
                    blocked[n] |= BLOCKED_NONCOMBAT_BIT;
                    continue;
                }
                if (owner == OwnerSign::Neutral && tileHazardDmg > 0 &&
                    StockHelper::hazardKillsWithinHorizon(
                        tileHazardDmg, horizon, capPts, hazardMinHp, true, baseHp, baseSteps,
                        capOrigRate, capOrigHp, 0, TerrainDefenseRule{}, {}))
                {
                    blocked[n] |= BLOCKED_NONCOMBAT_BIT;
                    continue;
                }
            }

            const int baseStepRate = replyCaptureRate(capOrigRate, std::max(0, capOrigHp - baseSteps), false, capOrigHp);
            int carriedBeforeE1 = baseCarried;
            if (activeCapper[n].has_value())
            {
                carriedBeforeE1 += baseStepRate;
                if (carriedBeforeE1 >= capPts)
                    continue;
            }
            else
            {
                carriedBeforeE1 = baseStepRate;
                if (carriedBeforeE1 >= capPts)
                    continue;
            }
            // Post-E0 timeline: active capper already took E0/F1 so faces E1 (turn 1); unstarted arriving on F_A faces E_A (turn A).
            const int firstEnemyTurn = activeCapper[n].has_value() ? 1 : capperArriveTurns;
            const int undisturbedRemSteps = roundUpCapTurns(std::max(0, capPts - carriedBeforeE1), std::max(1, baseStepRate));
            const int undisturbedLastEnemyTurn = firstEnemyTurn + std::max(1, undisturbedRemSteps) - 1;

            rawThreats.clear();
            bool anyThreatBeforeUndisturbed = (tileHazardDmg > 0);
            const auto & spentDefMask = activeCapper[n].has_value() ? activeE1Spent : unstartedPokeSpent;
            for (const auto & d : defenders)
            {
                if (d.ki >= 0 && static_cast<std::size_t>(d.ki) < spentDefMask.size() &&
                    spentDefMask[static_cast<std::size_t>(d.ki)] != 0)
                    continue;
                const double baseDmg = maxWeaponBaseDamage(d.ki, capKi, d.strikeRange);
                if (baseDmg <= 0.0)
                    continue;
                const bool dFiredE0 = d.ki >= 0 && static_cast<std::size_t>(d.ki) < state.firedInE0.size() &&
                    state.firedInE0[static_cast<std::size_t>(d.ki)] != 0 &&
                    state.isDeterredShooter[static_cast<std::size_t>(d.ki)] == 0;
                // Defenders that did not fire in E0 sit at pre-E0 positions and gain E0 movement before E1.
                const int e0FreeMove = dFiredE0 ? 0 : 1;
                std::uint8_t adjMask = 0;
                int attackTurn = 1;
                if (d.maxRange == 1)
                {
                    for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                    {
                        const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                        const TilePoint adj{tile.x + step.dx, tile.y + step.dy};
                        if (canEnemyReachFiringSquare(d.ki, d.pos, adj, d.moveBudget, occFriendlyGen))
                            adjMask |= static_cast<std::uint8_t>(1u << dirIdx);
                    }
                    if (adjMask == 0)
                    {
                        const int rawAt = unitAttackRingTurnSteppedTurns(
                            d.ki, d.pos, tile, d.moveBudget, d.strikeRange, d.maxRange);
                        if (rawAt >= UNIFIED_UNREACHABLE_COST)
                            continue;
                        attackTurn = std::max(1, rawAt - e0FreeMove);
                        if (attackTurn >= horizon)
                            continue;
                        const int dGrid = pawnTravelGrid(m_local.units[static_cast<std::size_t>(d.ki)]);
                        if (dGrid < 0 || static_cast<std::size_t>(dGrid) >= m_local.grids.size())
                            continue;
                        const auto & grid = m_local.grids[static_cast<std::size_t>(dGrid)];
                        for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                        {
                            const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                            const TilePoint adj{tile.x + step.dx, tile.y + step.dy};
                            if (tileEnterable(grid, adj))
                                adjMask |= static_cast<std::uint8_t>(1u << dirIdx);
                        }
                        if (adjMask == 0)
                            continue;
                    }
                }
                else if (!canEnemyReachAttackOccupied(
                             d.ki, d.pos, tile, d.moveBudget, d.strikeRange, d.maxRange, occFriendlyGen))
                {
                    const int rawAt = unitAttackRingTurnSteppedTurns(
                        d.ki, d.pos, tile, d.moveBudget, d.strikeRange, d.maxRange);
                    if (rawAt >= UNIFIED_UNREACHABLE_COST)
                        continue;
                    attackTurn = std::max(1, rawAt - e0FreeMove);
                    if (attackTurn >= horizon)
                        continue;
                }
                if (attackTurn <= undisturbedLastEnemyTurn)
                    anyThreatBeforeUndisturbed = true;
                rawThreats.push_back({&d, baseDmg, adjMask, attackTurn});
            }

            const TerrainDefenseRule defRule = m_local.defense ? m_local.defense(capKi, tile) : TerrainDefenseRule{};
            uncovered.clear();
            if (anyThreatBeforeUndisturbed)
            {
                for (const auto & rt : rawThreats)
                {
                    const auto & d = *rt.d;
                    const int checkTurn = std::max(firstEnemyTurn, rt.attackTurn);
                    double effHp = hasLiveOvermatch
                        ? StockHelper::postOvermatchSurvivalHp(*this, d.ki, true, d.hp, d.cost, checkTurn)
                        : d.hp;
                    if (effHp <= 0.0)
                        continue;
                    bool elim = false;
                    // Never spend immediate cover units on distant E2+ threats outside the current capture turn.
                    if (rt.attackTurn <= firstEnemyTurn)
                    {
                        for (std::size_t ci = 0; ci < coverUnits.size(); ++ci)
                        {
                            if (usedCover[ci] != 0)
                                continue;
                            StockCoverActor effFc = coverUnits[ci];
                            if (effFc.ki == capKi)
                                continue;
                            if (m_fast && static_cast<std::size_t>(effFc.ki) < m_fast->overmatch.friendlyUncommittedMask.size() &&
                                m_fast->overmatch.friendlyUncommittedMask[static_cast<std::size_t>(effFc.ki)] == 0)
                                continue;
                            if (!activeCapper[n].has_value())
                                effFc.moveBudget = unitCanMoveAndFire(effFc.ki) ? effFc.rawMove : 0;
                            const CaptureCoverActor ca{
                                effFc.ki, effFc.pos, effFc.hp, effFc.moveBudget, effFc.strikeRange, effFc.maxRange, effFc.cost};
                            const CaptureCoverActor cd{d.ki, d.pos, effHp, d.moveBudget, d.strikeRange, d.maxRange, d.cost};
                            const auto afterD = defenderHpAfterCover(ca, cd, tile, occEnemyGen, occFriendlyGen);
                            if (!afterD.has_value())
                                continue;
                            usedCover[ci] = 1;
                            if (*afterD <= 0.0)
                                elim = true;
                            else
                                effHp = *afterD;
                            break;
                        }
                    }
                    if (!elim)
                        uncovered.push_back({&d, effHp, rt.baseDmg, rt.adjMask, rt.attackTurn});
                }
                std::stable_sort(uncovered.begin(), uncovered.end(), [](const UncoveredDefender & a, const UncoveredDefender & b) {
                    const double sa = a.baseDmg * a.effHp;
                    const double sb = b.baseDmg * b.effHp;
                    if (sa != sb)
                        return sa > sb;
                    if (std::popcount(a.adjMask) != std::popcount(b.adjMask))
                        return std::popcount(a.adjMask) < std::popcount(b.adjMask);
                    return a.d->ki < b.d->ki;
                });
            }

            double remHpAfterE1 = baseHp;
            int remStepsAfterE1 = baseSteps;
            bool anyUncoveredHit = false;
            defenderHp.resize(uncovered.size());
            defenderFired.assign(uncovered.size(), 0);
            for (std::size_t ui = 0; ui < uncovered.size(); ++ui)
                defenderHp[ui] = uncovered[ui].effHp;
            std::uint8_t usedAdjMask = 0;
            for (std::size_t ui = 0; ui < uncovered.size(); ++ui)
            {
                const auto & item = uncovered[ui];
                if (item.attackTurn > firstEnemyTurn)
                    continue;
                const auto & d = *item.d;
                if (d.maxRange == 1 &&
                    !StockHelper::claimLowestDirBit(static_cast<std::uint8_t>(item.adjMask & ~usedAdjMask), usedAdjMask))
                    continue;
                anyUncoveredHit = true;
                defenderFired[ui] = 1;
                const double hpBefore = remHpAfterE1;
                const double rawE1 = terrainReducedDamage(defRule, item.baseDmg, defenderHp[ui], remStepsAfterE1);
                remHpAfterE1 = engineHpAfterReply(remHpAfterE1, engineShotDamage(rawE1));
                remStepsAfterE1 = ceilHpSteps(remHpAfterE1);
                if (d.maxRange == 1 && remHpAfterE1 > 0.0 && unitCanCounterAtDistance(capKi, 1))
                {
                    const double retBase = maxWeaponBaseDamage(capKi, d.ki, 1);
                    if (retBase > 0.0)
                    {
                        const TerrainDefenseRule dDef = bestMeleeFiringDefense(
                            d.ki, d.pos, tile, d.rawMove, std::max(1, d.moveBudget));
                        const double rawCtr = sameActionCounterDamage(
                            dDef, retBase, hpBefore, rawE1, ceilHpSteps(defenderHp[ui]));
                        defenderHp[ui] = engineHpAfterReply(defenderHp[ui], engineShotDamage(rawCtr));
                    }
                }
                if (remStepsAfterE1 <= 0)
                    break;
            }
            if (tileHazardDmg > 0 && remHpAfterE1 > hazardMinHp)
            {
                anyUncoveredHit = true;
                remHpAfterE1 = std::max(hazardMinHp, remHpAfterE1 - static_cast<double>(tileHazardDmg));
                remStepsAfterE1 = ceilHpSteps(remHpAfterE1);
            }

            const bool isUnstartedNeutral = !activeCapper[n].has_value() && owner == OwnerSign::Neutral;
            const bool finishesNextFriendlyTurn = !anyUncoveredHit &&
                (carriedBeforeE1 + replyCaptureRate(capOrigRate, std::max(0, capOrigHp - remStepsAfterE1), false, capOrigHp)) >= capPts;
            if (!anyUncoveredHit && (uncovered.empty() || finishesNextFriendlyTurn))
            {
                if (StockHelper::hasSingleTargetHazardAt(*this, activeSingleHazards, tile))
                {
                    singleTargetCands.push_back({
                        n, tile, activeCapper[n].has_value(), isUnstartedNeutral, propertyIncomeOneTurnSwingAt(tile),
                        carriedBeforeE1, baseHp, baseSteps, capOrigRate, capOrigHp, tileHazardDmg, defRule, {},
                    });
                }
                if (hasLiveOvermatch && capperArriveTurns < horizon)
                {
                    const int capTurnsRem = activeCapper[n].has_value()
                        ? roundUpCapTurns(capPts - carriedBeforeE1, capOrigRate)
                        : roundUpCapTurns(capPts, capOrigRate);
                    const int capFinTurn = activeCapper[n].has_value() ? (1 + capTurnsRem) : (capperArriveTurns + capTurnsRem - 1);
                    if (capFinTurn < horizon)
                    {
                        surplusCandidates.push_back({
                            n, tile, capKi, capFinTurn, baseCarried, baseHp, capOrigRate, capOrigHp,
                            activeCapper[n].has_value(), propertyIncomeOneTurnSwingAt(tile)});
                    }
                }
                continue;
            }

            auto & spentDefOut = activeCapper[n].has_value() ? activeE1Spent : unstartedPokeSpent;
            StockHelper::resolveUncoveredMultiTurnNode(
                *this, n, tile, capKi, capPts, capOrigRate, capOrigHp, capperArriveTurns,
                firstEnemyTurn, horizon, tileHazardDmg, hazardMinHp, defRule,
                activeCapper[n].has_value(), isUnstartedNeutral, anyUncoveredHit,
                remHpAfterE1, remStepsAfterE1, carriedBeforeE1, hasLiveOvermatch, true,
                uncovered, defenderHp, defenderFired, spentDefOut, blocked, unstartedPokedStepsOut);
        }

        StockHelper::resolveSingleTargetHazards(*this, singleTargetCands, activeSingleHazards, horizon, capPts, hazardMinHp, blocked);
        StockHelper::resolveOvermatchSurplusOverruns(
            *this, state, surplusCandidates, coverUnits, survivingCappers, occEnemyGen, occFriendlyGen, horizon, capPts, blocked);
        if (enemyBlockedColsOut != nullptr)
        {
            enemyBlockedColsOut->assign(m_stockField.columnCount(), 0);
            for (std::size_t n = 0; n < nodeCount; ++n)
            {
                if (m_stockContext.nodeOwner(n) != OwnerSign::Neutral)
                    continue;
                const TilePoint tile = m_stockContext.nodeTile(n);
                if (tile == INVALID_TILE)
                    continue;
                const std::int32_t col = m_stockField.columnSlotAt(tile);
                if (col < 0 || static_cast<std::size_t>(col) >= enemyBlockedColsOut->size())
                    continue;
                const bool enemyActiveHere = tile.x >= 0 && tile.x < m_local.width &&
                    tile.y >= 0 && tile.y < m_local.height &&
                    m_occEnemyGen[static_cast<std::size_t>(tile.y) * static_cast<std::size_t>(m_local.width) +
                                  static_cast<std::size_t>(tile.x)] == occEnemyGen;
                const bool nearUnblockedOwnFac = !enemyActiveHere &&
                    std::ranges::any_of(m_static->friendlyCapperFactories, [&](TilePoint f) {
                        if (f.x >= 0 && f.x < m_local.width && f.y >= 0 && f.y < m_local.height)
                        {
                            const std::size_t fIdx = static_cast<std::size_t>(f.y) * static_cast<std::size_t>(m_local.width) +
                                static_cast<std::size_t>(f.x);
                            if (m_occEnemyGen[fIdx] == occEnemyGen)
                                return false;
                        }
                        return enemyFactoryThreatensTile(f, tile);
                    });
                // Free-capper neutral races are resolved from conserved sequential witness turns in cachedPostReplyStock.
                const bool ourSurvivingClaim = finishingNow[n] != 0 ||
                    (activeCapper[n].has_value() && blocked[n] == 0) ||
                    nearUnblockedOwnFac;
                if (ourSurvivingClaim)
                    (*enemyBlockedColsOut)[static_cast<std::size_t>(col)] = 1;
            }
            // Enforce strict 1:1 ally/enemy mirror on neutral column defender blocking.
            StockHelper::blockEnemyNeutralColumnsByDefenders(
                *this, state, coverUnits, defenders, occEnemyGen, occFriendlyGen, horizon, capPts,
                hasLiveOvermatch, *enemyBlockedColsOut);
        }
        if (finishingNowOut != nullptr)
            finishingNowOut->assign(finishingNow.begin(), finishingNow.end());
    }

    MilliFunds UnifiedTeamEvaluator::cachedPostReplyStock(
        const ReplyPassEvaluation & eval,
        std::span<const int> vacateKills,
        std::span<const int> deterredShooters,
        const PostReplyBoardState * stateOverride)
    {
        if (!m_static)
        {
            m_lastStockCommitments.clear();
            m_lastStockStratTurnByTile.clear();
            m_lastStockWitnessTurnByNode.clear();
            return 0;
        }
        const PostReplyBoardState * cachedState = stateOverride;
        if (cachedState == nullptr && m_fast && m_fast->postReplyState.sourceEval == &eval &&
            vacateKills.empty() && deterredShooters.empty())
        {
            cachedState = &m_fast->postReplyState;
        }
        PostReplyBoardState localState;
        const PostReplyBoardState & state = cachedState != nullptr
            ? *cachedState
            : (localState = buildPostReplyBoardState(eval, vacateKills, deterredShooters));

        if (!m_stockContext.valid() || m_stockContext.nodeCount() == 0)
        {
            m_lastStockCommitments.clear();
            m_lastEnemyNeutralCommitments.clear();
            m_lastStockWitnessTurnByNode.clear();
            std::vector<std::pair<TilePoint, std::int32_t>> matchedStratTurns;
            std::vector<std::pair<int, std::pair<TilePoint, int>>> stratCapperEnds;
            const std::int32_t hDelay = m_stockField.horizonTurns() > 0
                ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
            MilliFunds noCtxVal = computeStrategicCaptureBonus(
                eval, {}, nullptr, vacateKills, deterredShooters, {}, {}, &matchedStratTurns, {}, {}, &state, &stratCapperEnds);
            checkedAdd(noCtxVal, m_static->ownedStrategicBaseline);
            std::vector<TilePoint> finishedNowTiles;
            for (const auto & actor : eval.actors)
            {
                const auto & mem = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const auto & cand = mem.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                if (cand.capture.has_value() && cand.capture->turnsUntilOwned <= 0)
                {
                    finishedNowTiles.push_back(cand.destination);
                    const MilliFunds inc = propertyIncomeOneTurnSwingAt(cand.destination);
                    if (inc > 0)
                        checkedAdd(noCtxVal, scalePaybackToRelevanceHorizon(inc * hDelay, hDelay));
                }
            }
            checkedAdd(noCtxVal, StockHelper::computeNoContextPlainPropertyValue(
                *this, eval, state, hDelay, stratCapperEnds, finishedNowTiles, matchedStratTurns));
            StockHelper::appendFriendlyLoadedTransportNeutralTurns(*this, state, hDelay, matchedStratTurns);
            m_lastStockStratTurnByTile = std::move(matchedStratTurns);
            return noCtxVal;
        }
        const std::int32_t hDelay = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;

        StockMemoState * stockScratch = m_fast ? m_fast->stockMemo.get() : nullptr;
        std::vector<std::uint8_t> localBlocked;
        std::vector<std::uint8_t> localUnstartedPokedSteps;
        std::vector<std::uint8_t> localEnemyBlockedCols;
        std::vector<std::uint8_t> localFinishingNow;
        auto & blocked = stockScratch != nullptr ? stockScratch->stockBlockedScratch : localBlocked;
        auto & unstartedPokedSteps = stockScratch != nullptr ? stockScratch->stockUnstartedPokedScratch : localUnstartedPokedSteps;
        auto & enemyBlockedCols = stockScratch != nullptr ? stockScratch->stockEnemyBlockedColsScratch : localEnemyBlockedCols;
        auto & finishingNow = stockScratch != nullptr ? stockScratch->stockFinishingNowScratch : localFinishingNow;
        computeBlockedStockNodesInto(
            eval, vacateKills, deterredShooters, blocked, &unstartedPokedSteps, &state,
            &enemyBlockedCols, &finishingNow);

        ContinuationKey key = eval.afterReply;
        for (const auto & actor : eval.actors)
        {
            if (actor.stockRow == NO_STOCK_ROW)
                continue;
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            if (!isTransportLoadBundle(cand.source.bundle))
                continue;
            const int ki = member.knowledgeUnitIndex;
            const bool validKi = (ki >= 0 && static_cast<std::size_t>(ki) < m_unitCount);
            const bool unloadedAlive = validKi &&
                state.isLoadBundled[static_cast<std::size_t>(ki)] == 0 &&
                state.aliveAfterReply[static_cast<std::size_t>(ki)] != 0 &&
                state.posAfterReply[static_cast<std::size_t>(ki)] != INVALID_TILE;
            const TilePoint unloadPos = unloadedAlive ? state.posAfterReply[static_cast<std::size_t>(ki)] : INVALID_TILE;
            const int lostSteps = unloadedAlive
                ? std::clamp(actor.dayStartSteps - ceilHpSteps(state.hpAfterReply[static_cast<std::size_t>(ki)]),
                             0, CanonicalPlanActionKey::MAX_STEPS_LOST)
                : 0;
            for (CanonicalPlanActionKey & act : key)
            {
                if (act.row() == actor.stockRow)
                {
                    // Same-turn load+unload exits transport onto unloadTile; keep it live in regular stock once.
                    const int tx = unloadedAlive ? unloadPos.x : act.x();
                    const int ty = unloadedAlive ? unloadPos.y : act.y();
                    const int sl = unloadedAlive ? lostSteps : act.stepsLost();
                    if (const auto upd = CanonicalPlanActionKey::checkedFromAction(
                            actor.stockRow, tx, ty, false, sl, !unloadedAlive);
                        upd.has_value())
                        act = *upd;
                }
            }
        }
        if (!deterredShooters.empty())
        {
            for (const auto & actor : eval.actors)
            {
                if (actor.stockRow == NO_STOCK_ROW)
                    continue;
                const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const int ki = member.knowledgeUnitIndex;
                if (std::ranges::find(vacateKills, ki) != vacateKills.end())
                    continue;
                if (!isOnlyHitByDeterred(eval, ki, deterredShooters).has_value())
                    continue;
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                if (isTransportLoadBundle(cand.source.bundle))
                    continue;
                const int remaining = ceilHpSteps(isOnlyHitByDeterred(eval, ki, deterredShooters).value());
                const int lostOwn = std::max(0, actor.dayStartSteps - remaining);
                const bool deadOwn = actor.stepsAfterOwnActions <= 0;
                for (CanonicalPlanActionKey & act : key)
                {
                    if (act.row() == actor.stockRow)
                    {
                        if (const auto upd = CanonicalPlanActionKey::checkedFromAction(
                                actor.stockRow, cand.destination.x, cand.destination.y,
                                cand.capture.has_value() && !deadOwn, lostOwn, deadOwn);
                            upd.has_value())
                            act = *upd;
                    }
                }
            }
        }
        for (const int killedKi : vacateKills)
        {
            int row = NO_STOCK_ROW;
            for (const auto & member : m_problem.actors())
            {
                if (member.knowledgeUnitIndex == killedKi)
                {
                    row = member.stockRow;
                    break;
                }
            }
            if (row == NO_STOCK_ROW)
                continue;
            for (CanonicalPlanActionKey & act : key)
            {
                if (act.row() == row)
                {
                    if (const auto upd = CanonicalPlanActionKey::checkedFromAction(
                            row, act.x(), act.y(), false, act.stepsLost(), true);
                        upd.has_value())
                        act = *upd;
                }
            }
        }
        if (stateOverride != nullptr)
        {
            for (const auto & actor : eval.actors)
            {
                if (actor.stockRow == NO_STOCK_ROW)
                    continue;
                const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const int ki = member.knowledgeUnitIndex;
                if (ki < 0 || static_cast<std::size_t>(ki) >= m_unitCount)
                    continue;
                const std::size_t u = static_cast<std::size_t>(ki);
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                if (isTransportLoadBundle(cand.source.bundle) && state.isLoadBundled[u] != 0)
                    continue;
                const bool aliveF1 = state.aliveAfterReply[u] != 0 && state.hpAfterReply[u] > 0.0;
                const bool finishedF1CapBeforeE1 = cand.capture.has_value() && cand.capture->turnsUntilOwned == 1 &&
                    u < state.diedInF1Counter.size() && state.diedInF1Counter[u] == 0;
                const bool deadF1 = !aliveF1 && !finishedF1CapBeforeE1;
                const bool f1Used = u < state.usedInF1.size() && state.usedInF1[u] != 0;
                const TilePoint postPos = aliveF1 ? state.posAfterReply[u] : INVALID_TILE;
                const double preHp = u < state.preF1HpAfterReply.size() ? state.preF1HpAfterReply[u] : state.hpAfterReply[u];
                const int f1Steps = aliveF1
                    ? std::clamp(actor.dayStartSteps - ceilHpSteps(state.hpAfterReply[u]), 0, CanonicalPlanActionKey::MAX_STEPS_LOST)
                    : actor.dayStartSteps;
                const bool finishedTurn0Cap =
                    cand.capture.has_value() && cand.capture->turnsUntilOwned == 0 && !deadF1;
                for (CanonicalPlanActionKey & act : key)
                {
                    if (act.row() != actor.stockRow || act.destroyed())
                        continue;
                    const bool keepCompletedTurn0Cap = finishedTurn0Cap && act.captures();
                    const int nx = (keepCompletedTurn0Cap || postPos == INVALID_TILE) ? act.x() : postPos.x;
                    const int ny = (keepCompletedTurn0Cap || postPos == INVALID_TILE) ? act.y() : postPos.y;
                    const bool posChanged = (nx != act.x() || ny != act.y());
                    const bool hpChanged = state.hpAfterReply[u] < preHp;
                    if (!deadF1 && !hpChanged && !f1Used && !posChanged)
                        continue;
                    const int newLost = std::max(act.stepsLost(), f1Steps);
                    const bool nextCaptures = keepCompletedTurn0Cap || (act.captures() && !deadF1 && !f1Used);
                    if (const auto upd = CanonicalPlanActionKey::checkedFromAction(
                            actor.stockRow, nx, ny, nextCaptures, newLost, deadF1, f1Used);
                        upd.has_value())
                        act = *upd;
                }
            }
            for (std::size_t u = 0; u < m_unitCount; ++u)
            {
                if (state.actorSlotForKi[u] != NO_UNIT || m_local.units[u].enemy)
                    continue;
                const std::int32_t row = m_stockField.ourRowOf(static_cast<std::int32_t>(u));
                if (row == NO_STOCK_ROW)
                    continue;
                const bool f1Used = u < state.usedInF1.size() && state.usedInF1[u] != 0;
                const bool diedF1 = u < state.diedInF1Counter.size() && state.diedInF1Counter[u] != 0;
                const double preHp = u < state.preF1HpAfterReply.size() ? state.preF1HpAfterReply[u] : state.hpAfterReply[u];
                if (!f1Used && !diedF1 && state.hpAfterReply[u] >= preHp)
                    continue;
                const auto & known = m_knowledge.units()[u];
                const int origSteps = known.hpRounded > 0 ? known.hpRounded : UNIT_HP_STEPS;
                const bool deadF1 = state.aliveAfterReply[u] == 0 || state.hpAfterReply[u] <= 0.0;
                const int lost = deadF1
                    ? std::clamp(origSteps, 0, CanonicalPlanActionKey::MAX_STEPS_LOST)
                    : std::clamp(origSteps - ceilHpSteps(state.hpAfterReply[u]), 0, CanonicalPlanActionKey::MAX_STEPS_LOST);
                const TilePoint p = state.posAfterReply[u] != INVALID_TILE ? state.posAfterReply[u] : m_local.units[u].tile;
                const auto found = std::ranges::find_if(key, [row](const CanonicalPlanActionKey & k) { return k.row() == row; });
                if (const auto nonActKey = CanonicalPlanActionKey::checkedFromAction(
                        row, p.x, p.y, false, lost, deadF1, f1Used);
                    nonActKey.has_value())
                {
                    if (found != key.end())
                        *found = *nonActKey;
                    else
                        key.push_back(*nonActKey);
                }
            }
        }
        std::stable_sort(key.begin(), key.end());

        SeqStockCacheKey cacheKey;
        cacheKey.key = key;
        const std::size_t blockedWordsCount =
            (blocked.size() + TeamValueDetail::TEAM_BITS_PER_WORD - 1) / TeamValueDetail::TEAM_BITS_PER_WORD;
        cacheKey.blockedWords.assign(blockedWordsCount, 0ULL);
        for (std::size_t i = 0; i < blocked.size(); ++i)
        {
            if (blocked[i] != 0)
                cacheKey.blockedWords[i / TeamValueDetail::TEAM_BITS_PER_WORD] |=
                    (std::uint64_t{1} << (i % TeamValueDetail::TEAM_BITS_PER_WORD));
        }
        const std::size_t enemyBlockedWordsCount =
            (enemyBlockedCols.size() + TeamValueDetail::TEAM_BITS_PER_WORD - 1) / TeamValueDetail::TEAM_BITS_PER_WORD;
        cacheKey.enemyBlockedWords.assign(enemyBlockedWordsCount, 0ULL);
        for (std::size_t i = 0; i < enemyBlockedCols.size(); ++i)
        {
            if (enemyBlockedCols[i] != 0)
                cacheKey.enemyBlockedWords[i / TeamValueDetail::TEAM_BITS_PER_WORD] |=
                    (std::uint64_t{1} << (i % TeamValueDetail::TEAM_BITS_PER_WORD));
        }
        // Only actual removals affect enemyStockLoss. An enemy capper that fired
        // can have the same interrupted-capture status while remaining in stock.
        for (std::size_t e = 0; e < m_local.units.size(); ++e)
        {
            const auto index = static_cast<std::int32_t>(e);
            const bool alive = state.aliveAfterReply[e] != 0 && state.hpAfterReply[e] > 0.0;
            if (m_local.units[e].enemy && !alive && m_stockField.enemyRowOf(index) != NO_STOCK_ROW)
            {
                cacheKey.removedEnemyIndices.push_back(index);
            }
        }

        using SeqStockCacheEntry = StockMemoState::SeqStockCacheEntry;
        SeqStockCacheEntry localEntry;
        const SeqStockCacheEntry * entryPtr = nullptr;
        if (m_fast && m_fast->stockMemo)
        {
            if (const auto it = m_fast->stockMemo->seqStockCache.find(cacheKey);
                it != m_fast->stockMemo->seqStockCache.end())
                entryPtr = &it->second;
        }
        if (entryPtr == nullptr)
        {
            if (!m_stockTuned)
            {
                if (m_isWorkerClone && !m_allowMainThreadCallbacks)
                    m_workerNeedsMainThread = true;
                else
                    refreshStockBaseline(eval);
            }
            const ReplyStockOwned owned = m_stockContext.owned(key);
            const ReplyStockFloor fl = m_stockContext.floor(
                key, m_baselineFloor.status == ReplyStockStatus::Valid ? &m_baselineFloor : nullptr, blocked, true);
            const MilliFunds ownVal = (owned.status == ReplyStockStatus::Valid ? owned.owned : 0) +
                (fl.status == ReplyStockStatus::Valid ? fl.floor : 0);
            localEntry.hasValidFloor = (fl.status == ReplyStockStatus::Valid);
            if (localEntry.hasValidFloor)
            {
                localEntry.witnessRows = fl.witness;
                localEntry.witnessTurnByNode.assign(m_stockContext.nodeCount(), UNIFIED_UNREACHABLE_COST);
                localEntry.witnessRowByNode.assign(m_stockContext.nodeCount(), NO_STOCK_ROW);
                for (const auto & rw : fl.witness)
                {
                    int firstTurn = 0;
                    TilePoint firstTile = INVALID_TILE;
                    int lastTurn = 0;
                    TilePoint lastTile = INVALID_TILE;
                    for (const auto & st : rw.steps)
                    {
                        if (st.node < 0 || static_cast<std::size_t>(st.node) >= localEntry.witnessTurnByNode.size())
                            continue;
                        const std::size_t nIdx = static_cast<std::size_t>(st.node);
                        if (st.turn > 0 && st.turn < localEntry.witnessTurnByNode[nIdx])
                        {
                            localEntry.witnessTurnByNode[nIdx] = st.turn;
                            localEntry.witnessRowByNode[nIdx] = rw.row;
                        }
                        if (st.turn > 0 && st.turn < hDelay)
                        {
                            const TilePoint t = m_stockContext.nodeTile(nIdx);
                            if (firstTurn == 0 && t != INVALID_TILE)
                            {
                                firstTurn = st.turn;
                                firstTile = t;
                            }
                            if (st.turn >= lastTurn && t != INVALID_TILE)
                            {
                                lastTurn = st.turn;
                                lastTile = t;
                            }
                        }
                    }
                    if (firstTurn > 0 && firstTile != INVALID_TILE)
                        localEntry.rowFirstSteps.push_back({rw.row, firstTurn, firstTile, lastTurn, lastTile});
                }
                // Record Turn-0 completed captures so contested-neutral denial and strategic risk see ourTurn = 0.
                for (std::size_t nIdx = 0; nIdx < finishingNow.size() && nIdx < localEntry.witnessTurnByNode.size(); ++nIdx)
                {
                    if (finishingNow[nIdx] != 0)
                        localEntry.witnessTurnByNode[nIdx] = 0;
                }
            }
            // Conserve enemy neutral blocking: only block neutral columns our sequential witness claims before the enemy's sequential chain.
            const bool excludeOurOwnedCols = !m_static->ownCapturableProperties.empty();
            std::vector<std::int32_t> seqEnemyTurnByCol;
            StockHelper::computeSequentialEnemyStockValue(
                *this, cacheKey.removedEnemyIndices, enemyBlockedCols, excludeOurOwnedCols, hDelay, &seqEnemyTurnByCol);
            std::vector<std::uint8_t> effectiveEnemyBlocked = enemyBlockedCols;
            if (localEntry.hasValidFloor)
            {
                for (std::size_t n = 0; n < localEntry.witnessTurnByNode.size(); ++n)
                {
                    if (n >= blocked.size() || blocked[n] != 0 || m_stockContext.nodeOwner(n) != OwnerSign::Neutral)
                        continue;
                    const std::int32_t ourTurn = localEntry.witnessTurnByNode[n];
                    if (ourTurn >= UNIFIED_UNREACHABLE_COST)
                        continue;
                    const TilePoint tile = m_stockContext.nodeTile(n);
                    const std::int32_t col = tile != INVALID_TILE ? m_stockField.columnSlotAt(tile) : NO_STOCK_ROW;
                    if (col < 0 || static_cast<std::size_t>(col) >= effectiveEnemyBlocked.size())
                        continue;
                    const std::int32_t seqEnT = static_cast<std::size_t>(col) < seqEnemyTurnByCol.size()
                        ? seqEnemyTurnByCol[static_cast<std::size_t>(col)]
                        : std::numeric_limits<std::int32_t>::max();
                    const std::int32_t enemyTurn = std::min(
                        m_stockContext.enemyClaimedNeutralTurn(n, cacheKey.removedEnemyIndices), seqEnT);
                    if (ourTurn < enemyTurn)
                        effectiveEnemyBlocked[static_cast<std::size_t>(col)] = 1;
                }
            }
            // Keep OwnerSign::Ours plain-income threat strictly in computeEnemyStrategicPropertyRisk and apply 1:1 sequential enemy neutral parity.
            const MilliFunds singleEnemyVal = m_stockField.enemyStockValue(
                cacheKey.removedEnemyIndices, effectiveEnemyBlocked, excludeOurOwnedCols);
            std::vector<EnemyNeutralCommitment> seqEnemyCommitments;
            const MilliFunds seqEnemyVal = StockHelper::computeSequentialEnemyStockValue(
                *this, cacheKey.removedEnemyIndices, effectiveEnemyBlocked, excludeOurOwnedCols, hDelay,
                nullptr, excludeOurOwnedCols ? &seqEnemyCommitments : nullptr);
            const MilliFunds enemyVal = std::max(singleEnemyVal, seqEnemyVal);
            if (localEntry.hasValidFloor && excludeOurOwnedCols && enemyVal > 0)
            {
                std::vector<int> candKis;
                if (seqEnemyVal >= singleEnemyVal)
                {
                    candKis.reserve(seqEnemyCommitments.size());
                    for (const auto & c : seqEnemyCommitments)
                        candKis.push_back(c.ki);
                }
                else
                {
                    for (std::size_t e = 0; e < m_local.units.size(); ++e)
                    {
                        const auto & ep = m_local.units[e];
                        const auto eIdx = static_cast<std::int32_t>(e);
                        if (ep.present && ep.enemy && ep.capper && ep.movement > 0 &&
                            m_stockField.enemyRowOf(eIdx) != NO_STOCK_ROW &&
                            std::ranges::find(cacheKey.removedEnemyIndices, eIdx) == cacheKey.removedEnemyIndices.end())
                        {
                            candKis.push_back(eIdx);
                        }
                    }
                }
                std::vector<std::int32_t> removedPlusKi;
                removedPlusKi.reserve(cacheKey.removedEnemyIndices.size() + 1);
                for (const int ki : candKis)
                {
                    removedPlusKi = cacheKey.removedEnemyIndices;
                    removedPlusKi.push_back(ki);
                    const MilliFunds valWithout = std::max(
                        m_stockField.enemyStockValue(removedPlusKi, effectiveEnemyBlocked, excludeOurOwnedCols),
                        StockHelper::computeSequentialEnemyStockValue(
                            *this, removedPlusKi, effectiveEnemyBlocked, excludeOurOwnedCols, hDelay));
                    const MilliFunds rawForgone = std::max<MilliFunds>(0, enemyVal - valWithout);
                    if (rawForgone <= 0)
                        continue;
                    EnemyNeutralCommitment comm{};
                    comm.ki = ki;
                    comm.forgoneValue = scalePaybackToRelevanceHorizon(rawForgone, hDelay);
                    for (const auto & sc : seqEnemyCommitments)
                    {
                        if (sc.ki == ki)
                        {
                            comm.firstTile = sc.firstTile;
                            comm.firstOneTurnSwing = sc.firstOneTurnSwing;
                            comm.endTile = sc.endTile;
                            comm.finishTurn = sc.finishTurn;
                            break;
                        }
                    }
                    localEntry.enemyNeutralCommitments.push_back(comm);
                }
            }
            localEntry.effectiveEnemyBlocked = std::move(effectiveEnemyBlocked);
            const MilliFunds spawnGain = (fl.status == ReplyStockStatus::Valid && !m_properties.empty())
                ? m_stockContext.futureFactorySpawnGain(key, fl, m_properties, m_knowledge.observerId(), blocked)
                : 0;
            localEntry.baseStock = scalePaybackToRelevanceHorizon(ownVal - enemyVal, hDelay);
            localEntry.spawnGain = scalePaybackToRelevanceHorizon(spawnGain, hDelay);
            if (m_fast && m_fast->stockMemo && !m_workerNeedsMainThread)
            {
                auto [insIt, _] = m_fast->stockMemo->seqStockCache.emplace(std::move(cacheKey), std::move(localEntry));
                entryPtr = &insIt->second;
            }
            else
            {
                entryPtr = &localEntry;
            }
        }

        const SeqStockCacheEntry & entry = *entryPtr;
        m_lastStockCommitments = entry.rowFirstSteps;
        m_lastEnemyNeutralCommitments = entry.enemyNeutralCommitments;
        if (entry.hasValidFloor)
            m_lastStockWitnessTurnByNode = entry.witnessTurnByNode;
        else
            m_lastStockWitnessTurnByNode.clear();

        std::vector<std::pair<TilePoint, std::int32_t>> matchedStratTurns;
        const std::span<const std::int32_t> witTurns = entry.hasValidFloor
            ? std::span<const std::int32_t>(entry.witnessTurnByNode) : std::span<const std::int32_t>{};
        const std::span<const std::int32_t> witRows = entry.hasValidFloor
            ? std::span<const std::int32_t>(entry.witnessRowByNode) : std::span<const std::int32_t>{};
        const std::span<const SequentialRowWitness> witRowSteps = entry.hasValidFloor
            ? std::span<const SequentialRowWitness>(entry.witnessRows) : std::span<const SequentialRowWitness>{};

        const MilliFunds strategicBonus = computeStrategicCaptureBonus(
            eval, blocked, nullptr, vacateKills, deterredShooters,
            witTurns, witRows, &matchedStratTurns, witRowSteps, unstartedPokedSteps, &state);
        const int baseHStrat = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        StockHelper::appendFriendlyLoadedTransportNeutralTurns(*this, state, baseHStrat, matchedStratTurns);
        m_lastStockStratTurnByTile = matchedStratTurns;
        if (!matchedStratTurns.empty() && !m_lastEnemyNeutralCommitments.empty())
        {
            // Clear neutral opportunity cost when friendly strategic capture beats the enemy's sole neutral target.
            for (auto & cn : m_lastEnemyNeutralCommitments)
            {
                if (cn.forgoneValue <= 0 || cn.firstTile == INVALID_TILE || cn.firstTile != cn.endTile)
                    continue;
                for (const auto & [mtTile, mtTurn] : matchedStratTurns)
                {
                    if (mtTile == cn.firstTile && mtTurn <= cn.finishTurn)
                    {
                        cn.forgoneValue = 0;
                        break;
                    }
                }
            }
        }
        if (!matchedStratTurns.empty() && !m_lastStockWitnessTurnByNode.empty())
        {
            for (const auto & [mtTile, mtTurn] : matchedStratTurns)
            {
                for (std::size_t nIdx = 0; nIdx < m_lastStockWitnessTurnByNode.size(); ++nIdx)
                {
                    if (m_stockContext.nodeTile(nIdx) == mtTile)
                    {
                        m_lastStockWitnessTurnByNode[nIdx] = std::min(m_lastStockWitnessTurnByNode[nIdx], mtTurn);
                        break;
                    }
                }
            }
        }

        MilliFunds val = entry.baseStock;
        checkedAdd(val, m_static->ownedStrategicBaseline);
        const bool useProdSurplus = m_productionModel != nullptr && m_productionModel->valid() &&
            !m_productionModel->input().templates.empty();
        const MilliFunds expansionGain = (!useProdSurplus && entry.spawnGain > 0)
            ? std::max(entry.spawnGain, strategicBonus) : strategicBonus;
        checkedAdd(val, expansionGain);
        if (m_fast && entry.hasValidFloor && !m_fast->lastNodePokeExtraTurns.empty())
        {
            std::vector<std::size_t> order(witTurns.size());
            std::iota(order.begin(), order.end(), std::size_t{0});
            std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
                if (witTurns[a] != witTurns[b])
                    return witTurns[a] < witTurns[b];
                return a < b;
            });
            std::map<std::int32_t, int> rowExtraDelay;
            for (const std::size_t n : order)
            {
                if (witTurns[n] >= hDelay)
                    continue;
                const int ownExtra = n < m_fast->lastNodePokeExtraTurns.size() ? m_fast->lastNodePokeExtraTurns[n] : 0;
                const std::int32_t row = n < witRows.size() ? witRows[n] : NO_STOCK_ROW;
                const int inherited = (row != NO_STOCK_ROW) ? rowExtraDelay[row] : 0;
                const int totalExtra = ownExtra + inherited;
                if (row != NO_STOCK_ROW && ownExtra > 0)
                    rowExtraDelay[row] += ownExtra;
                if (totalExtra <= 0)
                    continue;
                const TilePoint pTile = m_stockContext.nodeTile(n);
                const MilliFunds oneTurnInc = propertyIncomeOneTurnSwingAt(pTile);
                if (oneTurnInc > 0)
                {
                    const MilliFunds delayLoss = scalePaybackToRelevanceHorizon(
                        oneTurnInc * static_cast<MilliFunds>(std::min(hDelay - witTurns[n], totalExtra)), hDelay);
                    checkedSubtract(val, delayLoss);
                }
            }
        }

        // Conserved contested-neutral race: pass cached effectiveEnemyBlocked so witness-blocked columns are never double-counted.
        if (!m_static->contestedNeutrals.empty() && entry.hasValidFloor)
        {
            const MilliFunds neutralDenial = StockHelper::computeConservedNeutralDenial(
                *this, state, witTurns, matchedStratTurns, blocked, entry.effectiveEnemyBlocked, hDelay);
            if (neutralDenial > 0)
                checkedAdd(val, neutralDenial);
        }
        return val;
    }

    MilliFunds UnifiedTeamEvaluator::computeStrategicCaptureBonus(
        const ReplyPassEvaluation & eval,
        std::span<const std::uint8_t> blocked,
        const ReplyStockFloor * floor,
        std::span<const int> vacateKills,
        std::span<const int> deterredShooters,
        std::span<const std::int32_t> cachedWitnessTurnByNode,
        std::span<const std::int32_t> cachedWitnessRowByNode,
        std::vector<std::pair<TilePoint, std::int32_t>> * matchedOwnTurnOut,
        std::span<const SequentialRowWitness> cachedWitnessRows,
        std::span<const std::uint8_t> unstartedPokedSteps,
        const PostReplyBoardState * stateOverride,
        std::vector<std::pair<int, std::pair<TilePoint, int>>> * capperRouteEndsOut) const
    {
        (void)floor;
        (void)cachedWitnessRows;
        (void)unstartedPokedSteps;
        if (matchedOwnTurnOut != nullptr)
            matchedOwnTurnOut->clear();
        if (capperRouteEndsOut != nullptr)
            capperRouteEndsOut->clear();
        if (!m_static || m_static->evalStrategicProps.empty() || m_local.width <= 0 || m_local.height <= 0)
            return 0;
        const int capPts = m_stockField.capturePointsToCapture() > 0
            ? m_stockField.capturePointsToCapture() : DEFAULT_CAP_PTS;
        const int baseHorizon = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        const PostReplyBoardState * cachedState = stateOverride;
        if (cachedState == nullptr && m_fast && m_fast->postReplyState.sourceEval == &eval &&
            vacateKills.empty() && deterredShooters.empty())
        {
            cachedState = &m_fast->postReplyState;
        }
        PostReplyBoardState localState;
        const PostReplyBoardState & state = cachedState != nullptr
            ? *cachedState
            : (localState = buildPostReplyBoardState(eval, vacateKills, deterredShooters));

        const auto enemyDefs = StockHelper::buildSideDefenders(*this, state, true);
        const auto friendlyDefs = StockHelper::buildSideDefenders(*this, state, false);
        const std::uint32_t occEnemyGen = StockHelper::storeStrategicOccupancy(*this, enemyDefs, true);
        const std::uint32_t occFriendlyGen = StockHelper::storeStrategicOccupancy(*this, friendlyDefs, false);
        const std::span<const std::uint32_t> ownStops = friendlyDefs.size() > 1
            ? std::span{m_occFriendlyGen} : std::span<const std::uint32_t>{};
        const std::span<const std::uint32_t> enemyStops = enemyDefs.size() > 1
            ? std::span{m_occEnemyGen} : std::span<const std::uint32_t>{};

        // Neutral Silo races use the same surviving units and collision rules as capture travel.
        std::vector<std::pair<TilePoint, int>> liveEnemySilos;
        StockHelper::StrategicTravelFields siloRaceFields{StockHelper::StrategicTravelContext::EnemySiloRace,
            enemyDefs, friendlyDefs, enemyStops, occEnemyGen};
        for (const auto & ep : m_static->evalStrategicProps)
        {
            if (ep.isSilo && ep.owner == OwnerSign::Neutral)
                siloRaceFields.addTarget(*this, ep.tile, m_local.width);
        }
        if (!siloRaceFields.targets.empty())
        {
            for (const TilePoint silo : siloRaceFields.targets)
            {
                int minETurn = baseHorizon;
                for (const auto & enemy : enemyDefs)
                {
                    const auto & pawn = m_local.units[static_cast<std::size_t>(enemy.ki)];
                    const auto ei = static_cast<std::size_t>(enemy.ki);
                    const bool fired = state.firedInE0[ei] != 0 && state.isDeterredShooter[ei] == 0;
                    if (!pawn.capper || pawn.movement <= 0 || fired)
                        continue;
                    const StratCapper capper{.ki = enemy.ki, .pos = enemy.pos,
                                             .move = pawn.movement, .grid = pawnTravelGrid(pawn)};
                    const int arrival = StockHelper::strategicTravelTurns(
                        *this, siloRaceFields, occFriendlyGen, m_occFriendlyGen,
                        capper, capper.pos, silo, minETurn - 1, baseHorizon - 1);
                    if (m_strategicTravelBudgetExhausted)
                        return 0;
                    minETurn = std::min(minETurn, arrival);
                }
                if (minETurn < baseHorizon)
                    liveEnemySilos.emplace_back(silo, minETurn);
            }
        }

        // Compute conserved live Silo blast swing (not using stale pre-F0 static estimates).
        MilliFunds liveSiloValue = m_static->siloLaunchValueOwn;

        std::vector<StratCapper> friendlyCappers;
        for (std::size_t ki = 0; ki < m_local.units.size(); ++ki)
        {
            const auto & fp = m_local.units[ki];
            if (!fp.present || fp.enemy || !fp.capper || state.aliveAfterReply[ki] == 0 ||
                state.isLoadBundled[ki] != 0 || state.posAfterReply[ki] == INVALID_TILE || fp.movement <= 0)
                continue;
            const auto & known = m_knowledge.units()[ki];
            const int steps = std::max(1, ceilHpSteps(state.hpAfterReply[ki]));
            const int origHp = known.hpRounded > 0 ? known.hpRounded : UNIT_HP_STEPS;
            const int origRate = known.captureRate > 0 ? known.captureRate : origHp;
            const int effRate = std::max(1, replyCaptureRate(origRate, std::max(0, origHp - steps), false, origHp));
            int row = NO_STOCK_ROW;
            int baseDelay = 0;
            TilePoint activeTile = INVALID_TILE;
            int carried = known.capturePoints;
            const int slot = state.actorSlotForKi[ki];
            if (slot != NO_UNIT)
            {
                const auto & actor = eval.actors[static_cast<std::size_t>(slot)];
                row = actor.stockRow;
                const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                if (cand.capture.has_value())
                {
                    if (cand.capture->turnsUntilOwned <= 0)
                    {
                        // Capper finishes on Turn 0 and is free to move on Turn 1 with zero carried points.
                        carried = 0;
                    }
                    else
                    {
                        baseDelay = 1;
                        activeTile = cand.destination;
                        carried = (cand.origin == cand.destination ? known.capturePoints : 0) + known.captureRate;
                    }
                }
            }
            else if (known.capturePoints > 0)
            {
                activeTile = state.posAfterReply[ki];
            }
            if (activeTile == INVALID_TILE && ki < state.usedInF1.size() && state.usedInF1[ki] != 0)
                baseDelay = std::max(baseDelay, 1);
            friendlyCappers.push_back({
                static_cast<int>(ki), row, state.posAfterReply[ki], activeTile, fp.movement,
                pawnTravelGrid(fp), state.hpAfterReply[ki], steps, origRate, origHp, carried,
                roundUpCapTurns(capPts, effRate), baseDelay, UNIFIED_UNREACHABLE_COST, false});
        }

        MilliFunds finishNowStratBonus = 0;
        std::vector<TilePoint> finishedStratTiles;
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            if (ki < 0 || static_cast<std::size_t>(ki) >= m_unitCount || actor.stepsAfterOwnActions <= 0)
                continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            if (!cand.capture.has_value() || cand.capture->turnsUntilOwned > 0)
                continue;
            for (const auto & ep : m_static->evalStrategicProps)
            {
                if (ep.tile != cand.destination || ep.owner == OwnerSign::Ours)
                    continue;
                if (std::ranges::find(finishedStratTiles, ep.tile) != finishedStratTiles.end())
                    continue;
                finishedStratTiles.push_back(ep.tile);
                if (matchedOwnTurnOut != nullptr)
                    matchedOwnTurnOut->emplace_back(ep.tile, 0);
                const MilliFunds val = StockHelper::strategicPropNetAtTurn(
                    *this, ep, false, 0, baseHorizon, liveEnemySilos, liveSiloValue, &state);
                if (val > 0)
                    checkedAdd(finishNowStratBonus, val);
            }
        }

        if (baseHorizon <= 1 || friendlyCappers.empty())
            return finishNowStratBonus;

        struct CaptureRouteEnd
        {
            TilePoint tile{INVALID_TILE};
            int finishTurn{0};
        };
        struct CaptureQuote
        {
            int finishTurn{UNIFIED_UNREACHABLE_COST};
            MilliFunds value{0};
        };
        const auto isReadyTarget = [&](const EvalStrategicProperty & ep) {
            return ep.owner != OwnerSign::Ours &&
                   std::ranges::find(finishedStratTiles, ep.tile) == finishedStratTiles.end();
        };
        StockHelper::StrategicTravelFields travelFields{StockHelper::StrategicTravelContext::OwnCapture,
            friendlyDefs, enemyDefs, ownStops, occFriendlyGen};
        bool includesSilo = false;
        for (const auto & ep : m_static->evalStrategicProps)
        {
            if (!isReadyTarget(ep))
                continue;
            travelFields.addTarget(*this, ep.tile, m_local.width);
            includesSilo = includesSilo || ep.isSilo;
        }
        const bool hasEnemyConcededMask = m_fast &&
            m_fast->overmatch.enemyConcededMask.size() == m_unitCount;
        const auto quoteCapture = [&](const StratCapper & fc, const EvalStrategicProperty & ep,
                                      const CaptureRouteEnd & routeEnd) -> CaptureQuote {
            const std::size_t cell = (ep.tile.y >= 0 && ep.tile.y < m_local.height &&
                                      ep.tile.x >= 0 && ep.tile.x < m_local.width)
                ? static_cast<std::size_t>(ep.tile.y) * static_cast<std::size_t>(m_local.width) +
                      static_cast<std::size_t>(ep.tile.x)
                : m_cellCount;
            const std::int32_t node = cell < m_static->nodeIndexByCell.size()
                ? m_static->nodeIndexByCell[cell] : -1;
            // Combat defense on strategic properties is simulated per-capper via simulateCapperFinishTurn below.
            if (node >= 0 && static_cast<std::size_t>(node) < blocked.size() &&
                (blocked[static_cast<std::size_t>(node)] & BLOCKED_NONCOMBAT_BIT) != 0)
                return {};

            int finishTurn = UNIFIED_UNREACHABLE_COST;
            const bool chained = routeEnd.tile != INVALID_TILE;
            const bool isActive = !chained && !ep.isSilo && fc.activeCapTile == ep.tile;
            int arrT = 0;
            if (isActive)
            {
                const int remPts = std::max(0, capPts - fc.carried);
                const int rate = std::max(1, replyCaptureRate(
                    fc.origRate, std::max(0, fc.origHp - fc.steps), false, fc.origHp));
                finishTurn = roundUpCapTurns(remPts, rate);
            }
            else
            {
                const TilePoint from = chained ? routeEnd.tile : fc.pos;
                const int readyTurn = chained ? routeEnd.finishTurn : fc.baseDelay;
                const int captureTurns = ep.isSilo ? 1 : fc.capTurns;
                const int travelWindow = baseHorizon - readyTurn - captureTurns;
                const int fieldWindow = baseHorizon - readyTurn - (includesSilo ? 1 : fc.capTurns);
                const int travel = StockHelper::strategicTravelTurns(
                    *this, travelFields, occEnemyGen, m_occEnemyGen, fc, from, ep.tile, travelWindow, fieldWindow);
                if (travel >= UNIFIED_UNREACHABLE_COST)
                    return {};
                arrT = readyTurn + travel;
                finishTurn = arrT + captureTurns - 1;
            }
            if (finishTurn >= baseHorizon)
                return {};
            if (!ep.isSilo)
            {
                const TerrainDefenseRule defense = m_local.defense
                    ? m_local.defense(fc.ki, ep.tile) : TerrainDefenseRule{};
                finishTurn = StockHelper::simulateCapperFinishTurn(
                    *this, enemyDefs, true, hasEnemyConcededMask, fc, ep.tile, isActive, arrT,
                    capPts, baseHorizon, defense, occFriendlyGen, m_occFriendlyGen,
                    occEnemyGen, m_occEnemyGen);
                if (finishTurn >= baseHorizon)
                    return {};
            }

            MilliFunds value = StockHelper::strategicPropNetAtTurn(
                *this, ep, false, finishTurn, baseHorizon, liveEnemySilos, liveSiloValue, &state);
            if (node >= 0 && static_cast<std::size_t>(node) < cachedWitnessTurnByNode.size())
            {
                const auto index = static_cast<std::size_t>(node);
                const int witnessTurn = cachedWitnessTurnByNode[index];
                const int witnessRow = index < cachedWitnessRowByNode.size()
                    ? cachedWitnessRowByNode[index] : NO_STOCK_ROW;
                if (witnessTurn < finishTurn && witnessRow != fc.row)
                {
                    const MilliFunds witnessValue = StockHelper::strategicPropNetAtTurn(
                        *this, ep, false, witnessTurn, baseHorizon, liveEnemySilos, liveSiloValue, &state);
                    value = std::max<MilliFunds>(0, value - witnessValue);
                }
            }
            return {finishTurn, value};
        };

        struct StratMatchArc
        {
            std::size_t capper{0};
            std::size_t target{0};
            CaptureQuote quote;
        };
        const std::size_t targetCount = m_static->evalStrategicProps.size();
        std::vector<StratMatchArc> arcs;
        for (std::size_t ti = 0; ti < targetCount; ++ti)
        {
            const auto & ep = m_static->evalStrategicProps[ti];
            if (!isReadyTarget(ep))
                continue;
            for (std::size_t fi = 0; fi < friendlyCappers.size(); ++fi)
            {
                const CaptureQuote quote = quoteCapture(friendlyCappers[fi], ep, {});
                if (m_strategicTravelBudgetExhausted)
                    return 0;
                if (quote.value > 0)
                    arcs.push_back({fi, ti, quote});
            }
        }
        if (arcs.empty())
            return finishNowStratBonus;

        std::stable_sort(arcs.begin(), arcs.end(), [](const StratMatchArc & a, const StratMatchArc & b) {
            if (a.quote.value != b.quote.value)
                return a.quote.value > b.quote.value;
            if (a.quote.finishTurn != b.quote.finishTurn)
                return a.quote.finishTurn < b.quote.finishTurn;
            return std::tuple{a.target, a.capper} < std::tuple{b.target, b.capper};
        });

        std::vector<CaptureRouteEnd> routeEnds(friendlyCappers.size());
        std::vector<std::uint8_t> propMatched(targetCount, 0);
        MilliFunds maxHqBonus = 0;
        MilliFunds nonHqBonus = 0;
        for (const auto & arc : arcs)
        {
            if (propMatched[arc.target] != 0)
                continue;
            const auto & ep = m_static->evalStrategicProps[arc.target];
            auto & routeEnd = routeEnds[arc.capper];
            const CaptureQuote quote = routeEnd.tile == INVALID_TILE
                ? arc.quote : quoteCapture(friendlyCappers[arc.capper], ep, routeEnd);
            if (m_strategicTravelBudgetExhausted)
                return 0;
            if (quote.value <= 0)
                continue;
            propMatched[arc.target] = 1;
            routeEnd = {ep.tile, quote.finishTurn};
            if (matchedOwnTurnOut != nullptr)
                matchedOwnTurnOut->emplace_back(ep.tile, quote.finishTurn);
            if (ep.isHq)
                maxHqBonus = std::max(maxHqBonus, quote.value);
            else
                checkedAdd(nonHqBonus, quote.value);
        }
        if (capperRouteEndsOut != nullptr)
        {
            for (std::size_t fi = 0; fi < friendlyCappers.size(); ++fi)
            {
                if (routeEnds[fi].tile != INVALID_TILE)
                    capperRouteEndsOut->emplace_back(friendlyCappers[fi].ki, std::pair{routeEnds[fi].tile, routeEnds[fi].finishTurn});
            }
        }
        return finishNowStratBonus + std::max(maxHqBonus, nonHqBonus);
    }

    bool UnifiedTeamEvaluator::proveHqCaptureTerminal(
        const ReplyPassEvaluation & eval,
        const PostReplyBoardState & state,
        std::span<const int> vacateKills,
        std::span<const int> deterredShooters,
        bool forEnemy) const
    {
        (void)eval;
        (void)vacateKills;
        (void)deterredShooters;
        if (!m_static || m_local.width <= 0 || m_local.height <= 0 || (!m_local.weapon && !m_local.weaponSlots))
            return true;
        const int capPts = m_stockField.capturePointsToCapture() > 0
            ? m_stockField.capturePointsToCapture() : DEFAULT_CAP_PTS;
        const int horizon = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        if (horizon <= 1)
            return true;

        const auto & ownProps = forEnemy ? m_static->enemyCapturableProperties : m_static->ownCapturableProperties;
        bool anyHq = false;
        for (const auto & p : ownProps)
        {
            if (p.isHq)
            {
                anyHq = true;
                break;
            }
        }
        if (!anyHq)
            return true;

        // Collect defenders (same side as HQ) and attackers (opponent side threatening HQ).
        const std::vector<StockHelper::StockDefUnitPair> defenders =
            StockHelper::buildSideDefenders(*this, state, forEnemy);
        const std::vector<StockHelper::StockDefUnitPair> attackerDefenders =
            StockHelper::buildSideDefenders(*this, state, !forEnemy);

        const std::uint32_t occDefGen = forEnemy ? nextOccEnemyGen() : nextOccFriendlyGen();
        const std::uint32_t occAttGen = forEnemy ? nextOccFriendlyGen() : nextOccEnemyGen();
        auto & defGenGrid = forEnemy ? m_occEnemyGen : m_occFriendlyGen;
        auto & defKiGrid = forEnemy ? m_occEnemyKi : m_occFriendlyKi;
        auto & attGenGrid = forEnemy ? m_occFriendlyGen : m_occEnemyGen;
        auto & attKiGrid = forEnemy ? m_occFriendlyKi : m_occEnemyKi;

        for (const auto & d : defenders)
        {
            const std::size_t c = static_cast<std::size_t>(d.pos.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(d.pos.x);
            defGenGrid[c] = occDefGen;
            defKiGrid[c] = d.ki;
        }
        for (const auto & a : attackerDefenders)
        {
            const std::size_t c = static_cast<std::size_t>(a.pos.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(a.pos.x);
            attGenGrid[c] = occAttGen;
            attKiGrid[c] = a.ki;
        }

        std::vector<StockCapperState> attCappers;
        for (std::size_t u = 0; u < m_local.units.size(); ++u)
        {
            const auto & up = m_local.units[u];
            if (!up.present || up.enemy == forEnemy || state.aliveAfterReply[u] == 0)
                continue;
            if (!up.enemy && state.isLoadBundled[u] != 0)
                continue;
            const double hp = state.hpAfterReply[u];
            const TilePoint pos = state.posAfterReply[u];
            if (hp <= 0.0 || pos == INVALID_TILE || up.movement <= 0)
                continue;
            // Never exclude an E0 capper from HQ terminal proof solely for firing bait; HQ capture dominates chip fire.
            if (up.capper)
            {
                const auto & known = m_knowledge.units()[u];
                const int steps = ceilHpSteps(hp);
                const int rate = replyCaptureRate(known.captureRate, std::max(0, known.hpRounded - steps), false, known.hpRounded);
                if (rate > 0)
                {
                    attCappers.push_back({
                        static_cast<int>(u), static_cast<int>(u), pos, hp, steps,
                        up.movement, pawnTravelGrid(up), known.capturePoints, rate, known.hpRounded, 0, false, false});
                }
            }
            else if (up.transportCapacity && !up.loadedCargoKis.empty())
            {
                // P0-5: enumerate ALL loaded cappers and allow reaching ANY HQ without premature break.
                for (const int cKi : up.loadedCargoKis)
                {
                    if (cKi < 0 || static_cast<std::size_t>(cKi) >= m_local.units.size())
                        continue;
                    const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
                    if (!cp.capper)
                        continue;
                    const int cSteps = ceilHpSteps(cp.realHp >= 0.0 ? cp.realHp : UNIFIED_HP_STEPS_DOUBLE);
                    const auto & knownC = m_knowledge.units()[static_cast<std::size_t>(cKi)];
                    const int cRate = replyCaptureRate(
                        knownC.captureRate, std::max(0, knownC.hpRounded - cSteps), false, knownC.hpRounded);
                    if (cRate > 0)
                    {
                        attCappers.push_back({
                            static_cast<int>(u), cKi, pos, cp.realHp >= 0.0 ? cp.realHp : UNIFIED_HP_STEPS_DOUBLE,
                            cSteps, std::max(1, cp.movement), pawnTravelGrid(cp), 0, cRate, knownC.hpRounded, 0, false, true});
                    }
                }
            }
        }
        if (attCappers.empty())
            return true;

        for (const auto & prop : ownProps)
        {
            if (!prop.isHq)
                continue;
            const std::size_t pCell = static_cast<std::size_t>(prop.tile.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(prop.tile.x);
            if (defGenGrid[pCell] == occDefGen)
                continue;
            const StockCapperState * bestThreat = nullptr;
            bool immediateFinish = false;
            for (const auto & ac : attCappers)
            {
                if (!ac.fromLoadedTransport && ac.pos == prop.tile && ac.carried > 0 && ac.carried + ac.capRate >= capPts)
                {
                    bestThreat = &ac;
                    immediateFinish = true;
                    break;
                }
                const int startPts = (!ac.fromLoadedTransport && ac.pos == prop.tile) ? ac.carried : 0;
                const int availTurns = ac.fromLoadedTransport ? std::max(1, horizon - 2) : std::max(1, horizon - 1);
                if (startPts + ac.capRate * availTurns < capPts)
                    continue;
                if (ac.pos != prop.tile && !StockHelper::canEnemyThreatReachGoal(*this, ac, prop.tile, occDefGen))
                    continue;
                if (bestThreat == nullptr || (!ac.fromLoadedTransport && bestThreat->fromLoadedTransport) ||
                    (ac.fromLoadedTransport == bestThreat->fromLoadedTransport && ac.capRate > bestThreat->capRate))
                {
                    bestThreat = &ac;
                }
            }
            if (bestThreat == nullptr)
                continue;
            if (immediateFinish)
                return false;

            const TerrainDefenseRule hqDef = m_local.defense ? m_local.defense(bestThreat->capperKi, prop.tile) : TerrainDefenseRule{};
            const int startPts = (!bestThreat->fromLoadedTransport && bestThreat->pos == prop.tile) ? bestThreat->carried : 0;
            const int initProgress = (bestThreat->fromLoadedTransport && bestThreat->pos == prop.tile) ? 0 : bestThreat->capRate;
            const int followTurns = std::max(1, horizon - 2);
            const int maxFollow = (bestThreat->fromLoadedTransport && bestThreat->pos != prop.tile)
                ? std::max(1, followTurns - 1) : followTurns;

            std::vector<std::uint8_t> blockerDirMasks;
            for (const auto & ad : attackerDefenders)
            {
                if (ad.firedE0 || ad.ki == bestThreat->ki || ad.moveBudget <= 0)
                    continue;
                std::uint8_t mask = 0;
                for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ADJACENT_DIRECTION_COUNT); ++dirIdx)
                {
                    const StepVector sv = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                    const TilePoint adj{prop.tile.x + sv.dx, prop.tile.y + sv.dy};
                    if (adj.x < 0 || adj.x >= m_local.width || adj.y < 0 || adj.y >= m_local.height)
                        continue;
                    const std::size_t aCell = static_cast<std::size_t>(adj.y) * static_cast<std::size_t>(m_local.width) +
                        static_cast<std::size_t>(adj.x);
                    if (defGenGrid[aCell] == occDefGen || attGenGrid[aCell] == occAttGen)
                        continue;
                    if (canMoverReachFiringSquare(ad.ki, ad.pos, adj, ad.moveBudget, occDefGen, INVALID_TILE, defGenGrid, defKiGrid))
                        mask |= static_cast<std::uint8_t>(1u << dirIdx);
                }
                if (mask != 0)
                    blockerDirMasks.push_back(mask);
            }

            std::uint8_t allRelevantAdj = 0;
            struct HqResponder
            {
                std::size_t di{0};
                double baseDmg{0.0};
                std::uint8_t adjMask{0};
                bool ranged{false};
            };
            std::vector<HqResponder> respList;
            for (std::size_t di = 0; di < defenders.size(); ++di)
            {
                const auto & def = defenders[di];
                const double baseD = maxWeaponBaseDamage(def.ki, bestThreat->capperKi, def.minR);
                if (baseD <= 0.0)
                    continue;
                std::uint8_t aMask = 0;
                const bool ranged = def.maxR > 1;
                if (ranged)
                {
                    if (!canMoverReachAttackOccupied(def.ki, def.pos, prop.tile, def.moveBudget, def.minR, def.maxR,
                                                     occAttGen, prop.tile, attGenGrid, attKiGrid))
                        continue;
                }
                else
                {
                    for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ADJACENT_DIRECTION_COUNT); ++dirIdx)
                    {
                        const StepVector sv = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                        const TilePoint adj{prop.tile.x + sv.dx, prop.tile.y + sv.dy};
                        if (adj.x < 0 || adj.x >= m_local.width || adj.y < 0 || adj.y >= m_local.height)
                            continue;
                        if (canMoverReachFiringSquare(def.ki, def.pos, adj, def.moveBudget, occAttGen, prop.tile, attGenGrid, attKiGrid))
                            aMask |= static_cast<std::uint8_t>(1u << dirIdx);
                    }
                    if (aMask == 0)
                        continue;
                    allRelevantAdj |= aMask;
                }
                respList.push_back({di, baseD, aMask, ranged});
            }

            std::vector<int> matchBlocker(blockerDirMasks.size(), -1);
            std::vector<std::uint8_t> seen(blockerDirMasks.size(), 0);
            for (int sub = 0; sub < ADJACENT_SUBSET_MASK_COUNT; ++sub)
            {
                const std::uint8_t subMask = static_cast<std::uint8_t>(sub);
                if ((subMask & allRelevantAdj) != subMask)
                    continue;
                if (subMask != 0)
                {
                    std::array<std::uint8_t, ADJACENT_DIRECTION_COUNT> bits{};
                    std::size_t bitCount = 0;
                    for (std::uint8_t d = 0; d < static_cast<std::uint8_t>(ADJACENT_DIRECTION_COUNT); ++d)
                    {
                        if ((subMask & static_cast<std::uint8_t>(1u << d)) != 0)
                            bits[bitCount++] = d;
                    }
                    if (bitCount > blockerDirMasks.size())
                        continue;
                    std::fill(matchBlocker.begin(), matchBlocker.end(), -1);
                    bool matchedAll = true;
                    for (std::size_t bi = 0; bi < bitCount; ++bi)
                    {
                        std::fill(seen.begin(), seen.end(), 0);
                        if (!StockHelper::canCoverHqBlockerSubset(blockerDirMasks, bits, bitCount, matchBlocker, seen, bi))
                        {
                            matchedAll = false;
                            break;
                        }
                    }
                    if (!matchedAll)
                        continue;
                }
                double remHp = bestThreat->realHp;
                std::uint8_t usedAdj = subMask;
                bool prevented = false;
                std::vector<StockHelper::SpentHqResponder> spentStates;
                spentStates.reserve(respList.size());
                for (const auto & r : respList)
                {
                    TilePoint chosenAdj = INVALID_TILE;
                    if (!r.ranged)
                    {
                        const std::uint8_t freeM = static_cast<std::uint8_t>(r.adjMask & ~usedAdj);
                        if (freeM == 0)
                            continue;
                        for (std::uint8_t d = 0; d < static_cast<std::uint8_t>(ADJACENT_DIRECTION_COUNT); ++d)
                        {
                            if ((freeM & static_cast<std::uint8_t>(1u << d)) != 0)
                            {
                                usedAdj |= static_cast<std::uint8_t>(1u << d);
                                const StepVector sv = entryStep(ENTRY_DIRECTIONS[d]);
                                chosenAdj = TilePoint{prop.tile.x + sv.dx, prop.tile.y + sv.dy};
                                break;
                            }
                        }
                    }
                    const auto & def = defenders[r.di];
                    const double rawH = terrainReducedDamage(hqDef, r.baseDmg, def.hp, ceilHpSteps(remHp));
                    const double h = engineShotDamage(rawH);
                    if (h <= 0.0)
                        continue;
                    const double nextRemHp = engineHpAfterReply(remHp, h);
                    double frAfterHp = def.hp;
                    const int fireDist = r.ranged
                        ? std::clamp(manhattanDistance(def.pos, prop.tile), def.minR, def.maxR) : 1;
                    const double eCtrBase = unitCanCounterAtDistance(bestThreat->capperKi, fireDist)
                        ? maxWeaponBaseDamage(bestThreat->capperKi, def.ki, fireDist) : 0.0;
                    const TilePoint frDefTile = (!r.ranged && chosenAdj != INVALID_TILE) ? chosenAdj : def.pos;
                    const TerrainDefenseRule frDef = m_local.defense ? m_local.defense(def.ki, frDefTile) : TerrainDefenseRule{};
                    if (nextRemHp > 0.0 && eCtrBase > 0.0)
                    {
                        const double rawC = sameActionCounterDamage(frDef, eCtrBase, remHp, rawH, ceilHpSteps(def.hp));
                        frAfterHp = engineHpAfterReply(def.hp, engineShotDamage(rawC));
                    }
                    double hqDefBase = 0.0;
                    double hqDefHp = 0.0;
                    if (frAfterHp > 0.0)
                    {
                        double bestThreatScore = 0.0;
                        for (const auto & ad : attackerDefenders)
                        {
                            if (ad.ki == bestThreat->ki || ad.hp <= 0.0)
                                continue;
                            const double adB = maxWeaponBaseDamage(ad.ki, def.ki, ad.minR);
                            if (adB <= 0.0)
                                continue;
                            if (!canMoverReachAttackOccupied(
                                    ad.ki, ad.pos, frDefTile, ad.moveBudget, ad.minR, ad.maxR,
                                    occDefGen, INVALID_TILE, defGenGrid, defKiGrid))
                                continue;
                            if (adB * ad.hp > bestThreatScore)
                            {
                                bestThreatScore = adB * ad.hp;
                                hqDefBase = adB;
                                hqDefHp = ad.hp;
                            }
                        }
                    }
                    remHp = nextRemHp;
                    spentStates.push_back({frAfterHp, r.baseDmg, eCtrBase, frDef, r.ranged, hqDefBase, hqDefHp});
                    if (StockHelper::multiTurnHqCapturePrevented(
                            hqDef, startPts, initProgress, capPts, maxFollow,
                            bestThreat->capRate, bestThreat->steps, remHp, spentStates))
                    {
                        prevented = true;
                        break;
                    }
                }
                if (!prevented)
                    return false;
            }
        }
        return true;
    }

    UnifiedTeamEvaluator::UnstoppableHqMate UnifiedTeamEvaluator::proveUnstoppableHqMate(
        const ReplyPassEvaluation & eval,
        const PostReplyBoardState & state) const
    {
        if (!m_static || !m_local.hqVictoryRuleActive || m_local.width <= 0 || m_local.height <= 0)
            return {};
        const int capPts = m_stockField.capturePointsToCapture() > 0
            ? m_stockField.capturePointsToCapture() : DEFAULT_CAP_PTS;
        const int baseHorizon = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        if (baseHorizon <= 1)
            return {};

        const int ownMateTurn = StockHelper::proveSideUnstoppableHqMateTurn(
            *this, eval, state, m_local.winningEnemyHqs, false, capPts, baseHorizon);
        if (m_strategicTravelBudgetExhausted)
            return {};
        const int enemyMateTurn = StockHelper::proveSideUnstoppableHqMateTurn(
            *this, eval, state, m_local.losingOwnHqs, true, capPts, baseHorizon);
        if (m_strategicTravelBudgetExhausted)
            return {};
        if (ownMateTurn < baseHorizon && (enemyMateTurn >= baseHorizon || ownMateTurn <= enemyMateTurn))
            return {TerminalClass::ForcedWin, -ownMateTurn};
        if (enemyMateTurn < baseHorizon)
            return {TerminalClass::ForcedLoss, enemyMateTurn};
        return {};
    }

    std::pair<bool, MilliFunds> UnifiedTeamEvaluator::computeEnemyStrategicPropertyRisk(
        const ReplyPassEvaluation & eval,
        const PostReplyBoardState & state,
        std::span<const int> vacateKills,
        MilliFunds * enemyDenialTelemetryOut,
        std::optional<bool> precomputedHqSafe) const
    {
        if (enemyDenialTelemetryOut != nullptr)
            *enemyDenialTelemetryOut = 0;
        const std::vector<int> deterredPlaceholder;
        const bool hqSafe = precomputedHqSafe.has_value()
            ? *precomputedHqSafe
            : proveHqCaptureTerminal(eval, state, vacateKills, deterredPlaceholder, false);
        if (!m_static || m_local.width <= 0 || m_local.height <= 0)
            return {hqSafe, 0};
        const int capPts = m_stockField.capturePointsToCapture() > 0
            ? m_stockField.capturePointsToCapture() : DEFAULT_CAP_PTS;
        const int baseHorizon = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        if (baseHorizon <= 1)
            return {hqSafe, 0};

        const bool hasConcededMask = m_fast &&
            m_fast->overmatch.friendlyConcededMask.size() == m_unitCount;
        StockMemoState * localStock = m_fast ? m_fast->stockMemo.get() : nullptr;
        std::vector<StockDefUnitPair> localFriendlyDefs;
        std::vector<StockDefUnitPair> localEnemyDefs;
        std::vector<StratCapper> localEnemyCappers;
        auto & friendlyDefs = localStock != nullptr ? localStock->stratFriendlyDefs : localFriendlyDefs;
        auto & enemyDefs = localStock != nullptr ? localStock->stratEnemyDefs : localEnemyDefs;
        auto & enemyCappers = localStock != nullptr ? localStock->stratEnemyCappers : localEnemyCappers;
        StockHelper::buildSideDefendersInto(*this, state, false, friendlyDefs);
        StockHelper::buildSideDefendersInto(*this, state, true, enemyDefs);
        const std::uint32_t occFriendlyGen = StockHelper::storeStrategicOccupancy(*this, friendlyDefs, false);
        const std::uint32_t occEnemyGen = StockHelper::storeStrategicOccupancy(*this, enemyDefs, true);
        const std::span<const std::uint32_t> enemyStops = enemyDefs.size() > 1
            ? std::span{m_occEnemyGen} : std::span<const std::uint32_t>{};

        enemyCappers.clear();
        for (std::size_t e = 0; e < m_local.units.size(); ++e)
        {
            const auto & ep = m_local.units[e];
            if (!ep.present || !ep.enemy || state.aliveAfterReply[e] == 0 || state.posAfterReply[e] == INVALID_TILE)
                continue;
            const bool fired = state.firedInE0[e] != 0 && state.isDeterredShooter[e] == 0;
            if (ep.capper)
            {
                if (ep.movement <= 0)
                    continue;
                const auto & known = m_knowledge.units()[e];
                const int steps = std::max(1, ceilHpSteps(state.hpAfterReply[e]));
                const int origHp = known.hpRounded > 0 ? known.hpRounded : UNIT_HP_STEPS;
                const int origRate = known.captureRate > 0 ? known.captureRate : origHp;
                const int effRate = std::max(1, replyCaptureRate(origRate, std::max(0, origHp - steps), false, origHp));
                const int eF1Busy = (e < state.usedInF1.size() && state.usedInF1[e] != 0) ? 1 : 0;
                const int eBaseDelay = (known.capturePoints <= 0 && eF1Busy != 0) ? 1 : 0;
                enemyCappers.push_back({
                    static_cast<int>(e), NO_STOCK_ROW, state.posAfterReply[e],
                    known.capturePoints > 0 ? state.posAfterReply[e] : INVALID_TILE,
                    ep.movement, pawnTravelGrid(ep), state.hpAfterReply[e], steps, origRate, origHp,
                    known.capturePoints, roundUpCapTurns(capPts, effRate), eBaseDelay, UNIFIED_UNREACHABLE_COST, false, fired});
            }
            else if (ep.transportCapacity && !ep.loadedCargoKis.empty())
            {
                // Skip enemy transports already priced in computeTransportContinuationValue to prevent 2x double-count.
                const bool pricedByFerry = std::ranges::any_of(
                    m_static->friendlyTransports,
                    [e](const FriendlyTransportPlanInfo & info) { return info.trKi == static_cast<int>(e); });
                if (pricedByFerry)
                    continue;
                for (const int cKi : ep.loadedCargoKis)
                {
                    if (cKi < 0 || static_cast<std::size_t>(cKi) >= m_local.units.size())
                        continue;
                    const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
                    if (!cp.capper)
                        continue;
                    const auto & knownC = m_knowledge.units()[static_cast<std::size_t>(cKi)];
                    const double cHp = cp.realHp >= 0.0 ? cp.realHp : UNIFIED_HP_STEPS_DOUBLE;
                    const int cSteps = ceilHpSteps(cHp);
                    const int origHp = knownC.hpRounded > 0 ? knownC.hpRounded : UNIT_HP_STEPS;
                    const int origRate = knownC.captureRate > 0 ? knownC.captureRate : origHp;
                    const int cRate = std::max(1, replyCaptureRate(origRate, std::max(0, origHp - cSteps), false, origHp));
                    enemyCappers.push_back({
                        static_cast<int>(e), NO_STOCK_ROW, state.posAfterReply[e], INVALID_TILE,
                        std::max(1, cp.movement), pawnTravelGrid(cp), cHp,
                        cSteps, origRate, origHp, 0, roundUpCapTurns(capPts, cRate), 0, UNIFIED_UNREACHABLE_COST, true, false, cKi});
                }
            }
        }

        // WAVE1-TEST-SHIM: populate score.enemyDenial from F0 killed/wounded enemy capture interruption without altering ledger.
        if (enemyDenialTelemetryOut != nullptr)
        {
            MilliFunds denialSum = 0;
            for (std::size_t e = 0; e < m_local.units.size(); ++e)
            {
                const auto & ep = m_local.units[e];
                if (!ep.present || !ep.enemy || !ep.capper || e >= m_knowledge.units().size())
                    continue;
                const auto & known = m_knowledge.units()[e];
                const double baseHpE = ep.realHp >= 0.0 ? ep.realHp : static_cast<double>(std::max(1, known.hpRounded));
                const bool preAlive = e < state.preF1AliveAfterReply.size()
                    ? (state.preF1AliveAfterReply[e] != 0)
                    : (state.aliveAfterReply[e] != 0);
                const double preHp = e < state.preF1HpAfterReply.size()
                    ? state.preF1HpAfterReply[e]
                    : state.hpAfterReply[e];
                const double postHpE = preAlive ? preHp : 0.0;
                if (postHpE >= baseHpE)
                    continue;
                const int origHp = known.hpRounded > 0 ? known.hpRounded : UNIT_HP_STEPS;
                const int origRate = known.captureRate > 0 ? known.captureRate : origHp;
                const int baseFin = known.capturePoints > 0
                    ? roundUpCapTurns(std::max(0, capPts - known.capturePoints), origRate) : baseHorizon;
                int postFin = baseHorizon;
                if (postHpE > 0.0)
                {
                    const int pSteps = std::max(1, ceilHpSteps(postHpE));
                    const int pRate = std::max(1, replyCaptureRate(origRate, std::max(0, origHp - pSteps), false, origHp));
                    postFin = known.capturePoints > 0
                        ? roundUpCapTurns(std::max(0, capPts - known.capturePoints), pRate) : baseHorizon;
                }
                if (baseFin < baseHorizon && postFin > baseFin)
                {
                    const std::vector<std::pair<TilePoint, int>> noSilos;
                    for (const auto & stratProp : m_static->evalStrategicProps)
                    {
                        if (stratProp.tile == ep.tile && stratProp.owner == OwnerSign::Ours)
                        {
                            const MilliFunds vBefore = StockHelper::strategicPropNetAtTurn(
                                *this, stratProp, true, baseFin, baseHorizon, noSilos, 0, &state);
                            const MilliFunds vAfter = postFin < baseHorizon
                                ? StockHelper::strategicPropNetAtTurn(
                                      *this, stratProp, true, postFin, baseHorizon, noSilos, 0, &state)
                                : 0;
                            checkedAdd(denialSum, std::max<MilliFunds>(0, vBefore - vAfter));
                        }
                    }
                    const MilliFunds plainInc = propertyIncomeOneTurnSwingAt(ep.tile);
                    if (plainInc > 0)
                    {
                        const MilliFunds dPlain = scalePaybackToRelevanceHorizon(
                            plainInc * static_cast<MilliFunds>(std::min(baseHorizon, postFin) - baseFin), baseHorizon);
                        checkedAdd(denialSum, dPlain);
                    }
                }
            }
            *enemyDenialTelemetryOut = denialSum;
        }
        if (enemyCappers.empty())
            return {hqSafe, 0};

        std::vector<TilePoint> localCoveredHqTiles;
        auto & coveredHqTiles = localStock != nullptr ? localStock->stratCoveredHqTiles : localCoveredHqTiles;
        coveredHqTiles.clear();
        StockHelper::StrategicTravelFields travelFields{StockHelper::StrategicTravelContext::EnemyCapture,
            enemyDefs, friendlyDefs, enemyStops, occEnemyGen};
        std::vector<StockHelper::EnemyRiskTarget> localRiskTargets;
        auto & riskTargets = localStock != nullptr ? localStock->stratRiskTargets : localRiskTargets;
        riskTargets.clear();
        riskTargets.reserve(m_static->evalStrategicProps.size() + m_static->ownCapturableProperties.size());
        for (std::size_t epi = 0; epi < m_static->evalStrategicProps.size(); ++epi)
        {
            const auto & ep = m_static->evalStrategicProps[epi];
            if (ep.owner == OwnerSign::Enemy)
                continue;
            travelFields.addTarget(*this, ep.tile, m_local.width);
            if (ep.owner == OwnerSign::Ours && ep.isHq)
                coveredHqTiles.push_back(ep.tile);
            int ourBestTurn = baseHorizon;
            if (ep.owner == OwnerSign::Neutral)
            {
                for (const auto & [mtTile, mtTurn] : m_lastStockStratTurnByTile)
                {
                    if (mtTile == ep.tile && mtTurn < ourBestTurn)
                        ourBestTurn = mtTurn;
                }
                for (std::size_t nIdx = 0; nIdx < m_lastStockWitnessTurnByNode.size(); ++nIdx)
                {
                    if (m_stockContext.nodeTile(nIdx) == ep.tile && m_lastStockWitnessTurnByNode[nIdx] < ourBestTurn)
                        ourBestTurn = m_lastStockWitnessTurnByNode[nIdx];
                }
            }
            riskTargets.push_back({
                ep.tile, ep.owner, ep.isHq, ep.isSilo, static_cast<int>(epi), 0, ourBestTurn});
        }
        for (const auto & ownProp : m_static->ownCapturableProperties)
        {
            if (std::ranges::find(coveredHqTiles, ownProp.tile) != coveredHqTiles.end())
                continue;
            const MilliFunds oneTurn = std::max<MilliFunds>(0, -incomeSwing(ownProp.income, 1, OwnerSign::Ours, OwnerSign::Enemy));
            if (oneTurn <= 0)
                continue;
            travelFields.addTarget(*this, ownProp.tile, m_local.width);
            // Merge plain income onto any matching non-HQ strategic target so one capture claims both without cloning.
            auto existing = std::ranges::find_if(riskTargets, [&](const StockHelper::EnemyRiskTarget & t) {
                return t.tile == ownProp.tile && t.owner == OwnerSign::Ours && !t.isHq;
            });
            if (existing != riskTargets.end())
                checkedAdd(existing->plainOneTurn, oneTurn);
            else
                riskTargets.push_back({ownProp.tile, OwnerSign::Ours, ownProp.isHq, false, NO_UNIT, oneTurn, baseHorizon});
        }
        std::vector<EnemyNeutralCommitment> localCapperNeutral;
        auto & capperNeutral = localStock != nullptr ? localStock->stratCapperNeutral : localCapperNeutral;
        capperNeutral.assign(enemyCappers.size(), EnemyNeutralCommitment{});
        if (!m_lastEnemyNeutralCommitments.empty())
        {
            for (std::size_t ei = 0; ei < enemyCappers.size(); ++ei)
            {
                if (enemyCappers[ei].fromLoadedTransport)
                    continue;
                for (const auto & cn : m_lastEnemyNeutralCommitments)
                {
                    if (cn.ki == enemyCappers[ei].ki)
                    {
                        capperNeutral[ei] = cn;
                        break;
                    }
                }
            }
        }
        const StockMemoState * masterStock =
            (m_isWorkerClone && m_masterOwner != nullptr && m_masterOwner->m_fast)
                ? m_masterOwner->m_fast->stockMemo.get()
                : nullptr;
        StockMemoState::EnemyStratRiskKey localRiskKey;
        auto & riskKey = localStock != nullptr ? localStock->stratRiskKeyScratch : localRiskKey;
        riskKey.words.clear();
        riskKey.hash = 0;
        const bool canMemoRisk = (masterStock != nullptr || localStock != nullptr) && !m_strategicTravelBudgetExhausted;
        if (canMemoRisk)
        {
            constexpr std::size_t RISK_KEY_HEADER_WORDS = 4;
            constexpr std::size_t RISK_KEY_WORDS_PER_FDEF = 8;
            constexpr std::size_t RISK_KEY_WORDS_PER_EDEF = 2;
            constexpr std::size_t RISK_KEY_WORDS_PER_CAP = 12;
            riskKey.words.reserve(
                RISK_KEY_HEADER_WORDS +
                friendlyDefs.size() * RISK_KEY_WORDS_PER_FDEF +
                enemyDefs.size() * RISK_KEY_WORDS_PER_EDEF +
                enemyCappers.size() * RISK_KEY_WORDS_PER_CAP +
                riskTargets.size());
            auto pushW = [&](std::uint64_t w) {
                riskKey.words.push_back(w);
                riskKey.hash = hashCombine(riskKey.hash, static_cast<std::size_t>(w));
            };
            const auto pairW = [](std::int32_t a, std::int32_t b) {
                return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(a)) << HALF_WORD_BITS) |
                    static_cast<std::uint32_t>(b);
            };
            pushW(pairW(baseHorizon, capPts));
            pushW(pairW(hasConcededMask ? 1 : 0, static_cast<std::int32_t>(friendlyDefs.size())));
            pushW(pairW(static_cast<std::int32_t>(enemyDefs.size()), static_cast<std::int32_t>(enemyCappers.size())));
            pushW(static_cast<std::uint64_t>(riskTargets.size()));
            for (const auto & fd : friendlyDefs)
            {
                pushW(pairW(fd.ki, fd.moveBudget));
                pushW(pairW(fd.pos.x, fd.pos.y));
                pushW(std::bit_cast<std::uint64_t>(fd.hp == 0.0 ? 0.0 : fd.hp));
                if (hasConcededMask && fd.ki >= 0)
                {
                    const auto idx = static_cast<std::size_t>(fd.ki);
                    const auto & ov = m_fast->overmatch;
                    const int ovT = idx < ov.friendlyOvermatchTurn.size() ? ov.friendlyOvermatchTurn[idx] : baseHorizon;
                    const int cT = idx < ov.friendlyCausalTurn.size() ? ov.friendlyCausalTurn[idx] : baseHorizon;
                    const MilliFunds oL = idx < ov.friendlyOvermatchLoss.size() ? ov.friendlyOvermatchLoss[idx] : 0;
                    const double f1H = idx < ov.friendlyPostF1Hp.size() ? ov.friendlyPostF1Hp[idx] : fd.hp;
                    const double cH = idx < ov.friendlyCausalPostHp.size() ? ov.friendlyCausalPostHp[idx] : fd.hp;
                    const bool ovActive = (oL > 0 || f1H < fd.hp || cH < fd.hp);
                    if (ovActive)
                    {
                        pushW(pairW(1, ovT));
                        pushW(static_cast<std::uint64_t>(oL));
                        pushW(std::bit_cast<std::uint64_t>(f1H == 0.0 ? 0.0 : f1H));
                        pushW(std::bit_cast<std::uint64_t>(cH == 0.0 ? 0.0 : cH));
                        pushW(static_cast<std::uint64_t>(static_cast<std::uint32_t>(cT)));
                    }
                    else
                    {
                        pushW(0);
                    }
                }
                else
                {
                    pushW(0);
                }
            }
            for (const auto & ed : enemyDefs)
            {
                pushW(pairW(ed.ki, ed.pos.x));
                pushW(static_cast<std::uint64_t>(static_cast<std::uint32_t>(ed.pos.y)));
            }
            for (std::size_t ei = 0; ei < enemyCappers.size(); ++ei)
            {
                const auto & ec = enemyCappers[ei];
                pushW(pairW(ec.ki, ec.cargoKi));
                pushW(pairW(ec.pos.x, ec.pos.y));
                pushW(pairW(ec.activeCapTile.x, ec.activeCapTile.y));
                pushW(std::bit_cast<std::uint64_t>(ec.hp == 0.0 ? 0.0 : ec.hp));
                pushW(pairW(ec.steps, ec.carried));
                const std::int32_t flags = (ec.fromLoadedTransport ? 1 : 0) | (ec.firedInE0 ? 2 : 0);
                pushW(pairW(ec.baseDelay, flags));
                pushW(static_cast<std::uint64_t>(static_cast<std::uint32_t>(ec.capTurns)));
                const auto & cn = capperNeutral[ei];
                pushW(static_cast<std::uint64_t>(cn.forgoneValue));
                if (cn.forgoneValue > 0)
                {
                    pushW(pairW(cn.firstTile.x, cn.firstTile.y));
                    pushW(static_cast<std::uint64_t>(cn.firstOneTurnSwing));
                    pushW(pairW(cn.endTile.x, cn.endTile.y));
                    pushW(static_cast<std::uint64_t>(static_cast<std::uint32_t>(cn.finishTurn)));
                }
            }
            for (const auto & rt : riskTargets)
            {
                pushW(static_cast<std::uint64_t>(static_cast<std::uint32_t>(rt.neutralOurBestTurn)));
                // Hash surviving HQ cascade per turn so cold==warm holds as unit losses/overmatch change HQ value.
                if (rt.isHq)
                {
                    for (int t = 0; t < baseHorizon; ++t)
                        pushW(static_cast<std::uint64_t>(survivingHqCascadeValue(rt.tile, t, baseHorizon, state)));
                }
            }
            const StockMemoState::EnemyStratRiskVal * riskHit = nullptr;
            if (masterStock != nullptr)
            {
                if (const auto it = masterStock->enemyStratRiskCache.find(riskKey);
                    it != masterStock->enemyStratRiskCache.end())
                    riskHit = &it->second;
            }
            if (riskHit == nullptr && localStock != nullptr)
            {
                if (const auto it = localStock->enemyStratRiskCache.find(riskKey);
                    it != localStock->enemyStratRiskCache.end())
                    riskHit = &it->second;
            }
            if (riskHit != nullptr && m_work > riskHit->chargedWork)
            {
                m_work -= riskHit->chargedWork;
                return {hqSafe, riskHit->risk};
            }
        }
        const auto riskStartWork = m_work;
        const MilliFunds totalRisk = StockHelper::solveConservedEnemyStrategicRisk(
            *this, state, friendlyDefs, enemyCappers, capperNeutral, travelFields, occFriendlyGen, occEnemyGen, hasConcededMask,
            capPts, baseHorizon, riskTargets);
        if (canMemoRisk && localStock != nullptr && !m_strategicTravelBudgetExhausted && !m_workerNeedsMainThread)
        {
            if (m_isWorkerClone && localStock->enemyStratRiskCache.size() >= StockMemoState::WORKER_RISK_CACHE_MAX_ENTRIES)
                localStock->enemyStratRiskCache.clear();
            const StockMemoState::EnemyStratRiskVal val{totalRisk, riskStartWork - m_work};
            if (m_isWorkerClone)
                localStock->deltaEnemyStratRisk.emplace_back(riskKey, val);
            localStock->enemyStratRiskCache.emplace(riskKey, val);
        }
        return {hqSafe, totalRisk};
    }

    MilliFunds UnifiedTeamEvaluator::computeSideRepairAndFuelValue(
        const ReplyPassEvaluation & eval,
        const PostReplyBoardState & state,
        bool forEnemy) const
    {
        if (!m_static)
            return 0;
        const int horizon = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        const auto & repairSites = forEnemy ? m_static->enemyRepairSites : m_static->friendlyRepairSites;

        std::vector<SupportActionInfo> supportAllActions;
        std::vector<SupportActionInfo> supportSingleActions;
        std::vector<std::pair<int, TilePoint>> autoRationUnits;
        std::vector<CapturingRepairPad> capturingPads;
        std::vector<int> actorMoveFuel(m_unitCount, 0);
        std::vector<std::uint8_t> actorUnstealthedChoice(m_unitCount, 0);

        const int capPtsRepair = m_stockField.capturePointsToCapture() > 0
            ? m_stockField.capturePointsToCapture() : DEFAULT_CAP_PTS;
        const auto propRawIncomeAt = [&](TilePoint t) -> MilliFunds {
            for (const auto & p : m_properties)
            {
                if (p.x == t.x && p.y == t.y)
                    return toMilliFunds(std::max<qint32>(0, std::max(p.incomePerTurn, p.rawIncomePerTurn)));
            }
            return 0;
        };
        const bool anyProductionOnMap = (m_productionModel != nullptr && m_productionModel->valid() &&
            !m_productionModel->input().sites.empty()) ||
            std::ranges::any_of(m_properties, [](const PropertyFacts & p) { return p.canProduce; });
        MilliFunds sideOwnedIncome = 0;
        for (const auto & p : m_properties)
        {
            const Relation rel = m_knowledge.relation(p.ownerId);
            const bool ownedBySide = forEnemy
                ? (rel == Relation::Enemy)
                : (rel == Relation::Own || rel == Relation::Allied);
            if (ownedBySide)
                checkedAdd(sideOwnedIncome, toMilliFunds(std::max<qint32>(0, std::max(p.incomePerTurn, p.rawIncomePerTurn))));
        }
        std::vector<TilePoint> ownTurn0CapTiles;
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            if (ki < 0 || static_cast<std::size_t>(ki) >= m_unitCount)
                continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            if (cand.capture.has_value() && cand.capture->turnsUntilOwned <= 0 &&
                actor.stepsAfterOwnActions > 0)
            {
                ownTurn0CapTiles.push_back(cand.destination);
                for (const auto & p : m_properties)
                {
                    if (p.x == cand.destination.x && p.y == cand.destination.y)
                    {
                        const MilliFunds pInc = toMilliFunds(std::max<qint32>(0, std::max(p.incomePerTurn, p.rawIncomePerTurn)));
                        const Relation rel = m_knowledge.relation(p.ownerId);
                        if (!forEnemy && rel != Relation::Own && rel != Relation::Allied)
                            checkedAdd(sideOwnedIncome, pInc);
                        else if (forEnemy && rel == Relation::Enemy)
                            sideOwnedIncome = std::max<MilliFunds>(0, sideOwnedIncome - pInc);
                        break;
                    }
                }
            }
        }
        if (!forEnemy)
        {
            for (const auto & actor : eval.actors)
            {
                const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const int ki = member.knowledgeUnitIndex;
                if (ki < 0 || static_cast<std::size_t>(ki) >= m_unitCount)
                    continue;
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                actorMoveFuel[static_cast<std::size_t>(ki)] = cand.source.movementFuelCost >= 0
                    ? cand.source.movementFuelCost : std::max(0, cand.source.movementCost);
                if (cand.source.bundle.components.empty())
                    actorUnstealthedChoice[static_cast<std::size_t>(ki)] = 1;
                const int destCell = (cand.destination.x >= 0 && cand.destination.x < m_local.width &&
                                      cand.destination.y >= 0 && cand.destination.y < m_local.height)
                    ? cand.destination.y * m_local.width + cand.destination.x
                    : -1;
                const qint32 repMask = (m_static && destCell >= 0 &&
                                        static_cast<std::size_t>(destCell) < m_static->propRepairMaskByCell.size())
                    ? std::max<qint32>(0, m_static->propRepairMaskByCell[static_cast<std::size_t>(destCell)])
                    : 0;
                if (cand.capture.has_value())
                {
                    const bool finishedTurn0 = cand.capture->turnsUntilOwned <= 0 && actor.stepsAfterOwnActions > 0;
                    if (finishedTurn0 || state.aliveAfterReply[static_cast<std::size_t>(ki)] != 0)
                    {
                        const MilliFunds padInc = cand.capture->turnsUntilOwned > 0 ? propRawIncomeAt(cand.destination) : 0;
                        if (repMask != 0 || padInc > 0)
                            capturingPads.push_back({cand.destination, repMask, cand.capture->turnsUntilOwned, padInc});
                    }
                }
                if (state.aliveAfterReply[static_cast<std::size_t>(ki)] == 0 ||
                    state.isLoadBundled[static_cast<std::size_t>(ki)] != 0)
                    continue;
                const auto & up = m_local.units[static_cast<std::size_t>(ki)];
                if (up.autoRation)
                    autoRationUnits.emplace_back(ki, cand.destination);
                for (const auto & comp : cand.source.bundle.components)
                {
                    if (comp.kind == ComponentKind::Service)
                    {
                        const auto & sv = comp.service;
                        if (sv.serviceKind == ServiceActionKind::SupportAll)
                            supportAllActions.push_back({ki, cand.destination, NO_UNIT, INVALID_TILE, sv.refillsFuel, sv.refillsAmmo, sv.repairHealSteps, sv.repairFundsCost, false});
                        else if (sv.serviceKind == ServiceActionKind::SupportSingle)
                            supportSingleActions.push_back({ki, cand.destination, sv.partnerKnowledgeIndex, sv.supportTargetTile, sv.refillsFuel, sv.refillsAmmo, sv.repairHealSteps, sv.repairFundsCost, true});
                    }
                }
            }
        }
        else
        {
            // Mirror active enemy captures (both repair pads and non-repair income properties) symmetrically with !forEnemy.
            for (std::size_t ki = 0; ki < m_local.units.size() && ki < m_knowledge.units().size(); ++ki)
            {
                const auto & up = m_local.units[ki];
                const auto & ku = m_knowledge.units()[ki];
                if (!up.present || !up.enemy || !up.capper || ku.capturePoints <= 0 ||
                    state.aliveAfterReply[ki] == 0)
                    continue;
                const TilePoint pos = state.posAfterReply[ki];
                if (pos == INVALID_TILE || pos != up.tile ||
                    pos.x < 0 || pos.x >= m_local.width || pos.y < 0 || pos.y >= m_local.height)
                    continue;
                const std::size_t pCell = static_cast<std::size_t>(pos.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(pos.x);
                const qint32 repMask = (m_static && pCell < m_static->propRepairMaskByCell.size())
                    ? std::max<qint32>(0, m_static->propRepairMaskByCell[pCell]) : 0;
                const MilliFunds padInc = propRawIncomeAt(pos);
                if (repMask == 0 && padInc <= 0)
                    continue;
                const int steps = std::max(1, ceilHpSteps(state.hpAfterReply[ki]));
                const int origHp = ku.hpRounded > 0 ? ku.hpRounded : UNIT_HP_STEPS;
                const int origRate = ku.captureRate > 0 ? ku.captureRate : origHp;
                const int effRate = std::max(1, replyCaptureRate(origRate, std::max(0, origHp - steps), false, origHp));
                const int remTurns = std::max(0, roundUpCapTurns(std::max(0, capPtsRepair - ku.capturePoints), effRate) - 1);
                capturingPads.push_back({pos, repMask, remTurns, padInc});
            }
        }
        MilliFunds sideLiquidFunds = -1;
        if (!forEnemy)
        {
            if (m_local.observerFunds >= 0)
                sideLiquidFunds = m_local.observerFunds;
            else if (m_productionModel != nullptr && m_productionModel->valid())
                sideLiquidFunds = std::max<MilliFunds>(0, m_productionModel->input().currentFunds);
        }
        else
        {
            if (m_local.enemyFunds >= 0)
                sideLiquidFunds = m_local.enemyFunds;
            else if (m_productionModel != nullptr && m_productionModel->valid())
            {
                MilliFunds prodEnemyFunds = -1;
                for (const auto & site : m_productionModel->input().sites)
                {
                    if (site.owner == OwnerSign::Enemy)
                        prodEnemyFunds = std::max(prodEnemyFunds, std::max<MilliFunds>(0, site.ownerLiquidFunds));
                }
                sideLiquidFunds = prodEnemyFunds;
            }
        }
        struct MobileSupplierInfo
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            int move{1};
            std::int64_t fuelAfterMove{0};
            bool hasFuelCap{false};
            bool selfStranded{false};
        };
        std::vector<MobileSupplierInfo> mobileSuppliers;
        for (std::size_t ki = 0; ki < m_local.units.size(); ++ki)
        {
            const auto & up = m_local.units[ki];
            if (!up.present || up.enemy != forEnemy || state.aliveAfterReply[ki] == 0 || state.isLoadBundled[ki] != 0)
                continue;
            if (up.autoRation && (forEnemy || state.actorSlotForKi[ki] == NO_UNIT))
                autoRationUnits.emplace_back(static_cast<int>(ki), state.posAfterReply[ki]);
            if ((up.autoRation || up.supportsUnits) && state.posAfterReply[ki] != INVALID_TILE)
            {
                const int sMoveFuel = !forEnemy ? actorMoveFuel[ki] : 0;
                const std::int64_t sFuelAfter = std::max<std::int64_t>(0, static_cast<std::int64_t>(up.fuel) - sMoveFuel);
                const int sEffGrid = effectiveGridId(pawnTravelGrid(up));
                const int sMinStep = sEffGrid >= 0 ? std::max(1, gridMinStepCost(sEffGrid)) : 1;
                const bool sHasFuel = up.maxFuel > 0;
                const bool sSelfStranded = sHasFuel && sFuelAfter < sMinStep;
                mobileSuppliers.push_back({
                    static_cast<int>(ki),
                    state.posAfterReply[ki],
                    std::max(1, std::max(up.movement, up.movementBeforeFuel)),
                    sFuelAfter,
                    sHasFuel,
                    sSelfStranded});
            }
        }

        const auto repairStepsAt = [&](int uKi, TilePoint site) -> std::int32_t {
            if (m_local.repairStepsOnTerrain)
                return std::clamp<std::int32_t>(m_local.repairStepsOnTerrain(uKi, site), 0, UNIT_HP_STEPS);
            return UNIFIED_CITY_REPAIR_STEPS;
        };

        const std::uint32_t occOppGen = forEnemy ? nextOccFriendlyGen() : nextOccEnemyGen();
        const auto & oppGenGrid = forEnemy ? m_occFriendlyGen : m_occEnemyGen;
        {
            auto & oppGenWrite = forEnemy ? m_occFriendlyGen : m_occEnemyGen;
            for (std::size_t u = 0; u < m_local.units.size(); ++u)
            {
                const auto & up = m_local.units[u];
                if (!up.present || up.enemy == forEnemy || state.aliveAfterReply[u] == 0)
                    continue;
                if (!up.enemy && state.isLoadBundled[u] != 0)
                    continue;
                const TilePoint p = state.posAfterReply[u];
                if (p.x >= 0 && p.x < m_local.width && p.y >= 0 && p.y < m_local.height)
                    oppGenWrite[static_cast<std::size_t>(p.y) * static_cast<std::size_t>(m_local.width) +
                                static_cast<std::size_t>(p.x)] = occOppGen;
            }
            // Any enemy pad flipped by our Turn-0 capture is unavailable to enemy repairs even if our capper dies in E0.
            if (forEnemy)
            {
                for (const TilePoint ct : ownTurn0CapTiles)
                {
                    if (ct.x >= 0 && ct.x < m_local.width && ct.y >= 0 && ct.y < m_local.height)
                        oppGenWrite[static_cast<std::size_t>(ct.y) * static_cast<std::size_t>(m_local.width) +
                                    static_cast<std::size_t>(ct.x)] = occOppGen;
                }
            }
        }

        const StockMemoState * masterStock =
            (forEnemy && m_isWorkerClone && m_masterOwner != nullptr && m_masterOwner->m_fast)
                ? m_masterOwner->m_fast->stockMemo.get()
                : nullptr;
        StockMemoState * localStock = (forEnemy && m_fast) ? m_fast->stockMemo.get() : nullptr;
        StockMemoState::EnemyRepairFuelKey enemyRepKey;
        const bool canMemoEnemyRepair = forEnemy && (masterStock != nullptr || localStock != nullptr);
        if (canMemoEnemyRepair)
        {
            constexpr std::size_t SITE_WORD_BITS = std::numeric_limits<std::uint64_t>::digits;
            const std::size_t siteWords = (repairSites.size() + SITE_WORD_BITS - 1) / SITE_WORD_BITS;
            enemyRepKey.blockedSiteWords.assign(siteWords, 0);
            std::size_t eh = static_cast<std::size_t>(horizon);
            for (std::size_t si = 0; si < repairSites.size(); ++si)
            {
                const TilePoint site = repairSites[si];
                if (site.x >= 0 && site.x < m_local.width && site.y >= 0 && site.y < m_local.height)
                {
                    const std::size_t sCell = static_cast<std::size_t>(site.y) * static_cast<std::size_t>(m_local.width) +
                        static_cast<std::size_t>(site.x);
                    if (oppGenGrid[sCell] == occOppGen)
                        enemyRepKey.blockedSiteWords[si / SITE_WORD_BITS] |= (std::uint64_t{1} << (si % SITE_WORD_BITS));
                }
            }
            for (const std::uint64_t w : enemyRepKey.blockedSiteWords)
                eh = hashCombine(eh, static_cast<std::size_t>(w));
            const auto * ov = m_fast ? &m_fast->overmatch : nullptr;
            enemyRepKey.units.reserve(m_local.units.size());
            for (std::size_t ki = 0; ki < m_local.units.size(); ++ki)
            {
                const auto & pawn = m_local.units[ki];
                if (!pawn.present || !pawn.enemy || state.isLoadBundled[ki] != 0 ||
                    (pawn.replacementCost <= 0 && !pawn.autoRation && !pawn.supportsUnits))
                    continue;
                const std::uint8_t preAliveRaw = ki < state.preF1AliveAfterReply.size()
                    ? state.preF1AliveAfterReply[ki] : state.aliveAfterReply[ki];
                const std::uint8_t preAlive = preAliveRaw != 0 ? 1U : 0U;
                const double preHp = ki < state.preF1HpAfterReply.size()
                    ? state.preF1HpAfterReply[ki] : state.hpAfterReply[ki];
                const std::uint8_t alive = state.aliveAfterReply[ki] != 0 ? 1U : 0U;
                const double hp = alive != 0 ? state.hpAfterReply[ki] : 0.0;
                const TilePoint pos = alive != 0 ? state.posAfterReply[ki] : INVALID_TILE;
                const std::uint8_t usedF1 = (alive != 0 && ki < state.usedInF1.size() && state.usedInF1[ki] != 0) ? 1U : 0U;
                const std::int32_t rawOvT = (ov != nullptr && ki < ov->enemyOvermatchTurn.size()) ? ov->enemyOvermatchTurn[ki] : horizon;
                const std::int32_t rawCT = (ov != nullptr && ki < ov->enemyCausalTurn.size()) ? ov->enemyCausalTurn[ki] : horizon;
                const MilliFunds rawOvL = (ov != nullptr && ki < ov->enemyOvermatchLoss.size()) ? ov->enemyOvermatchLoss[ki] : 0;
                const double rawF1Hp = (ov != nullptr && ki < ov->enemyPostF1Hp.size()) ? ov->enemyPostF1Hp[ki] : hp;
                const double rawCHp = (ov != nullptr && ki < ov->enemyCausalPostHp.size()) ? ov->enemyCausalPostHp[ki] : hp;
                const std::uint8_t ovActive = (ov != nullptr && alive != 0 &&
                    (rawOvL > 0 || rawF1Hp < hp || rawCHp < hp)) ? 1U : 0U;
                const std::int32_t ovT = ovActive != 0 ? rawOvT : 0;
                const MilliFunds ovL = ovActive != 0 ? rawOvL : 0;
                const double normF1Hp = rawF1Hp == 0.0 ? 0.0 : rawF1Hp;
                const double normCHp = rawCHp == 0.0 ? 0.0 : rawCHp;
                const std::uint64_t f1HpB = ovActive != 0 ? std::bit_cast<std::uint64_t>(normF1Hp) : 0ULL;
                const std::uint64_t cHpB = ovActive != 0 ? std::bit_cast<std::uint64_t>(normCHp) : 0ULL;
                const std::int32_t cT = ovActive != 0 ? rawCT : 0;
                const std::uint64_t hpB = std::bit_cast<std::uint64_t>(hp == 0.0 ? 0.0 : hp);
                const std::uint64_t preHpB = std::bit_cast<std::uint64_t>(preHp == 0.0 ? 0.0 : preHp);
                enemyRepKey.units.push_back({
                    static_cast<int>(ki), pos, hpB, preHpB, alive, preAlive, usedF1,
                    ovActive, ovT, ovL, f1HpB, cHpB, cT});
                eh = hashCombine(eh, ki);
                eh = hashCombine(eh, static_cast<std::size_t>(pos.x));
                eh = hashCombine(eh, static_cast<std::size_t>(pos.y));
                eh = hashCombine(eh, static_cast<std::size_t>(hpB));
                eh = hashCombine(eh, static_cast<std::size_t>(preHpB));
                eh = hashCombine(eh, static_cast<std::size_t>(alive) | (static_cast<std::size_t>(preAlive) << 1));
                eh = hashCombine(eh, static_cast<std::size_t>(usedF1) | (static_cast<std::size_t>(ovActive) << 1));
                if (ovActive != 0)
                {
                    eh = hashCombine(eh, static_cast<std::size_t>(ovT));
                    eh = hashCombine(eh, static_cast<std::size_t>(ovL));
                    eh = hashCombine(eh, static_cast<std::size_t>(f1HpB));
                    eh = hashCombine(eh, static_cast<std::size_t>(cHpB));
                    eh = hashCombine(eh, static_cast<std::size_t>(cT));
                }
            }
            const std::uint64_t horizonAndProdWord =
                (static_cast<std::uint64_t>(static_cast<std::uint32_t>(horizon)) << 1) |
                (anyProductionOnMap ? std::uint64_t{1} : std::uint64_t{0});
            enemyRepKey.extraWords.push_back(horizonAndProdWord);
            enemyRepKey.extraWords.push_back(static_cast<std::uint64_t>(sideOwnedIncome));
            enemyRepKey.extraWords.push_back(static_cast<std::uint64_t>(sideLiquidFunds));
            eh = hashCombine(eh, static_cast<std::size_t>(horizonAndProdWord));
            eh = hashCombine(eh, static_cast<std::size_t>(sideOwnedIncome));
            eh = hashCombine(eh, static_cast<std::size_t>(sideLiquidFunds));
            for (const auto & pad : capturingPads)
            {
                const std::uint64_t pw = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(pad.tile.x)) << HALF_WORD_BITS) |
                    static_cast<std::uint64_t>(static_cast<std::uint32_t>(pad.tile.y));
                const std::uint64_t pw2 = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(pad.turnsUntilOwned)) << HALF_WORD_BITS) |
                    static_cast<std::uint64_t>(static_cast<std::uint32_t>(pad.repairTypeMask));
                const std::uint64_t pw3 = static_cast<std::uint64_t>(pad.incomePerTurn);
                enemyRepKey.extraWords.push_back(pw);
                enemyRepKey.extraWords.push_back(pw2);
                enemyRepKey.extraWords.push_back(pw3);
                eh = hashCombine(eh, static_cast<std::size_t>(pw));
                eh = hashCombine(eh, static_cast<std::size_t>(pw2));
                eh = hashCombine(eh, static_cast<std::size_t>(pw3));
            }
            enemyRepKey.hash = eh;
            if (masterStock != nullptr)
            {
                if (const auto it = masterStock->enemyRepairCache.find(enemyRepKey);
                    it != masterStock->enemyRepairCache.end())
                    return it->second;
            }
            if (localStock != nullptr)
            {
                if (const auto it = localStock->enemyRepairCache.find(enemyRepKey);
                    it != localStock->enemyRepairCache.end())
                    return it->second;
            }
        }

        // If surfacing is an option with no quote, only the first known dawn burn can prove starvation.
        const auto minimumLaterFuelBurn = [](const CombatPawn & pawn) {
            if (pawn.isStealthed && !pawn.stealthFuelExtra)
                return 0;
            return std::max(0, pawn.dailyFuelCost.value_or(0) - (pawn.isStealthed ? pawn.stealthFuelExtra.value_or(0) : 0));
        };
        const auto queryPadBestTurns = [&](int ki, TilePoint dest, int move, bool & onPadOut,
                                           int & minTurnsOut, std::int32_t & bestStepsOut,
                                           std::int64_t & reqFuelOut, TilePoint & bestSiteOut, bool forFuel) {
            onPadOut = false;
            minTurnsOut = UNIFIED_UNREACHABLE_COST;
            bestStepsOut = 0;
            reqFuelOut = std::numeric_limits<std::int64_t>::max();
            bestSiteOut = INVALID_TILE;
            for (const TilePoint site : repairSites)
            {
                // Reject enemy-occupied repair/refuel stops even for collision-ignoring air units.
                if (site.x >= 0 && site.x < m_local.width && site.y >= 0 && site.y < m_local.height)
                {
                    const std::size_t sCell = static_cast<std::size_t>(site.y) * static_cast<std::size_t>(m_local.width) +
                        static_cast<std::size_t>(site.x);
                    if (oppGenGrid[sCell] == occOppGen)
                        continue;
                }
                if (m_local.canRepairOnTerrain)
                {
                    if (!m_local.canRepairOnTerrain(ki, site))
                        continue;
                }
                else if (!forFuel && m_local.units[static_cast<std::size_t>(ki)].unitType != 0 &&
                         site.x >= 0 && site.x < m_local.width && site.y >= 0 && site.y < m_local.height)
                {
                    const std::size_t sCell = static_cast<std::size_t>(site.y) * static_cast<std::size_t>(m_local.width) +
                        static_cast<std::size_t>(site.x);
                    const qint32 mask = sCell < m_static->propRepairMaskByCell.size()
                        ? m_static->propRepairMaskByCell[sCell] : 0;
                    if (mask != 0 && !repairsUnitType(mask, m_local.units[static_cast<std::size_t>(ki)].unitType))
                        continue;
                }
                const std::int32_t steps = repairStepsAt(ki, site);
                if (!forFuel && steps <= 0)
                    continue;
                if (site == dest)
                {
                    onPadOut = true;
                    minTurnsOut = 0;
                    if (steps > bestStepsOut || bestSiteOut == INVALID_TILE)
                        bestSiteOut = site;
                    bestStepsOut = std::max(bestStepsOut, steps);
                    reqFuelOut = 0;
                    continue;
                }
                const int t = unitTurnSteppedTurns(ki, dest, site, move, false);
                if (t >= UNIFIED_UNREACHABLE_COST)
                    continue;
                if (!forFuel)
                {
                    if (t > minTurnsOut || (t == minTurnsOut && steps <= bestStepsOut))
                        continue;
                    minTurnsOut = t;
                    bestStepsOut = steps;
                    bestSiteOut = site;
                    continue;
                }
                const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
                const int minDaily = minimumLaterFuelBurn(pawn);
                if (minDaily > 0 && t > minTurnsOut)
                    continue;
                const int routeFuel = tilePathDistance(ki, dest, site, false);
                if (routeFuel >= UNIFIED_UNREACHABLE_COST)
                    continue;
                const std::int64_t required = static_cast<std::int64_t>(routeFuel) +
                    static_cast<std::int64_t>(std::max(0, t - 1)) * minDaily;
                if (minDaily == 0)
                {
                    // Ground fuel uses minimum route fuel first since turn-stepped MP reset can prefer a fuel-heavier path.
                    if (required > reqFuelOut || (required == reqFuelOut && t >= minTurnsOut))
                        continue;
                }
                else if (t == minTurnsOut && required >= reqFuelOut)
                {
                    continue;
                }

                minTurnsOut = t;
                bestStepsOut = steps;
                bestSiteOut = site;
                reqFuelOut = required;
            }
        };

        MilliFunds total = 0;
        struct PendingRepairCand
        {
            std::size_t ki{0};
            int turnsToRepair{0};
            int effH{0};
            std::int32_t chosenSteps{0};
            double hpAfter{0.0};
            TilePoint bestPadTile{INVALID_TILE};
            MilliFunds cost{0};
            double repairCostModifier{1.0};
        };
        std::vector<PendingRepairCand> pendingRepairs;
        const auto & overmatch = m_fast ? &m_fast->overmatch : nullptr;
        for (std::size_t ki = 0; ki < m_local.units.size(); ++ki)
        {
            const auto & pawn = m_local.units[ki];
            if (!pawn.present || pawn.enemy != forEnemy || state.isLoadBundled[ki] != 0)
                continue;
            const MilliFunds cost = pawn.replacementCost;
            if (cost <= 0)
                continue;
            double hpStartReal = UNIFIED_HP_STEPS_DOUBLE;
            if (pawn.realHp >= 0.0)
                hpStartReal = pawn.realHp;
            else if (ki < m_knowledge.units().size())
                hpStartReal = static_cast<double>(m_knowledge.units()[ki].hpRounded);
            const bool preAlive = ki < state.preF1AliveAfterReply.size()
                ? (state.preF1AliveAfterReply[ki] != 0)
                : (state.aliveAfterReply[ki] != 0);
            const double preHp = ki < state.preF1HpAfterReply.size()
                ? state.preF1HpAfterReply[ki]
                : state.hpAfterReply[ki];
            const double clampedAfter = !preAlive ? 0.0 : std::max(0.0, preHp);
            if (pawn.tile != INVALID_TILE && clampedAfter < hpStartReal)
            {
                const int deployTurns = deployTurnsFromFactories(static_cast<int>(ki), pawn.tile, horizon);
                if (deployTurns > 0)
                {
                    const MilliFunds embodiedCap =
                        (cost * static_cast<MilliFunds>(std::min(deployTurns, horizon))) / horizon;
                    const MilliFunds embodiedLoss = combatCapitalLoss(embodiedCap, hpStartReal, clampedAfter);
                    if (embodiedLoss > 0)
                        checkedSubtract(total, embodiedLoss);
                }
            }
            if (state.aliveAfterReply[ki] == 0)
                continue;
            const double hpAfter = state.hpAfterReply[ki];
            const TilePoint dest = state.posAfterReply[ki];
            if (hpAfter <= 0.0 || dest == INVALID_TILE)
                continue;

            const bool hasFuelUpkeep = pawn.maxFuel > 0 && pawn.dailyFuelCost.value_or(0) > 0;
            const bool hasGroundFuel = pawn.maxFuel > 0 && pawn.dailyFuelCost.value_or(0) == 0;
            const int moveFuel = !forEnemy ? actorMoveFuel[ki] : 0;
            const std::int64_t fuelAfterMove = std::max<std::int64_t>(0, static_cast<std::int64_t>(pawn.fuel) - moveFuel);
            bool onFuelPad = false;
            int minFuelTurns = UNIFIED_UNREACHABLE_COST;
            std::int32_t fuelSteps = 0;
            std::int64_t reqFuel = std::numeric_limits<std::int64_t>::max();
            TilePoint unusedFuelSite = INVALID_TILE;
            const int futureMove = std::max(1, std::max(pawn.movement, pawn.movementBeforeFuel));
            int groundMinStep = 1;
            int groundStrandT = horizon;
            if (hasGroundFuel)
            {
                const int effGrid = effectiveGridId(pawnTravelGrid(pawn));
                groundMinStep = effGrid >= 0 ? std::max(1, gridMinStepCost(effGrid)) : 1;
                groundStrandT = fuelAfterMove < groundMinStep
                    ? 0
                    : static_cast<int>((fuelAfterMove + futureMove - 1) / futureMove);
            }
            const bool needGroundFuelCheck = hasGroundFuel && groundStrandT < horizon;
            if (hasFuelUpkeep || needGroundFuelCheck)
                queryPadBestTurns(static_cast<int>(ki), dest, futureMove, onFuelPad, minFuelTurns, fuelSteps, reqFuel, unusedFuelSite, true);

            // Check support adjacency & dawn auto-ration symmetrically.
            bool refilledBySupport = false;
            if ((hasFuelUpkeep || needGroundFuelCheck) && !onFuelPad)
            {
                for (const auto & [rKi, rPos] : autoRationUnits)
                {
                    if (rKi != static_cast<int>(ki) && manhattanDistance(rPos, dest) == 1)
                    {
                        refilledBySupport = true;
                        break;
                    }
                }
                for (const auto & sa : supportAllActions)
                {
                    if (sa.ki != static_cast<int>(ki) && sa.refillsFuel && manhattanDistance(sa.dest, dest) == 1)
                    {
                        refilledBySupport = true;
                        break;
                    }
                }
                for (const auto & ss : supportSingleActions)
                {
                    if (ss.ki != static_cast<int>(ki) && ss.refillsFuel &&
                        (ss.partnerKi == static_cast<int>(ki) || (ss.partnerKi == NO_UNIT && ss.targetTile == dest)))
                    {
                        refilledBySupport = true;
                        break;
                    }
                }
            }

            if (hasFuelUpkeep && !onFuelPad && !refilledBySupport)
            {
                const int minDaily = minimumLaterFuelBurn(pawn);
                const auto fuelNext = static_cast<std::int64_t>(pawn.fuel) - moveFuel - *pawn.dailyFuelCost;
                std::int64_t starveT = UNIFIED_UNREACHABLE_COST;
                if (fuelNext < 0)
                    starveT = 0;
                else if (minDaily > 0)
                    starveT = 1 + fuelNext / minDaily;
                // Fix L23964: if no refuel pad exists, a unit starving inside < horizon IS doomed!
                const bool doomed = fuelNext < 0 ||
                    (reqFuel < std::numeric_limits<std::int64_t>::max() ? fuelNext < reqFuel : starveT < horizon);
                if (doomed && starveT < horizon)
                {
                    // Fix enemy cargo scaling bug: cargo loss is full cargoCost, never multiplied by transport HP fraction!
                    const MilliFunds doomCap = combatCapitalLoss(cost, hpAfter, 0.0) + pawn.loadedCargoCost;
                    const MilliFunds doomLoss = (doomCap * static_cast<MilliFunds>(horizon - starveT)) / horizon;
                    if (doomLoss > 0)
                        checkedSubtract(total, doomLoss);
                    continue;
                }
            }
            else if (needGroundFuelCheck && !onFuelPad && !refilledBySupport)
            {
                int rescueT = horizon;
                bool hasTurn0CapPad = false;
                for (const auto & pad : capturingPads)
                {
                    if (pad.repairTypeMask == 0)
                        continue;
                    if (m_local.canRepairOnTerrain)
                    {
                        if (!m_local.canRepairOnTerrain(static_cast<int>(ki), pad.tile))
                            continue;
                    }
                    else if (pawn.unitType != 0 && !repairsUnitType(pad.repairTypeMask, pawn.unitType))
                    {
                        continue;
                    }
                    const int padFuel = pad.tile == dest ? 0 : tilePathDistance(static_cast<int>(ki), dest, pad.tile, false);
                    if (padFuel >= UNIFIED_UNREACHABLE_COST)
                        continue;
                    if (pad.turnsUntilOwned <= 0)
                    {
                        if (pad.tile == dest)
                        {
                            hasTurn0CapPad = true;
                            break;
                        }
                        if (padFuel < reqFuel)
                            reqFuel = padFuel;
                    }
                    else if (static_cast<std::int64_t>(padFuel) <= fuelAfterMove)
                    {
                        const int walkT = pad.tile == dest ? 0
                            : unitTurnSteppedTurns(static_cast<int>(ki), dest, pad.tile, futureMove, false);
                        if (walkT < UNIFIED_UNREACHABLE_COST)
                            rescueT = std::min(rescueT, std::max(pad.turnsUntilOwned + 1, walkT));
                    }
                }
                const bool groundStranded = !hasTurn0CapPad &&
                    (reqFuel < std::numeric_limits<std::int64_t>::max()
                         ? (fuelAfterMove < reqFuel && groundStrandT < horizon)
                         : (fuelAfterMove < groundMinStep));
                if (groundStranded)
                {
                    for (const auto & ms : mobileSuppliers)
                    {
                        if (ms.ki == static_cast<int>(ki))
                            continue;
                        if (manhattanDistance(ms.pos, dest) <= 1)
                        {
                            rescueT = std::min(rescueT, 1);
                            break;
                        }
                        if (ms.selfStranded)
                            continue;
                        const int sTurns = unitTurnSteppedTurns(ms.ki, ms.pos, dest, ms.move, true);
                        if (sTurns >= UNIFIED_UNREACHABLE_COST || sTurns >= rescueT)
                            continue;
                        if (ms.hasFuelCap)
                        {
                            const int sRouteFuel = tilePathDistance(ms.ki, ms.pos, dest, true);
                            if (sRouteFuel >= UNIFIED_UNREACHABLE_COST)
                                continue;
                            const std::int64_t sTotalFuel = static_cast<std::int64_t>(sRouteFuel) +
                                static_cast<std::int64_t>(std::max(0, sTurns - 1)) *
                                    minimumLaterFuelBurn(m_local.units[static_cast<std::size_t>(ms.ki)]);
                            if (sTotalFuel > ms.fuelAfterMove)
                                continue;
                        }
                        rescueT = std::min(rescueT, std::max(1, sTurns));
                    }
                    const int cappedRescue = std::min(horizon, rescueT);
                    if (cappedRescue > groundStrandT)
                    {
                        // Stranded ground units immobilize chassis only; loaded cargo can still unload.
                        const MilliFunds strandCap = combatCapitalLoss(cost, hpAfter, 0.0);
                        const MilliFunds strandLoss =
                            (strandCap * static_cast<MilliFunds>(cappedRescue - groundStrandT)) / horizon;
                        if (strandLoss > 0)
                            checkedSubtract(total, strandLoss);
                    }
                }
            }

            if (hpAfter >= UNIFIED_HP_STEPS_DOUBLE || (repairSites.empty() && capturingPads.empty()))
                continue;
            bool onHealPad = false;
            int turnsToRepair = horizon;
            std::int32_t chosenSteps = 0;
            std::int64_t unusedReq = 0;
            TilePoint bestPadTile = INVALID_TILE;
            queryPadBestTurns(static_cast<int>(ki), dest, std::max(1, pawn.movement), onHealPad, turnsToRepair, chosenSteps, unusedReq, bestPadTile, false);
            if (!onHealPad && turnsToRepair < UNIFIED_UNREACHABLE_COST)
                turnsToRepair += (ki < state.usedInF1.size() && state.usedInF1[ki] != 0) ? 2 : 1;
            for (const auto & pad : capturingPads)
            {
                if (pad.repairTypeMask == 0)
                    continue;
                const bool ok = m_local.canRepairOnTerrain ? m_local.canRepairOnTerrain(static_cast<int>(ki), pad.tile)
                                                           : true;
                if (!ok)
                    continue;
                const std::int32_t pSteps = repairStepsAt(static_cast<int>(ki), pad.tile);
                if (pSteps <= 0)
                    continue;
                const int exactT = pad.tile == dest ? 0
                    : unitTurnSteppedTurns(static_cast<int>(ki), dest, pad.tile, std::max(1, pawn.movement), false);
                if (exactT >= UNIFIED_UNREACHABLE_COST)
                    continue;
                const int transitT = exactT == 0 ? 0 : 1 + exactT;
                const int padT = std::max(pad.turnsUntilOwned + 1, transitT);
                if (padT < turnsToRepair || (padT == turnsToRepair && pSteps > chosenSteps))
                {
                    turnsToRepair = padT;
                    chosenSteps = pSteps;
                    bestPadTile = pad.tile;
                }
            }
            if (turnsToRepair >= horizon || chosenSteps <= 0)
                continue;
            int effH = horizon;
            if (overmatch != nullptr)
            {
                // Gate dawn repair on continuous lethal survival so non-lethal chip never erases free dawn healing.
                effH = StockHelper::lethalOvermatchRepairHorizon(
                    *this, static_cast<int>(ki), forEnemy, hpAfter, cost, std::max(1, turnsToRepair), horizon);
                if (effH <= 0)
                    continue;
            }
            pendingRepairs.push_back({
                ki, turnsToRepair, effH, chosenSteps, hpAfter, bestPadTile, cost, pawn.repairCostModifier});
        }

        // Conserve treasury across turns using cumulative dawn cashflow so future repairs never starve Turn-0 repairs.
        const std::size_t dawnSlots = static_cast<std::size_t>(horizon) + 2;
        std::vector<MilliFunds> cumTreasury;
        std::vector<MilliFunds> spentAtDawn;
        if (sideLiquidFunds >= 0)
        {
            cumTreasury.assign(dawnSlots, sideLiquidFunds);
            spentAtDawn.assign(dawnSlots, 0);
            for (std::size_t d = 1; d < dawnSlots; ++d)
            {
                MilliFunds avail = sideLiquidFunds + static_cast<MilliFunds>(d) * sideOwnedIncome;
                for (const auto & pad : capturingPads)
                {
                    if (pad.incomePerTurn > 0 && pad.turnsUntilOwned < static_cast<int>(d))
                        checkedAdd(avail, pad.incomePerTurn * static_cast<MilliFunds>(static_cast<int>(d) - pad.turnsUntilOwned));
                }
                cumTreasury[d] = avail;
            }
        }

        // Price explicit ally heal service actions first so Turn-0 support spend reserves liquid treasury before dawn repairs.
        for (const auto & sa : supportSingleActions)
        {
            if (sa.healSteps <= 0)
                continue;
            const int allyKi = sa.partnerKi;
            if (allyKi < 0 || static_cast<std::size_t>(allyKi) >= m_local.units.size())
                continue;
            const auto & ap = m_local.units[static_cast<std::size_t>(allyKi)];
            if (!ap.present || ap.enemy != forEnemy || state.aliveAfterReply[static_cast<std::size_t>(allyKi)] == 0)
                continue;
            const double hpAfter = state.hpAfterReply[static_cast<std::size_t>(allyKi)];
            int allyEffH = horizon;
            if (overmatch != nullptr)
            {
                allyEffH = StockHelper::lethalOvermatchRepairHorizon(
                    *this, allyKi, forEnemy, hpAfter, ap.replacementCost, 1, horizon);
                if (allyEffH <= 0)
                    continue;
            }
            const double actualSteps = std::min(static_cast<double>(sa.healSteps), UNIFIED_HP_STEPS_DOUBLE - hpAfter);
            if (actualSteps > 0.0 && ap.replacementCost > 0)
            {
                const MilliFunds rawHealGain = static_cast<MilliFunds>(std::llround(
                    (static_cast<double>(ap.replacementCost) * actualSteps) / UNIFIED_HP_STEPS_DOUBLE));
                const MilliFunds healGain = (rawHealGain * static_cast<MilliFunds>(allyEffH)) / horizon;
                const MilliFunds healCashCost = anyProductionOnMap ? sa.healCost : 0;
                checkedAdd(total, healGain - healCashCost);
                if (!spentAtDawn.empty() && sa.healCost > 0)
                    checkedAdd(spentAtDawn[0], sa.healCost);
            }
        }

        std::ranges::sort(pendingRepairs, [](const PendingRepairCand & a, const PendingRepairCand & b) {
            if (a.turnsToRepair != b.turnsToRepair)
                return a.turnsToRepair < b.turnsToRepair;
            return a.ki < b.ki;
        });
        std::vector<MilliFunds> trialSpent;
        std::vector<MilliFunds> bestSpent;
        for (const PendingRepairCand & rc : pendingRepairs)
        {
            double curHp = rc.hpAfter;
            __int128 cumNet = 0;
            __int128 bestNet = 0;
            if (!spentAtDawn.empty())
            {
                trialSpent = spentAtDawn;
                bestSpent = spentAtDawn;
            }
            for (int k = 0; rc.turnsToRepair + k < rc.effH && curHp < UNIFIED_HP_STEPS_DOUBLE; ++k)
            {
                const int tickTurn = rc.turnsToRepair + k;
                const int curHpRounded = std::clamp(static_cast<int>(std::ceil(curHp)), 1, UNIT_HP_STEPS);
                int billedSteps = std::min(static_cast<int>(rc.chosenSteps), UNIT_HP_STEPS - curHpRounded);
                const std::size_t billDawn = std::min<std::size_t>(dawnSlots - 1, static_cast<std::size_t>(tickTurn) + 1);
                if (billedSteps > 0 && sideLiquidFunds >= 0)
                {
                    const double stepCost = (static_cast<double>(rc.cost) * rc.repairCostModifier) / UNIFIED_HP_STEPS_DOUBLE;
                    if (stepCost > 0.0)
                    {
                        MilliFunds runningSpent = 0;
                        for (std::size_t u = 0; u < billDawn; ++u)
                            checkedAdd(runningSpent, trialSpent[u]);
                        MilliFunds netAvail = std::numeric_limits<MilliFunds>::max();
                        for (std::size_t u = billDawn; u < dawnSlots; ++u)
                        {
                            checkedAdd(runningSpent, trialSpent[u]);
                            netAvail = std::min(netAvail, std::max<MilliFunds>(0, cumTreasury[u] - runningSpent));
                        }
                        const int maxAffordable = static_cast<int>(std::floor(static_cast<double>(netAvail) / stepCost));
                        billedSteps = std::min(billedSteps, std::max(0, maxAffordable));
                    }
                }
                if (billedSteps <= 0 && (k > 0 || curHp >= static_cast<double>(curHpRounded)))
                    break;
                const double newHp = std::min(UNIFIED_HP_STEPS_DOUBLE, static_cast<double>(curHpRounded + billedSteps));
                const double hpHealed = std::max(0.0, newHp - curHp);
                if (hpHealed <= 0.0)
                    break;
                const MilliFunds capitalRestored = combatCapitalLoss(rc.cost, curHp + hpHealed, curHp);
                MilliFunds repairCost = 0;
                if (billedSteps > 0)
                {
                    repairCost = static_cast<MilliFunds>(std::llround(
                        (static_cast<double>(rc.cost) * static_cast<double>(billedSteps) * rc.repairCostModifier) /
                        UNIFIED_HP_STEPS_DOUBLE));
                }
                const int repairedTurns = rc.effH - tickTurn;
                const int deploymentTurnsSaved = deployTurnsFromFactories(static_cast<int>(rc.ki), rc.bestPadTile, repairedTurns);
                // On factoryless pre-deployed maps unspendable cash has zero factory replacement opportunity cost.
                const __int128 capitalTime = static_cast<__int128>(capitalRestored) * repairedTurns;
                const __int128 cashTime = anyProductionOnMap
                    ? (static_cast<__int128>(repairCost) * (horizon - tickTurn))
                    : 0;
                const __int128 deploymentTime = static_cast<__int128>(capitalRestored) * deploymentTurnsSaved;
                const MilliFunds liveCap = combatCapitalLoss(rc.cost, curHp, 0.0);
                const __int128 offlineCost = k == 0
                    ? (static_cast<__int128>(liveCap) * rc.turnsToRepair) / horizon
                    : static_cast<__int128>(liveCap) / horizon;
                const __int128 tickNet = (capitalTime - cashTime + deploymentTime) / horizon - offlineCost;
                if (k >= 1 && tickNet <= 0)
                    break;
                cumNet += tickNet;
                if (!trialSpent.empty() && repairCost > 0)
                    checkedAdd(trialSpent[billDawn], repairCost);
                if (cumNet > bestNet)
                {
                    bestNet = cumNet;
                    if (!trialSpent.empty())
                        bestSpent = trialSpent;
                }
                curHp = newHp;
            }
            if (bestNet > 0)
            {
                const MilliFunds clampedNet = static_cast<MilliFunds>(
                    std::min<__int128>(bestNet, std::numeric_limits<MilliFunds>::max()));
                checkedAdd(total, clampedNet);
                if (!spentAtDawn.empty())
                    spentAtDawn = bestSpent;
            }
        }
        if (canMemoEnemyRepair && !m_workerNeedsMainThread && localStock != nullptr)
            localStock->enemyRepairCache.try_emplace(std::move(enemyRepKey), total);
        return total;
    }

    MilliFunds UnifiedTeamEvaluator::computeRepairValue(
        const ReplyPassEvaluation & eval,
        std::span<const int> vacateKills,
        std::span<const int> deterredShooters) const
    {
        const bool useCached = m_fast && m_fast->postReplyState.sourceEval == &eval &&
            vacateKills.empty() && deterredShooters.empty();
        PostReplyBoardState localState;
        const PostReplyBoardState & state = useCached
            ? m_fast->postReplyState
            : (localState = buildPostReplyBoardState(eval, vacateKills, deterredShooters));
        return computeSideRepairAndFuelValue(eval, state, false) -
            computeSideRepairAndFuelValue(eval, state, true);
    }

    std::vector<UnifiedTeamEvaluator::SurvivingStealthFriendly> UnifiedTeamEvaluator::collectSurvivingStealthFriendlies(
        const ReplyPassEvaluation & eval,
        std::span<const int> vacateKills,
        std::span<const int> deterredShooters) const
    {
        const bool useCached = m_fast && m_fast->postReplyState.sourceEval == &eval &&
            vacateKills.empty() && deterredShooters.empty();
        PostReplyBoardState localState;
        const PostReplyBoardState & state = useCached
            ? m_fast->postReplyState
            : (localState = buildPostReplyBoardState(eval, vacateKills, deterredShooters));
        std::vector<SurvivingStealthFriendly> out;
        out.reserve(m_unitCount);
        for (std::size_t ki = 0; ki < m_local.units.size(); ++ki)
        {
            const auto & p = m_local.units[ki];
            if (!p.present || p.enemy || state.aliveAfterReply[ki] == 0 || state.isLoadBundled[ki] != 0)
                continue;
            const double hp = state.hpAfterReply[ki];
            const TilePoint dest = state.posAfterReply[ki];
            if (hp <= 0.0 || dest == INVALID_TILE)
                continue;
            const auto [minR, maxR] = unitAttackRange(static_cast<int>(ki));
            bool canPivot = unitHasNativeWeapon(static_cast<int>(ki)) && unitCanMoveAndFire(static_cast<int>(ki));
            MilliFunds curNet = 0;
            const std::vector<TilePoint> * pathPtr = nullptr;
            const int slot = state.actorSlotForKi[ki];
            if (slot != NO_UNIT)
            {
                const auto & actor = eval.actors[static_cast<std::size_t>(slot)];
                const auto & mem = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const auto & cand = mem.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                if (!cand.source.bundle.path.empty())
                    pathPtr = &cand.source.bundle.path;
                if (actor.ownShot.target >= 0)
                    curNet = std::max<MilliFunds>(0, actor.ownShot.targetCapital - actor.ownShot.counterCapital);
            }
            else
            {
                canPivot = false;
            }
            out.push_back({
                static_cast<int>(ki), p.tile, dest, hp, std::max(0, p.movement), minR, maxR,
                p.replacementCost, p.replacementCost, p.loadedCargoCost, curNet, p.unitType, canPivot, pathPtr,
            });
        }
        return out;
    }

    MilliFunds UnifiedTeamEvaluator::computeSideStealthUncertainty(
        const ReplyPassEvaluation & eval,
        const PostReplyBoardState & state,
        bool forEnemy) const
    {
        if (m_local.width <= 0 || m_local.height <= 0)
            return 0;
        // Live stealthed units in m_local.units are already priced by forwardCombatPhi; only off-board fog beliefs live here.
        if (forEnemy || m_local.rememberedStealthEnemies.empty())
            return 0;

        std::vector<StealthSideUnit> sideUnits;
        sideUnits.reserve(m_unitCount);
        for (std::size_t ki = 0; ki < m_local.units.size(); ++ki)
        {
            const auto & p = m_local.units[ki];
            if (!p.present || p.enemy || state.aliveAfterReply[ki] == 0 || state.isLoadBundled[ki] != 0)
                continue;
            const double hp = state.hpAfterReply[ki];
            const TilePoint dest = state.posAfterReply[ki];
            if (hp <= 0.0 || dest == INVALID_TILE)
                continue;
            const auto [minR, maxR] = unitAttackRange(static_cast<int>(ki));
            bool canPivot = unitHasNativeWeapon(static_cast<int>(ki)) && unitCanMoveAndFire(static_cast<int>(ki));
            MilliFunds curNet = 0;
            const std::vector<TilePoint> * pathPtr = nullptr;
            const int slot = state.actorSlotForKi[ki];
            if (slot != NO_UNIT)
            {
                const auto & actor = eval.actors[static_cast<std::size_t>(slot)];
                const auto & mem = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const auto & cand = mem.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                if (!cand.source.bundle.path.empty())
                    pathPtr = &cand.source.bundle.path;
                if (actor.ownShot.target >= 0)
                    curNet = std::max<MilliFunds>(0, actor.ownShot.targetCapital - actor.ownShot.counterCapital);
            }
            else
            {
                canPivot = false;
            }
            sideUnits.push_back({
                static_cast<int>(ki), p.tile, dest, hp, std::max(0, p.movement), minR, maxR,
                p.replacementCost, p.replacementCost, p.loadedCargoCost, curNet, p.ignoresCollision, canPivot, pathPtr,
            });
        }
        if (sideUnits.empty())
            return 0;

        const auto & friendlies = sideUnits;

        MobilityCostGrid fallbackUniformGrid;
        if (m_local.grids.empty() && m_local.width > 0 && m_local.height > 0)
        {
            fallbackUniformGrid = MobilityCostGrid(m_local.width, m_local.height);
            for (std::int32_t gy = 0; gy < m_local.height; ++gy)
            {
                for (std::int32_t gx = 0; gx < m_local.width; ++gx)
                    fallbackUniformGrid.setTileCost(gx, gy, 1);
            }
        }

        MilliFunds totalUncertaintyPhi = 0;
        std::vector<TilePoint> uniqueBelief;
        for (const auto & rs : m_local.rememberedStealthEnemies)
        {
            if (rs.beliefTiles.empty() || rs.replacementCost <= 0 || rs.lastSeenHp <= 0.0)
                continue;
            uniqueBelief.clear();
            for (const TilePoint bt : rs.beliefTiles)
            {
                if (bt != INVALID_TILE)
                    uniqueBelief.push_back(bt);
            }
            if (uniqueBelief.empty())
                continue;
            std::stable_sort(uniqueBelief.begin(), uniqueBelief.end(), [](TilePoint a, TilePoint b) {
                return std::pair{a.y, a.x} < std::pair{b.y, b.x};
            });
            uniqueBelief.erase(std::unique(uniqueBelief.begin(), uniqueBelief.end()), uniqueBelief.end());

            int rsGrid = -1;
            int rsMinR = 1;
            int rsMaxR = 1;
            if (m_productionModel != nullptr)
            {
                for (const auto & tmpl : m_productionModel->input().templates)
                {
                    if (tmpl.unitId.compare(rs.unitId, Qt::CaseInsensitive) != 0)
                        continue;
                    const int mapped = mapProdGridToLocalGrid(tmpl.gridId);
                    if (mapped >= 0 && mapped < static_cast<int>(m_local.grids.size()))
                        rsGrid = mapped;
                    rsMinR = std::max(1, tmpl.minRange);
                    rsMaxR = std::max(rsMinR, tmpl.maxRange);
                    break;
                }
            }
            rsGrid = effectiveGridId(rsGrid);
            const bool rsIgnoresCol = rs.ignoresCollision;

            MilliFunds sumRevealVal = 0;
            MilliFunds sumAmbushRisk = 0;
            for (const TilePoint bt : uniqueBelief)
            {
                int spotterCount = 0;
                int singleSpotterKi = NO_UNIT;
                for (const auto & sp : friendlies)
                {
                    if (manhattanDistance(sp.dest, bt) <= 1 ||
                        pathTrapsTile(sp.path, sp.origin, sp.dest, sp.ignoresCollision, rsIgnoresCol, bt))
                    {
                        singleSpotterKi = sp.ki;
                        if (++spotterCount >= 2)
                            break;
                    }
                }
                if (spotterCount > 0)
                {
                    double remTargetHp = rs.lastSeenHp;
                    MilliFunds tileRevealNet = 0;
                    for (const auto & k : friendlies)
                    {
                        if (remTargetHp <= 0.0)
                            break;
                        if (!k.canPivotToKill || (spotterCount == 1 && k.ki == singleSpotterKi))
                            continue;
                        if (pathTrapsTile(k.path, k.origin, k.dest, k.ignoresCollision, rsIgnoresCol, bt))
                            continue;
                        if (static_cast<std::size_t>(k.ki) >= rs.friendlyBaseDamage.size())
                            continue;
                        const double baseDmg = rs.friendlyBaseDamage[static_cast<std::size_t>(k.ki)];
                        if (baseDmg <= 0.0 || !canUnitReachAttack(k.ki, k.origin, bt, k.move, k.minR, k.maxR))
                            continue;
                        const TerrainDefenseRule btDef = m_local.defense ? m_local.defense(k.ki, bt) : TerrainDefenseRule{};
                        const double rawHit = terrainReducedDamage(btDef, baseDmg, k.hp, ceilHpSteps(remTargetHp));
                        const double hit = engineShotDamage(rawHit);
                        if (hit <= 0.0)
                            continue;
                        const double sAfter = engineHpAfterReply(remTargetHp, hit);
                        const MilliFunds eLoss = combatCapitalLoss(rs.replacementCost, remTargetHp, sAfter);
                        MilliFunds cLoss = 0;
                        if (sAfter > 0.0 && k.minR <= 1 && static_cast<std::size_t>(k.ki) < rs.counterBaseDamage.size() &&
                            rs.counterBaseDamage[static_cast<std::size_t>(k.ki)] > 0.0)
                        {
                            const TerrainDefenseRule kDef = m_local.defense ? m_local.defense(k.ki, k.origin) : TerrainDefenseRule{};
                            const double rawC = sameActionCounterDamage(
                                kDef, rs.counterBaseDamage[static_cast<std::size_t>(k.ki)],
                                sAfter, rawHit, ceilHpSteps(k.hp));
                            cLoss = combatCapitalLoss(k.rawCost, k.hp, engineHpAfterReply(k.hp, engineShotDamage(rawC)));
                        }
                        const MilliFunds net = std::max<MilliFunds>(0, (eLoss - cLoss) - k.curActionNet);
                        if (net > 0)
                        {
                            checkedAdd(tileRevealNet, net);
                            remTargetHp = sAfter;
                        }
                    }
                    checkedAdd(sumRevealVal, tileRevealNet);
                    if (remTargetHp <= 0.0)
                        continue;
                }

                const bool btEnterableOnGrid = rsGrid >= 0
                    ? tileEnterable(m_local.grids[static_cast<std::size_t>(rsGrid)], bt)
                    : fallbackUniformGrid.tileEnterable(bt.x, bt.y);
                MilliFunds bestRiskAtBt = 0;
                for (const auto & f : friendlies)
                {
                    if (static_cast<std::size_t>(f.ki) >= rs.counterBaseDamage.size())
                        continue;
                    const double rsBase = rs.counterBaseDamage[static_cast<std::size_t>(f.ki)];
                    if (rsBase <= 0.0)
                        continue;
                    const bool inE0 = btEnterableOnGrid && rsGrid >= 0 &&
                        gridAttackRingTurnSteppedTurns(rsGrid, bt, f.dest, std::max(0, rs.movement), rsMinR, rsMaxR) <= 1;
                    const bool trapped = pathTrapsTile(f.path, f.origin, f.dest, f.ignoresCollision, rsIgnoresCol, bt);
                    if (!inE0 && !trapped)
                        continue;
                    const TilePoint hitTile = inE0 ? f.dest : bt;
                    const TerrainDefenseRule fDef = m_local.defense ? m_local.defense(f.ki, hitTile) : TerrainDefenseRule{};
                    const double rawHit = terrainReducedDamage(fDef, rsBase, rs.lastSeenHp, ceilHpSteps(f.hp));
                    const double hit = engineShotDamage(rawHit);
                    if (hit <= 0.0)
                        continue;
                    const double fAfter = engineHpAfterReply(f.hp, hit);
                    MilliFunds fLoss = combatCapitalLoss(f.cost, f.hp, fAfter);
                    if (fAfter <= 0.0 && f.cargoCost > 0)
                        checkedAdd(fLoss, f.cargoCost);
                    MilliFunds ctrLoss = 0;
                    if (rsMinR <= 1 && f.minR <= 1 && fAfter > 0.0 && static_cast<std::size_t>(f.ki) < rs.friendlyBaseDamage.size() &&
                        rs.friendlyBaseDamage[static_cast<std::size_t>(f.ki)] > 0.0)
                    {
                        const TerrainDefenseRule rsDef = m_local.defense ? m_local.defense(f.ki, bt) : TerrainDefenseRule{};
                        const double rawC = sameActionCounterDamage(
                            rsDef, rs.friendlyBaseDamage[static_cast<std::size_t>(f.ki)],
                            f.hp, rawHit, ceilHpSteps(rs.lastSeenHp));
                        ctrLoss = combatCapitalLoss(
                            rs.replacementCost, rs.lastSeenHp, engineHpAfterReply(rs.lastSeenHp, engineShotDamage(rawC)));
                    }
                    const MilliFunds netRisk = std::max<MilliFunds>(0, fLoss - ctrLoss);
                    bestRiskAtBt = std::max(bestRiskAtBt, netRisk);
                }
                checkedAdd(sumAmbushRisk, bestRiskAtBt);
            }
            const MilliFunds expectedVal = (sumRevealVal - sumAmbushRisk) / static_cast<MilliFunds>(uniqueBelief.size());
            checkedAdd(totalUncertaintyPhi, expectedVal);
        }
        return totalUncertaintyPhi;
    }

    double UnifiedTeamEvaluator::postOvermatchSurvivalHpForUnit(
        int ki, bool forEnemy, double baseHp, MilliFunds cost, int checkTurn) const
    {
        return StockHelper::postOvermatchSurvivalHp(*this, ki, forEnemy, baseHp, cost, checkTurn);
    }

    int UnifiedTeamEvaluator::simulateTransportDropCapperFinishTurn(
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
        std::span<const std::uint8_t> enemyOccCell) const
    {
        if (propTile == INVALID_TILE || arrT >= minFinish)
            return minFinish;
        const bool hasValidProd = (m_productionModel != nullptr && m_productionModel->valid());
        int origHp = UNIT_HP_STEPS;
        int origRate = UNIT_HP_STEPS;
        double simHp = UNIFIED_HP_STEPS_DOUBLE;
        TerrainDefenseRule capDef{};
        bool capCountersMelee = false;
        int capTmplIdx = NO_UNIT;
        if (capKi >= 0 && static_cast<std::size_t>(capKi) < m_knowledge.units().size())
        {
            const auto & known = m_knowledge.units()[static_cast<std::size_t>(capKi)];
            origHp = known.hpRounded > 0 ? known.hpRounded : UNIT_HP_STEPS;
            origRate = known.captureRate > 0 ? known.captureRate : origHp;
            simHp = capHp;
            if (m_local.defense)
                capDef = m_local.defense(capKi, propTile);
            capCountersMelee = unitCanCounterAtDistance(capKi, 1);
            if (hasValidProd)
                capTmplIdx = StockHelper::cachedProdTemplateIdxForUnit(*this, capKi);
        }
        else
        {
            capTmplIdx = virtualTemplateIdx;
            if (hasValidProd && capTmplIdx >= 0 &&
                static_cast<std::size_t>(capTmplIdx) < m_productionModel->input().templates.size())
            {
                const auto & capTmpl = m_productionModel->input().templates[static_cast<std::size_t>(capTmplIdx)];
                origRate = capTmpl.captureRate > 0
                    ? capTmpl.captureRate : std::max(1, (capPts + std::max(1, virtualCapTurns) - 1) / std::max(1, virtualCapTurns));
                capCountersMelee = capTmpl.hasWeapons && capTmpl.minRange <= 1;
            }
            else
            {
                origRate = std::max(1, (capPts + std::max(1, virtualCapTurns) - 1) / std::max(1, virtualCapTurns));
            }
        }
        const int simSteps = ceilHpSteps(simHp);
        if (simSteps <= 0)
            return minFinish;

        struct SurvivingDropDef
        {
            DropLiveUnitView lu;
            double defHp{0.0};
        };
        std::vector<SurvivingDropDef> liveDefs;
        liveDefs.reserve(liveUnits.size());
        for (const auto & lu : liveUnits)
        {
            const bool sameTeam = StockHelper::sameTeamAsTransportOwner(
                transportOwnerId, forEnemy, lu.ownerId, lu.enemy);
            if (sameTeam || lu.ki == capKi || lu.hp <= 0.0 || lu.pos == INVALID_TILE)
                continue;
            const double defHp = StockHelper::postOvermatchSurvivalHp(*this, lu.ki, lu.enemy, lu.hp, lu.cost, arrT);
            if (defHp <= 0.0)
                continue;
            liveDefs.push_back({lu, defHp});
        }

        // Apply loaded convoy combat escorts continuously (live units are already modeled by postOvermatchSurvivalHp).
        if (!convoyGuardAttackers.empty() && !liveDefs.empty())
        {
            for (const int cKi : convoyGuardAttackers)
            {
                if (cKi < 0 || static_cast<std::size_t>(cKi) >= m_local.units.size())
                    continue;
                const auto & cp = m_local.units[static_cast<std::size_t>(cKi)];
                if ((!cp.present && cp.carrierKnowledgeIndex == NO_UNIT) || !unitHasNativeWeapon(cKi))
                    continue;
                const double cHp = cp.realHp > 0.0 ? cp.realHp : UNIFIED_HP_STEPS_DOUBLE;
                if (cHp <= 0.0)
                    continue;
                const int cMinR = unitAttackRange(cKi).first;
                const TerrainDefenseRule cDef = m_local.defense ? m_local.defense(cKi, propTile) : TerrainDefenseRule{};
                std::size_t bestIdx = liveDefs.size();
                MilliFunds bestNet = -1;
                double bestAfterHp = 0.0;
                for (std::size_t di = 0; di < liveDefs.size(); ++di)
                {
                    const auto & ld = liveDefs[di];
                    if (ld.defHp <= 0.0)
                        continue;
                    const double baseDmg = maxWeaponBaseDamage(cKi, ld.lu.ki, cMinR);
                    if (baseDmg <= 0.0)
                        continue;
                    const TerrainDefenseRule gDef = m_local.defense ? m_local.defense(ld.lu.ki, ld.lu.pos) : TerrainDefenseRule{};
                    const double rawDmg = terrainReducedDamage(gDef, baseDmg, cHp, ceilHpSteps(ld.defHp));
                    const double hit = engineShotDamage(rawDmg);
                    if (hit <= 0.0)
                        continue;
                    const double gAfter = engineHpAfterReply(ld.defHp, hit);
                    const MilliFunds gLoss = combatCapitalLoss(ld.lu.cost, ld.defHp, gAfter);
                    MilliFunds cLoss = 0;
                    const bool gCtr = ld.lu.hasWeapon && (cMinR == 1
                        ? unitCanCounterAtDistance(ld.lu.ki, 1)
                        : (unitCanCounterOnRangeAttacks(ld.lu.ki) && unitCanCounterAtDistance(ld.lu.ki, cMinR)));
                    if (gCtr && gAfter > 0.0)
                    {
                        const double cBase = maxWeaponBaseDamage(ld.lu.ki, cKi, cMinR);
                        if (cBase > 0.0)
                        {
                            const double rawC = sameActionCounterDamage(cDef, cBase, ld.defHp, rawDmg, ceilHpSteps(cHp));
                            cLoss = combatCapitalLoss(cp.replacementCost, cHp, engineHpAfterReply(cHp, engineShotDamage(rawC)));
                        }
                    }
                    if (gAfter > 0.0 && gLoss < cLoss)
                        continue;
                    const MilliFunds net = gLoss - cLoss;
                    if (net > bestNet)
                    {
                        bestNet = net;
                        bestIdx = di;
                        bestAfterHp = gAfter;
                    }
                }
                if (bestIdx < liveDefs.size())
                    liveDefs[bestIdx].defHp = bestAfterHp;
            }
        }

        // Allow multiple same-team armed units to focus-fire a physically occupying defender until lethally cleared.
        int effectiveArrT = arrT;
        std::vector<std::uint8_t> coverUsed(liveUnits.size(), 0);
        for (auto & ld : liveDefs)
        {
            if (ld.defHp <= 0.0 || ld.lu.pos != propTile)
                continue;
            const int maxClearTurn = minFinish - 1;
            if (maxClearTurn < 1)
                return minFinish;
            int occupierClearTurn = effectiveArrT;
            while (ld.defHp > 0.0)
            {
                std::size_t bestFi = liveUnits.size();
                int bestFinishTurn = minFinish;
                double bestAfterHp = ld.defHp;
                MilliFunds bestNetVal = std::numeric_limits<MilliFunds>::min();
                for (std::size_t fi = 0; fi < liveUnits.size(); ++fi)
                {
                    if (coverUsed[fi] != 0)
                        continue;
                    const auto & fu = liveUnits[fi];
                    const bool fuSameTeam = StockHelper::sameTeamAsTransportOwner(
                        transportOwnerId, forEnemy, fu.ownerId, fu.enemy);
                    if (!fuSameTeam || fu.ki == capKi || !fu.hasWeapon || fu.hp <= 0.0 || fu.pos == INVALID_TILE)
                        continue;
                    int fireDist = fu.minR;
                    double baseDmg = maxWeaponBaseDamage(fu.ki, ld.lu.ki, fu.minR);
                    if (fu.maxR > fu.minR)
                    {
                        const double maxRDmg = maxWeaponBaseDamage(fu.ki, ld.lu.ki, fu.maxR);
                        if (maxRDmg > baseDmg)
                        {
                            baseDmg = maxRDmg;
                            fireDist = fu.maxR;
                        }
                    }
                    if (baseDmg <= 0.0)
                        continue;
                    int fuArr = UNIFIED_UNREACHABLE_COST;
                    const int rawFuMove = (fu.ki >= 0 && static_cast<std::size_t>(fu.ki) < m_local.units.size())
                        ? std::max(0, m_local.units[static_cast<std::size_t>(fu.ki)].movement) : fu.move;
                    const bool fuMoveFire = unitCanMoveAndFire(fu.ki);
                    const int md = manhattanDistance(fu.pos, ld.lu.pos);
                    if (md >= fu.minR && md <= fu.maxR)
                    {
                        fuArr = 1;
                    }
                    else if (rawFuMove > 0)
                    {
                        const int rawFu = unitAttackRingTurnSteppedTurns(fu.ki, fu.pos, ld.lu.pos, rawFuMove, fu.minR, fu.maxR);
                        if (rawFu < UNIFIED_UNREACHABLE_COST)
                            fuArr = fuMoveFire ? std::max(1, rawFu) : (rawFu + 1);
                    }
                    if (fuArr < UNIFIED_UNREACHABLE_COST && fu.firedE0)
                        ++fuArr;
                    if (fuArr > maxClearTurn)
                        continue;
                    const double fuHp = StockHelper::postOvermatchSurvivalHp(*this, fu.ki, fu.enemy, fu.hp, fu.cost, fuArr);
                    if (fuHp <= 0.0)
                        continue;
                    const TerrainDefenseRule gDef = m_local.defense ? m_local.defense(ld.lu.ki, ld.lu.pos) : TerrainDefenseRule{};
                    const TerrainDefenseRule fDef = m_local.defense ? m_local.defense(fu.ki, fu.pos) : TerrainDefenseRule{};
                    const bool gCtr = ld.lu.hasWeapon && (fireDist == 1
                        ? unitCanCounterAtDistance(ld.lu.ki, 1)
                        : (unitCanCounterOnRangeAttacks(ld.lu.ki) && unitCanCounterAtDistance(ld.lu.ki, fireDist)));
                    const double cBase = gCtr ? maxWeaponBaseDamage(ld.lu.ki, fu.ki, fireDist) : 0.0;
                    double simG = ld.defHp;
                    double simF = fuHp;
                    int shotsTaken = 0;
                    const int maxShots = std::max(1, maxClearTurn - fuArr + 1);
                    for (int shot = 0; shot < maxShots && simG > 0.0 && simF > 0.0; ++shot)
                    {
                        const double sRaw = terrainReducedDamage(gDef, baseDmg, simF, ceilHpSteps(simG));
                        const double sHit = engineShotDamage(sRaw);
                        if (sHit <= 0.0)
                            break;
                        const double nextG = engineHpAfterReply(simG, sHit);
                        if (nextG > 0.0 && cBase > 0.0)
                        {
                            const double sCtr = sameActionCounterDamage(fDef, cBase, simG, sRaw, ceilHpSteps(simF));
                            simF = engineHpAfterReply(simF, engineShotDamage(sCtr));
                        }
                        simG = nextG;
                        ++shotsTaken;
                    }
                    if (shotsTaken <= 0 || simG >= ld.defHp)
                        continue;
                    const int clearTurn = fuArr + shotsTaken - 1;
                    if (StockHelper::postOvermatchSurvivalHp(*this, fu.ki, fu.enemy, fu.hp, fu.cost, clearTurn) <= 0.0)
                        continue;
                    const MilliFunds gLoss = combatCapitalLoss(ld.lu.cost, ld.defHp, simG);
                    const MilliFunds fLoss = combatCapitalLoss(fu.cost, fuHp, simF);
                    if (gLoss < fLoss)
                        continue;
                    const MilliFunds netVal = gLoss - fLoss;
                    const bool lethalNow = simG <= 0.0;
                    const bool bestLethal = bestFi < liveUnits.size() && bestAfterHp <= 0.0;
                    bool better = false;
                    if (bestFi == liveUnits.size())
                        better = true;
                    else if (lethalNow != bestLethal)
                        better = lethalNow;
                    else if (lethalNow)
                        better = clearTurn < bestFinishTurn || (clearTurn == bestFinishTurn && netVal > bestNetVal);
                    else
                        better = simG < bestAfterHp || (simG == bestAfterHp && netVal > bestNetVal);
                    if (better)
                    {
                        bestFi = fi;
                        bestFinishTurn = clearTurn;
                        bestAfterHp = simG;
                        bestNetVal = netVal;
                    }
                }
                if (bestFi >= liveUnits.size())
                    return minFinish;
                coverUsed[bestFi] = 1;
                ld.defHp = bestAfterHp;
                occupierClearTurn = std::max(occupierClearTurn, bestFinishTurn);
            }
            effectiveArrT = std::max(effectiveArrT, occupierClearTurn);
        }
        if (effectiveArrT >= minFinish)
            return minFinish;
        if (isSilo)
            return effectiveArrT;

        const int simCarried = replyCaptureRate(origRate, std::max(0, origHp - simSteps), false, origHp);
        if (simCarried >= capPts)
            return effectiveArrT;

        const int firstStrikeTurn = effectiveArrT + 1;
        std::vector<CapThreatDef> simDefs;
        simDefs.reserve(liveDefs.size());
        int fallbackCapKi = capKi;
        if (fallbackCapKi < 0)
        {
            for (std::size_t u = 0; u < m_local.units.size(); ++u)
            {
                if (m_local.units[u].enemy == forEnemy && m_local.units[u].capper)
                {
                    fallbackCapKi = static_cast<int>(u);
                    break;
                }
            }
        }
        for (const auto & ld : liveDefs)
        {
            if (ld.defHp <= 0.0 || !ld.lu.hasWeapon)
                continue;
            const auto maxDefDmg = [&](int targetKi) {
                double dmg = maxWeaponBaseDamage(ld.lu.ki, targetKi, ld.lu.minR);
                if (ld.lu.maxR > ld.lu.minR)
                    dmg = std::max(dmg, maxWeaponBaseDamage(ld.lu.ki, targetKi, ld.lu.maxR));
                return dmg;
            };
            double bD = 0.0;
            if (capKi >= 0)
            {
                bD = maxDefDmg(capKi);
            }
            else if (hasValidProd && capTmplIdx >= 0 &&
                     static_cast<std::size_t>(ld.lu.ki) < m_knowledge.units().size())
            {
                const auto & prodIn = m_productionModel->input();
                const int defTmplIdx = StockHelper::cachedProdTemplateIdxForUnit(*this, ld.lu.ki);
                if (defTmplIdx >= 0 && static_cast<std::size_t>(capTmplIdx) < prodIn.templates[static_cast<std::size_t>(defTmplIdx)].baseDamageVsTemplate.size())
                    bD = prodIn.templates[static_cast<std::size_t>(defTmplIdx)].baseDamageVsTemplate[static_cast<std::size_t>(capTmplIdx)];
                else if (fallbackCapKi >= 0)
                    bD = maxDefDmg(fallbackCapKi);
            }
            else if (fallbackCapKi >= 0)
            {
                bD = maxDefDmg(fallbackCapKi);
            }
            if (bD <= 0.0)
                continue;
            int rawAt = UNIFIED_UNREACHABLE_COST;
            if (ld.lu.move == 0)
            {
                const int md = manhattanDistance(ld.lu.pos, propTile);
                if (md >= ld.lu.minR && md <= ld.lu.maxR)
                {
                    rawAt = 0;
                }
                else if (ld.lu.ki >= 0 && static_cast<std::size_t>(ld.lu.ki) < m_local.units.size())
                {
                    // Mobile indirects cannot move-and-fire in one turn; model moveTurns + 1 fire turn.
                    const int rawDefMove = std::max(0, m_local.units[static_cast<std::size_t>(ld.lu.ki)].movement);
                    if (rawDefMove > 0)
                    {
                        const int effGrid = effectiveGridId(ld.lu.grid);
                        const int minStep = effGrid >= 0 ? gridMinStepCost(effGrid) : 0;
                        const int ringDelta = std::max(0, std::max(md - ld.lu.maxR, ld.lu.minR - md));
                        const int maxStepReach = minStep >= 1 ? (rawDefMove / minStep) : 0;
                        const bool fastReject = (minStep >= 1 &&
                            static_cast<std::int64_t>(ringDelta) >
                            static_cast<std::int64_t>(std::max(0, minFinish - 2)) * static_cast<std::int64_t>(maxStepReach));
                        if (!fastReject)
                        {
                            const int moveTurns = unitAttackRingTurnSteppedTurns(
                                ld.lu.ki, ld.lu.pos, propTile, rawDefMove, ld.lu.minR, ld.lu.maxR);
                            if (moveTurns < UNIFIED_UNREACHABLE_COST)
                                rawAt = std::max(1, moveTurns) + 1;
                        }
                    }
                }
            }
            else
            {
                const int effGrid = effectiveGridId(ld.lu.grid);
                const int minStep = effGrid >= 0 ? gridMinStepCost(effGrid) : 0;
                const int md = manhattanDistance(ld.lu.pos, propTile);
                const int ringDelta = std::max(0, std::max(md - ld.lu.maxR, ld.lu.minR - md));
                const int maxStepReach = minStep >= 1 ? (ld.lu.move / minStep) : 0;
                const bool fastReject = (minStep >= 1 &&
                    static_cast<std::int64_t>(ringDelta) > static_cast<std::int64_t>(minFinish - 1) * static_cast<std::int64_t>(maxStepReach));
                if (!fastReject)
                    rawAt = unitAttackRingTurnSteppedTurns(ld.lu.ki, ld.lu.pos, propTile, ld.lu.move, ld.lu.minR, ld.lu.maxR);
            }
            if (rawAt >= minFinish)
                continue;
            const int at = std::max(1, rawAt) + ((!ld.lu.enemy || ld.lu.firedE0) ? 1 : 0);
            if (at >= minFinish)
                continue;
            const int defFirstT = std::max(firstStrikeTurn, at);
            const double initDefHp = std::min(
                ld.defHp,
                StockHelper::postOvermatchSurvivalHp(*this, ld.lu.ki, ld.lu.enemy, ld.lu.hp, ld.lu.cost, defFirstT));
            if (initDefHp <= 0.0)
                continue;
            TerrainDefenseRule cDef{};
            double cBase = 0.0;
            if (ld.lu.maxR == 1 && capCountersMelee)
            {
                if (capKi >= 0)
                {
                    cBase = maxWeaponBaseDamage(capKi, ld.lu.ki, 1);
                    if (cBase > 0.0)
                        cDef = bestMeleeFiringDefense(ld.lu.ki, ld.lu.pos, propTile, ld.lu.move, std::max(1, ld.lu.move));
                }
                else if (hasValidProd && capTmplIdx >= 0 &&
                         static_cast<std::size_t>(ld.lu.ki) < m_knowledge.units().size())
                {
                    const auto & prodIn = m_productionModel->input();
                    const int defTmplIdx = StockHelper::resolveProdTemplateIdxByUnitId(
                        prodIn, m_knowledge.units()[static_cast<std::size_t>(ld.lu.ki)].unitId);
                    if (defTmplIdx >= 0 &&
                        static_cast<std::size_t>(defTmplIdx) < prodIn.templates[static_cast<std::size_t>(capTmplIdx)].baseDamageVsTemplate.size())
                    {
                        cBase = std::max(0.0, prodIn.templates[static_cast<std::size_t>(capTmplIdx)].baseDamageVsTemplate[static_cast<std::size_t>(defTmplIdx)]);
                    }
                }
            }
            simDefs.push_back({ld.lu.ki, ld.lu.maxR, initDefHp, bD, at, cDef, cBase,
                ld.lu.ki, ld.lu.enemy, ld.lu.hp, ld.lu.cost});
        }

        const StockHelper::FactoryOccView occ{
            0, {}, forEnemy ? enemyOccCell : friendlyOccCell,
            0, {}, forEnemy ? friendlyOccCell : enemyOccCell};
        StockHelper::appendFactorySpawnDefendersCore(
            *this, !forEnemy, capTmplIdx, transportOwnerId, propTile, firstStrikeTurn, minFinish,
            occ, capCountersMelee, simDefs);

        return StockHelper::runCapperDefenseSimLoop(
            *this, simDefs, simHp, simCarried, origHp, origRate, capPts, firstStrikeTurn, minFinish, capDef);
    }
} // namespace Coordinator
